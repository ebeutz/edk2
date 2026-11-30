/** @file
  Exynos watchdog policy driver for Google Tensor G2 (gs201).

  What is known (none of it verified by this code on hardware yet):
  - gs201 has two s3c2410-style watchdogs: cluster0 at 0x10060000 and
    cluster1 at 0x10070000 (gs201.dtsi, "google,gs201-cl0-wdt"/"-cl1-wdt",
    clocked from OSCCLK 24.576 MHz, 16-bit counter).
  - The Pixel bootloader (ABL) is reported to leave the watchdog ARMED when
    it jumps to the next stage: other Tensor UEFI ports observed resets
    roughly 30-60 s after entry unless the watchdog was stopped or petted
    (coordinator hardware research, see the platform notes). The exact
    timeout ABL programs is not known; this driver logs WTCON/WTDAT so the
    first boot answers that.
  - Whether a watchdog expiry actually resets the SoC is additionally gated
    by PMU_ALIVE bits: CLUSTERx_NONCPU_INT_EN bit 2 (reset request enable)
    and CLUSTERx_NONCPU_OUT bit 8/7 (counter enable). On Tensor these PMU
    registers are only writable from EL3 through SMC 0x82000504
    (TENSOR_SMC_PMU_SEC_REG, see Linux drivers/soc/samsung/gs101-pmu.c), but
    are readable with plain MMIO. This driver only READS them for logging.
    Clearing WTCON.ENABLE/RSTEN (non-secure MMIO) is sufficient to stop the
    watchdog; no SMC is issued.

  Policies (PcdExynosWdtPolicy):
    0  leave the watchdogs exactly as found (log only)
    1  disable both instances (default)
    2  leave running instances running and reload WTCNT from a periodic
       timer event; reload one last time at ExitBootServices so the OS gets a
       full period before its own driver takes over.

  The EFI watchdog arch protocol is NOT produced here (the platform uses
  MdeModulePkg WatchdogTimerDxe for the UEFI 5-minute watchdog).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/ExynosWdtLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <ExynosWdt.h>

#define WDT_POLICY_LEAVE    0
#define WDT_POLICY_DISABLE  1
#define WDT_POLICY_SERVICE  2

#define WDT_INSTANCES  2

#define WDT_SERVICE_MIN_MS  100
#define WDT_SERVICE_MAX_MS  5000

STATIC UINTN      mWdtBase[WDT_INSTANCES];
STATIC BOOLEAN    mWdtServiced[WDT_INSTANCES];
STATIC EFI_EVENT  mServiceEvent;
STATIC EFI_EVENT  mExitBootServicesEvent;

/**
  Log the state of one watchdog instance.
**/
STATIC
VOID
LogWdtState (
  IN UINTN        Index,
  IN UINTN        Base,
  IN CONST CHAR8  *When
  )
{
  UINT32  Wtcon;

  if (Base == 0) {
    return;
  }

  Wtcon = MmioRead32 (Base + EXYNOS_WTCON);
  DEBUG ((
    DEBUG_INFO,
    "ExynosWdt[%u]@0x%lx %a: WTCON=0x%08x (%a, RSTEN=%u, INTEN=%u, WINDOWED=%u) "
    "WTDAT=0x%x WTCNT=0x%x WTMINCNT=0x%x period=%lu ms\n",
    Index,
    (UINT64)Base,
    When,
    Wtcon,
    ((Wtcon & EXYNOS_WTCON_ENABLE) != 0) ? "running" : "stopped",
    (Wtcon & EXYNOS_WTCON_RSTEN) != 0,
    (Wtcon & EXYNOS_WTCON_INTEN) != 0,
    (Wtcon & EXYNOS_WTCON_WINDOWED_WD) != 0,
    MmioRead32 (Base + EXYNOS_WTDAT),
    MmioRead32 (Base + EXYNOS_WTCNT),
    MmioRead32 (Base + EXYNOS_WTMINCNT),
    ExynosWdtGetPeriodUs (Base, PcdGet32 (PcdExynosWdtClockHz)) / 1000
    ));
}

/**
  Log (read-only) the PMU bits gating the watchdog reset path.
**/
STATIC
VOID
LogPmuState (
  VOID
  )
{
  UINTN   Pmu;
  UINT32  Cl0Out;
  UINT32  Cl1Out;
  UINT32  Cl0IntEn;
  UINT32  Cl1IntEn;
  UINT32  RstStat;

  Pmu = (UINTN)PcdGet64 (PcdExynosPmuBase);
  if (Pmu == 0) {
    return;
  }

  Cl0Out   = MmioRead32 (Pmu + GS_PMU_CLUSTER0_NONCPU_OUT);
  Cl0IntEn = MmioRead32 (Pmu + GS_PMU_CLUSTER0_NONCPU_INT_EN);
  Cl1Out   = MmioRead32 (Pmu + GS_PMU_CLUSTER1_NONCPU_OUT);
  Cl1IntEn = MmioRead32 (Pmu + GS_PMU_CLUSTER1_NONCPU_INT_EN);
  RstStat  = MmioRead32 (Pmu + GS_PMU_RST_STAT);

  DEBUG ((
    DEBUG_INFO,
    "ExynosWdt: PMU CL0 NONCPU_OUT=0x%08x (cnt_en=%u) NONCPU_INT_EN=0x%08x (rst_en=%u)\n",
    Cl0Out,
    (Cl0Out & GS_PMU_CL0_NONCPU_OUT_WDT_CNTEN) != 0,
    Cl0IntEn,
    (Cl0IntEn & GS_PMU_NONCPU_INT_EN_WDT_RESET) != 0
    ));
  DEBUG ((
    DEBUG_INFO,
    "ExynosWdt: PMU CL1 NONCPU_OUT=0x%08x (cnt_en=%u) NONCPU_INT_EN=0x%08x (rst_en=%u)\n",
    Cl1Out,
    (Cl1Out & GS_PMU_CL1_NONCPU_OUT_WDT_CNTEN) != 0,
    Cl1IntEn,
    (Cl1IntEn & GS_PMU_NONCPU_INT_EN_WDT_RESET) != 0
    ));
  DEBUG ((
    DEBUG_INFO,
    "ExynosWdt: PMU RST_STAT=0x%08x (last reset by WDT: cl0=%u cl1=%u)\n",
    RstStat,
    (RstStat & GS_PMU_RST_STAT_CL0_WDTRESET) != 0,
    (RstStat & GS_PMU_RST_STAT_CL1_WDTRESET) != 0
    ));
}

/**
  Reload every serviced watchdog.
**/
STATIC
VOID
KickAll (
  VOID
  )
{
  UINTN  Index;

  for (Index = 0; Index < WDT_INSTANCES; Index++) {
    if (mWdtServiced[Index]) {
      ExynosWdtKick (mWdtBase[Index]);
    }
  }
}

/**
  Periodic timer notification: pet the watchdog(s).
**/
STATIC
VOID
EFIAPI
ServiceTimerNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  KickAll ();
}

/**
  ExitBootServices notification: one final reload, then stop servicing.
**/
STATIC
VOID
EFIAPI
ExitBootServicesNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  KickAll ();
}

/**
  Set up periodic servicing of the running instances.
**/
STATIC
EFI_STATUS
StartServicing (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Index;
  UINT64      PeriodMs;
  UINT64      MinPeriodMs;
  BOOLEAN     Any;

  Any         = FALSE;
  MinPeriodMs = MAX_UINT64;

  for (Index = 0; Index < WDT_INSTANCES; Index++) {
    if (!ExynosWdtIsRunning (mWdtBase[Index])) {
      continue;
    }

    mWdtServiced[Index] = TRUE;
    Any                 = TRUE;
    ExynosWdtKick (mWdtBase[Index]);

    PeriodMs = ExynosWdtGetPeriodUs (mWdtBase[Index], PcdGet32 (PcdExynosWdtClockHz)) / 1000;
    if (PeriodMs < MinPeriodMs) {
      MinPeriodMs = PeriodMs;
    }
  }

  if (!Any) {
    DEBUG ((DEBUG_INFO, "ExynosWdt: no watchdog running, nothing to service\n"));
    return EFI_SUCCESS;
  }

  PeriodMs = PcdGet32 (PcdExynosWdtServicePeriodMs);
  if (PeriodMs == 0) {
    PeriodMs = MinPeriodMs / 4;
    if (PeriodMs < WDT_SERVICE_MIN_MS) {
      PeriodMs = WDT_SERVICE_MIN_MS;
    } else if (PeriodMs > WDT_SERVICE_MAX_MS) {
      PeriodMs = WDT_SERVICE_MAX_MS;
    }
  }

  DEBUG ((
    DEBUG_INFO,
    "ExynosWdt: servicing every %lu ms (shortest period %lu ms)\n",
    PeriodMs,
    MinPeriodMs
    ));

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  ServiceTimerNotify,
                  NULL,
                  &mServiceEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->SetTimer (mServiceEvent, TimerPeriodic, PeriodMs * 10000);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mServiceEvent);
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  ExitBootServicesNotify,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootServicesEvent
                  );
  ASSERT_EFI_ERROR (Status);

  return EFI_SUCCESS;
}

/**
  Driver entry point.

  @param[in] ImageHandle  Image handle of this driver.
  @param[in] SystemTable  Pointer to the EFI system table.

  @retval EFI_SUCCESS  Always. If servicing (policy 2) cannot be set up, or
                       the policy value is unknown, the watchdogs are
                       disabled instead.
**/
EFI_STATUS
EFIAPI
ExynosWatchdogDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Index;
  UINT8       Policy;

  mWdtBase[0] = (UINTN)PcdGet64 (PcdExynosWdtBase);
  mWdtBase[1] = (UINTN)PcdGet64 (PcdExynosWdtCl1Base);
  Policy      = PcdGet8 (PcdExynosWdtPolicy);

  for (Index = 0; Index < WDT_INSTANCES; Index++) {
    LogWdtState (Index, mWdtBase[Index], "at entry");
  }

  LogPmuState ();

  switch (Policy) {
    case WDT_POLICY_LEAVE:
      DEBUG ((DEBUG_WARN, "ExynosWdt: policy 0, leaving the watchdog(s) untouched\n"));
      return EFI_SUCCESS;

    case WDT_POLICY_SERVICE:
      Status = StartServicing ();
      if (!EFI_ERROR (Status)) {
        return EFI_SUCCESS;
      }

      DEBUG ((DEBUG_ERROR, "ExynosWdt: cannot service the watchdog (%r), disabling it\n", Status));
      break;

    case WDT_POLICY_DISABLE:
      break;

    default:
      DEBUG ((DEBUG_ERROR, "ExynosWdt: unknown policy %u, disabling\n", Policy));
      break;
  }

  ExynosWdtDisableAll ();
  for (Index = 0; Index < WDT_INSTANCES; Index++) {
    LogWdtState (Index, mWdtBase[Index], "after disable");
  }

  return EFI_SUCCESS;
}
