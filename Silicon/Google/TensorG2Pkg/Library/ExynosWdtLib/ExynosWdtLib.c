/** @file
  Samsung/Exynos watchdog helpers for Google Tensor G2 (gs201).

  Register semantics from Linux drivers/watchdog/s3c2410_wdt.c (mainline and
  the Pixel 7a Android kernel, which adds the gs201 variants); see
  Include/ExynosWdt.h. Not yet tested on real hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/ExynosWdtLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>

#include <ExynosWdt.h>

UINT32
EFIAPI
ExynosWdtDisable (
  IN UINTN  Base
  )
{
  UINT32  Wtcon;

  if (Base == 0) {
    return 0;
  }

  Wtcon = MmioRead32 (Base + EXYNOS_WTCON);
  MmioWrite32 (
    Base + EXYNOS_WTCON,
    Wtcon & ~(UINT32)(EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_RSTEN | EXYNOS_WTCON_INTEN)
    );

  //
  // Any write acknowledges the interrupt; Linux writes 1.
  //
  MmioWrite32 (Base + EXYNOS_WTCLRINT, 1);

  return Wtcon;
}

VOID
EFIAPI
ExynosWdtDisableAll (
  VOID
  )
{
  ExynosWdtDisable ((UINTN)PcdGet64 (PcdExynosWdtBase));
  ExynosWdtDisable ((UINTN)PcdGet64 (PcdExynosWdtCl1Base));
}

VOID
EFIAPI
ExynosWdtKick (
  IN UINTN  Base
  )
{
  UINT32  Wtdat;

  if (Base == 0) {
    return;
  }

  Wtdat = MmioRead32 (Base + EXYNOS_WTDAT) & EXYNOS_WTCNT_MAXCNT;
  if (Wtdat == 0) {
    Wtdat = EXYNOS_WTCNT_MAXCNT;
    MmioWrite32 (Base + EXYNOS_WTDAT, Wtdat);
  }

  if ((MmioRead32 (Base + EXYNOS_WTCON) & EXYNOS_WTCON_WINDOWED_WD) != 0) {
    MmioWrite32 (Base + EXYNOS_WTMINCNT, Wtdat * 2);
  }

  MmioWrite32 (Base + EXYNOS_WTCNT, Wtdat);
}

VOID
EFIAPI
ExynosWdtKickAll (
  VOID
  )
{
  UINTN  Base;

  Base = (UINTN)PcdGet64 (PcdExynosWdtBase);
  if (ExynosWdtIsRunning (Base)) {
    ExynosWdtKick (Base);
  }

  Base = (UINTN)PcdGet64 (PcdExynosWdtCl1Base);
  if (ExynosWdtIsRunning (Base)) {
    ExynosWdtKick (Base);
  }
}

BOOLEAN
EFIAPI
ExynosWdtIsRunning (
  IN UINTN  Base
  )
{
  if (Base == 0) {
    return FALSE;
  }

  return (MmioRead32 (Base + EXYNOS_WTCON) & EXYNOS_WTCON_ENABLE) != 0;
}

UINT64
EFIAPI
ExynosWdtGetPeriodUs (
  IN UINTN   Base,
  IN UINT32  ClockHz
  )
{
  UINT32  Wtcon;
  UINT64  Count;
  UINT64  Prescale;
  UINT64  Divider;

  if ((Base == 0) || (ClockHz == 0)) {
    return 0;
  }

  Wtcon    = MmioRead32 (Base + EXYNOS_WTCON);
  Count    = MmioRead32 (Base + EXYNOS_WTDAT) & EXYNOS_WTCNT_MAXCNT;
  Prescale = ((Wtcon & EXYNOS_WTCON_PRESCALE_MASK) >> EXYNOS_WTCON_PRESCALE_SHIFT) + 1;
  Divider  = 16ULL << ((Wtcon & EXYNOS_WTCON_DIV_MASK) >> EXYNOS_WTCON_DIV_SHIFT);

  if (Count == 0) {
    Count = EXYNOS_WTCNT_MAXCNT + 1;
  }

  //
  // Max: 0x10000 * 256 * 128 * 1000000 < 2^61, no overflow.
  //
  return DivU64x32 (MultU64x64 (MultU64x64 (Count, Prescale), Divider) * 1000000ULL, ClockHz);
}
