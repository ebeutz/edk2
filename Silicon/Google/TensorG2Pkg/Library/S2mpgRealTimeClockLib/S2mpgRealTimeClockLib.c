/** @file
  RealTimeClockLib for the RTC block of the Samsung S2MPG12 PMIC (Google
  Tensor G2 / Pixel 7a), reached through ACPM (ExynosAcpmLib).

  Runtime policy (conservative): ACPM belongs to the OS after
  ExitBootServices, so this library never touches it at runtime.
  - Boot time: GetTime reads the PMIC and refreshes a cached
    (UTC seconds, generic timer count) pair; SetTime writes the PMIC.
  - Runtime: GetTime returns the cached base plus the generic-timer time
    elapsed since it was taken; SetTime/SetWakeupTime return
    EFI_UNSUPPORTED. The OS is expected to use its own PMIC RTC driver.
  The platform should publish an EFI_RT_PROPERTIES_TABLE without
  EFI_RT_SUPPORTED_SET_TIME / _GET_WAKEUP_TIME / _SET_WAKEUP_TIME.

  If ACPM does not answer, GetTime falls back to the cached value when one
  exists and returns EFI_DEVICE_ERROR otherwise. LibRtcInitialize always
  succeeds so that the RTC architectural protocol is installed; platforms
  that want a usable clock without the PMIC build with
  EmbeddedPkg/Library/VirtualRealTimeClockLib instead (see README.md).

  Reading the time requires a RUDR 0->1 edge in RTC_UPDATE, which makes the
  PMIC latch its counters into the registers that are then read (this is
  what both the Linux mainline and the Google driver do). That register
  write is the only side effect of GetTime; set
  S2MPG_RTC_LATCH_ON_READ to FALSE for a strictly read-only (but possibly
  stale) GetTime.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/ExynosAcpmLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimeBaseLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>
#include <S2mpg12.h>

//
// Should become PCDs / feature flags.
//
#ifndef S2MPG_RTC_PMIC_BUS
#define S2MPG_RTC_PMIC_BUS  ACPM_PMIC_BUS_MAIN
#endif
#ifndef S2MPG_RTC_LATCH_ON_READ
#define S2MPG_RTC_LATCH_ON_READ  TRUE
#endif
//
// At boot time GetTime re-reads the PMIC only when the cached value is
// older than this (the generic timer, clocked from the 24.576 MHz SoC
// oscillator, drifts far less than 1 s over this period).
// 0 = read the PMIC on every boot-time GetTime.
//
#ifndef S2MPG_RTC_REFRESH_INTERVAL_S
#define S2MPG_RTC_REFRESH_INTERVAL_S  60
#endif

//
// The PMIC keeps a two-digit year (Linux: tm_year - 100).
//
#define S2MPG_RTC_YEAR_BASE  2000
#define S2MPG_RTC_YEAR_MAX   2099

//
// Delays around RTC_UPDATE edges, from the Google rtc-s2mpg12.c driver
// (50 us between the 0 and 1 writes, 1 ms after the 1 write).
//
#define S2MPG_RTC_EDGE_DELAY_US    50
#define S2MPG_RTC_UPDATE_DELAY_US  1000
#define S2MPG_RTC_WUDR_POLLS       5

STATIC EFI_EVENT  mRtcExitBootServicesEvent;
STATIC BOOLEAN    mRtcAtRuntime;
STATIC BOOLEAN    mRtcBusy;

STATIC BOOLEAN  mCacheValid;
STATIC UINTN    mCacheEpoch;      // UTC seconds read from the PMIC
STATIC UINT64   mCacheCounter;    // performance counter when it was read
STATIC UINT64   mCounterHz;

/**
  Decode a BCD byte; returns 0xFF for an invalid encoding.
**/
STATIC
UINT8
RtcFromBcd (
  IN UINT8  Value
  )
{
  if (((Value & 0xF) > 9) || ((Value >> 4) > 9)) {
    return 0xFF;
  }

  return (UINT8)((Value >> 4) * 10 + (Value & 0xF));
}

STATIC
BOOLEAN
RtcAtRuntime (
  VOID
  )
{
  return mRtcAtRuntime || EfiAtRuntime ();
}

/**
  Make an RTC_UPDATE bit go 0 -> 1 (RUDR: latch for reading, WUDR: commit
  the written time). WUDR/AUDR are written as 0 in the first step, which is
  a no-op for these self-clearing trigger bits; all other bits (FREEZE ...)
  are written back unchanged.
**/
STATIC
EFI_STATUS
RtcUpdateEdge (
  IN UINT8  Bit
  )
{
  EFI_STATUS  Status;
  UINT8       Value;
  UINT8       Base;
  UINTN       Poll;

  Status = AcpmPmicRead (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_UPDATE, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Base   = Value & (UINT8) ~(S2MPG12_RTC_UPDATE_RUDR | S2MPG12_RTC_UPDATE_WUDR | S2MPG12_RTC_UPDATE_AUDR);
  Status = AcpmPmicWrite (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_UPDATE, Base);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (S2MPG_RTC_EDGE_DELAY_US);

  Status = AcpmPmicWrite (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_UPDATE, Base | Bit);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (S2MPG_RTC_UPDATE_DELAY_US);

  if (Bit == S2MPG12_RTC_UPDATE_WUDR) {
    //
    // WUDR clears itself once the write buffer has been transferred
    // (mainline rtc-s5m.c waits for that, bounded).
    //
    for (Poll = 0; Poll < S2MPG_RTC_WUDR_POLLS; Poll++) {
      Status = AcpmPmicRead (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_UPDATE, &Value);
      if (EFI_ERROR (Status) || ((Value & S2MPG12_RTC_UPDATE_WUDR) == 0)) {
        break;
      }

      MicroSecondDelay (S2MPG_RTC_UPDATE_DELAY_US);
    }

    if (!EFI_ERROR (Status) && ((Value & S2MPG12_RTC_UPDATE_WUDR) != 0)) {
      DEBUG ((DEBUG_WARN, "S2mpgRtc: WUDR still set (RTC_UPDATE=0x%02x)\n", Value));
    }
  }

  return Status;
}

/**
  Read the PMIC RTC.

  @param[out] Ctrl   RTC_CTRL value.
  @param[out] Epoch  UTC seconds since 1970 (the PMIC holds UTC, like every
                     Linux RTC).
**/
STATIC
EFI_STATUS
RtcReadPmic (
  OUT UINT8  *Ctrl,
  OUT UINTN  *Epoch
  )
{
  EFI_STATUS  Status;
  UINT8       Data[S2MPG12_RTC_TIME_REG_COUNT];
  UINT8       Hour;
  UINTN       Index;
  BOOLEAN     Bcd;
  EFI_TIME    Utc;

  Status = AcpmPmicRead (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_CTRL, Ctrl);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (S2MPG_RTC_LATCH_ON_READ) {
    Status = RtcUpdateEdge (S2MPG12_RTC_UPDATE_RUDR);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = AcpmPmicBulkRead (
             S2MPG_RTC_PMIC_BUS,
             S2MPG12_TYPE_RTC,
             S2MPG12_RTC_SEC,
             S2MPG12_RTC_TIME_REG_COUNT,
             Data
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Linux programs binary, 24-hour mode (RTC_CTRL = MODEL24) on first boot;
  // other modes are decoded but never programmed by this library.
  //
  Bcd  = (*Ctrl & S2MPG12_RTC_CTRL_BCD_EN) != 0;
  Hour = Data[2] & 0x3F;
  if (Bcd) {
    for (Index = 0; Index < S2MPG12_RTC_TIME_REG_COUNT; Index++) {
      if (Index != 3) {
        // WEEK is a bit mask, not a number
        Data[Index] = RtcFromBcd (Data[Index] & 0x7F);
      }
    }

    Hour = RtcFromBcd (Hour & ((*Ctrl & S2MPG12_RTC_CTRL_MODEL24) != 0 ? 0x3F : 0x1F));
  } else {
    Hour &= 0x1F;
  }

  if ((*Ctrl & S2MPG12_RTC_CTRL_MODEL24) == 0) {
    //
    // 12-hour mode: 1..12 plus the PM flag.
    //
    Hour = (UINT8)((Hour % 12) + (((Data[2] & S2MPG12_RTC_HOUR_PM) != 0) ? 12 : 0));
  }

  ZeroMem (&Utc, sizeof (Utc));
  Utc.Year     = (UINT16)(S2MPG_RTC_YEAR_BASE + (Data[6] & 0x7F));
  Utc.Month    = Data[5] & 0x1F;
  Utc.Day      = Data[4] & 0x3F;
  Utc.Hour     = Hour;
  Utc.Minute   = Data[1] & 0x7F;
  Utc.Second   = Data[0] & 0x7F;
  Utc.TimeZone = EFI_UNSPECIFIED_TIMEZONE;

  if ((Utc.Year > S2MPG_RTC_YEAR_MAX) || !IsTimeValid (&Utc)) {
    DEBUG ((
      DEBUG_ERROR,
      "S2mpgRtc: invalid time (ctrl 0x%02x) %02x %02x %02x %02x %02x %02x %02x\n",
      *Ctrl,
      Data[6],
      Data[5],
      Data[4],
      Data[3],
      Data[2],
      Data[1],
      Data[0]
      ));
    return EFI_DEVICE_ERROR;
  }

  *Epoch = EfiTimeToEpoch (&Utc);
  return EFI_SUCCESS;
}

/**
  Fill Time from UTC seconds, applying the caller's time zone / daylight
  settings (same convention as PL031RealTimeClockLib).
**/
STATIC
VOID
RtcEpochToLocal (
  IN     UINTN     Epoch,
  IN     UINT32    Nanosecond,
  IN OUT EFI_TIME  *Time
  )
{
  if (Time->TimeZone != EFI_UNSPECIFIED_TIMEZONE) {
    Epoch = (UINTN)((INTN)Epoch + (INTN)Time->TimeZone * (INTN)SEC_PER_MIN);
  } else if ((Time->Daylight & EFI_TIME_IN_DAYLIGHT) == EFI_TIME_IN_DAYLIGHT) {
    Epoch += SEC_PER_HOUR;
  }

  EpochToEfiTime (Epoch, Time);
  Time->Nanosecond = Nanosecond;
}

/**
  Cached base + elapsed generic timer time.
**/
STATIC
VOID
RtcFromCache (
  OUT UINTN   *Epoch,
  OUT UINT32  *Nanosecond
  )
{
  UINT64  Elapsed;
  UINT64  Remainder;

  Elapsed     = GetPerformanceCounter () - mCacheCounter;
  *Epoch      = mCacheEpoch + (UINTN)DivU64x64Remainder (Elapsed, mCounterHz, &Remainder);
  *Nanosecond = (UINT32)DivU64x64Remainder (MultU64x32 (Remainder, 1000000), mCounterHz, NULL) * 1000;
}

STATIC
BOOLEAN
RtcTryLock (
  VOID
  )
{
  BOOLEAN  Interrupts;
  BOOLEAN  Acquired;

  Interrupts = SaveAndDisableInterrupts ();
  Acquired   = !mRtcBusy;
  mRtcBusy   = TRUE;
  SetInterruptState (Interrupts);
  return Acquired;
}

/**
  Boot time only: read the PMIC and refresh the cache.
**/
STATIC
EFI_STATUS
RtcRefresh (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Ctrl;
  UINTN       Epoch;
  UINT64      Counter;

  if (!RtcTryLock ()) {
    return EFI_NOT_READY;
  }

  Status = RtcReadPmic (&Ctrl, &Epoch);
  if (!EFI_ERROR (Status)) {
    Counter = GetPerformanceCounter ();
    if (mCounterHz != 0) {
      mCacheEpoch   = Epoch;
      mCacheCounter = Counter;
      mCacheValid   = TRUE;
    }
  }

  mRtcBusy = FALSE;
  return Status;
}

/**
  Returns the current time and date information, and the time-keeping
  capabilities of the hardware platform.

  @param  Time          A pointer to storage to receive a snapshot of the current time.
  @param  Capabilities  An optional pointer to a buffer to receive the real time clock
                        device's capabilities.

  @retval EFI_SUCCESS            The operation completed successfully.
  @retval EFI_INVALID_PARAMETER  Time is NULL.
  @retval EFI_DEVICE_ERROR       The time could not be retrieved due to hardware error.
**/
EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities
  )
{
  EFI_STATUS  Status;
  UINTN       Epoch;
  UINT32      Nanosecond;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (!RtcAtRuntime () &&
      (!mCacheValid ||
       (DivU64x64Remainder (GetPerformanceCounter () - mCacheCounter, mCounterHz, NULL) >= S2MPG_RTC_REFRESH_INTERVAL_S)))
  {
    Status = RtcRefresh ();
    if (EFI_ERROR (Status) && (Status != EFI_NOT_READY)) {
      DEBUG ((DEBUG_WARN, "S2mpgRtc: PMIC read failed (%r)%a\n", Status, mCacheValid ? ", using cached time" : ""));
    }
  }

  if (!mCacheValid) {
    return EFI_DEVICE_ERROR;
  }

  RtcFromCache (&Epoch, &Nanosecond);
  RtcEpochToLocal (Epoch, Nanosecond, Time);

  if (Capabilities != NULL) {
    Capabilities->Resolution = 1;      // 1 Hz counters
    Capabilities->Accuracy   = 0;      // unknown (32.768 kHz crystal)
    Capabilities->SetsToZero = FALSE;
  }

  return EFI_SUCCESS;
}

/**
  Sets the current local time and date information.

  @param  Time  A pointer to the current time.

  @retval EFI_SUCCESS            The operation completed successfully.
  @retval EFI_INVALID_PARAMETER  A time field is out of range.
  @retval EFI_UNSUPPORTED        Called at runtime, or the time is outside
                                 2000..2099, or the RTC is not in the
                                 binary 24-hour mode Linux programs.
  @retval EFI_DEVICE_ERROR       The time could not be set due to hardware error.
**/
EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time
  )
{
  EFI_STATUS  Status;
  UINTN       Epoch;
  UINT8       Ctrl;
  UINT8       Data[S2MPG12_RTC_TIME_REG_COUNT];
  EFI_TIME    Utc;
  UINT64      Counter;

  if (RtcAtRuntime ()) {
    return EFI_UNSUPPORTED;
  }

  if ((Time == NULL) || !IsTimeValid (Time)) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Convert to UTC.
  //
  Epoch = EfiTimeToEpoch (Time);
  if (Time->TimeZone != EFI_UNSPECIFIED_TIMEZONE) {
    Epoch = (UINTN)((INTN)Epoch - (INTN)Time->TimeZone * (INTN)SEC_PER_MIN);
  } else if ((Time->Daylight & EFI_TIME_IN_DAYLIGHT) == EFI_TIME_IN_DAYLIGHT) {
    Epoch -= SEC_PER_HOUR;
  }

  ZeroMem (&Utc, sizeof (Utc));
  EpochToEfiTime (Epoch, &Utc);
  if ((Utc.Year < S2MPG_RTC_YEAR_BASE) || (Utc.Year > S2MPG_RTC_YEAR_MAX)) {
    return EFI_UNSUPPORTED;
  }

  if (!RtcTryLock ()) {
    return EFI_NOT_READY;
  }

  Status = AcpmPmicRead (S2MPG_RTC_PMIC_BUS, S2MPG12_TYPE_RTC, S2MPG12_RTC_CTRL, &Ctrl);
  if (EFI_ERROR (Status)) {
    Status = EFI_DEVICE_ERROR;
    goto Exit;
  }

  if (((Ctrl & S2MPG12_RTC_CTRL_BCD_EN) != 0) || ((Ctrl & S2MPG12_RTC_CTRL_MODEL24) == 0)) {
    //
    // Not the mode the OS driver programs; reprogramming RTC_CTRL is left
    // to the OS.
    //
    DEBUG ((DEBUG_ERROR, "S2mpgRtc: RTC_CTRL=0x%02x is not binary/24h, not setting the time\n", Ctrl));
    Status = EFI_UNSUPPORTED;
    goto Exit;
  }

  //
  // Same encoding as the Google rtc-s2mpg12.c driver: binary, one-hot
  // weekday (Sunday = bit 0), PM flag set for hours >= 12.
  //
  Data[0] = Utc.Second;
  Data[1] = Utc.Minute;
  Data[2] = (UINT8)(Utc.Hour | ((Utc.Hour >= 12) ? S2MPG12_RTC_HOUR_PM : 0));
  Data[3] = (UINT8)(1U << EfiTimeToWday (&Utc));
  Data[4] = Utc.Day;
  Data[5] = Utc.Month;
  Data[6] = (UINT8)(Utc.Year - S2MPG_RTC_YEAR_BASE);

  Status = AcpmPmicBulkWrite (
             S2MPG_RTC_PMIC_BUS,
             S2MPG12_TYPE_RTC,
             S2MPG12_RTC_SEC,
             S2MPG12_RTC_TIME_REG_COUNT,
             Data
             );
  if (!EFI_ERROR (Status)) {
    Status = RtcUpdateEdge (S2MPG12_RTC_UPDATE_WUDR);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "S2mpgRtc: setting the time failed (%r)\n", Status));
    Status = EFI_DEVICE_ERROR;
    goto Exit;
  }

  Counter = GetPerformanceCounter ();
  if (mCounterHz != 0) {
    mCacheEpoch   = Epoch;
    mCacheCounter = Counter;
    mCacheValid   = TRUE;
  }

Exit:
  mRtcBusy = FALSE;
  return Status;
}

/**
  Wakeup alarms are not supported.

  @retval EFI_UNSUPPORTED  Always.
**/
EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN   *Enabled,
  OUT BOOLEAN   *Pending,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

/**
  Wakeup alarms are not supported.

  @retval EFI_UNSUPPORTED  Always.
**/
EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN BOOLEAN    Enabled,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

/**
  ExitBootServices: stop using ACPM and leave the channel clean for the OS.
**/
STATIC
VOID
EFIAPI
RtcExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mRtcAtRuntime = TRUE;
  AcpmQuiesce ();
}

/**
  Library entry point. Always succeeds so that the RTC architectural
  protocol gets installed even if the PMIC cannot be reached.

  @param  ImageHandle  Image handle of the RTC driver.
  @param  SystemTable  System table.

  @retval EFI_SUCCESS  Always.
**/
EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mCounterHz = GetPerformanceCounterProperties (NULL, NULL);
  if (mCounterHz == 0) {
    DEBUG ((DEBUG_ERROR, "S2mpgRtc: no counter frequency, the RTC will not work\n"));
  }

  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_NOTIFY,
                  RtcExitBootServices,
                  NULL,
                  &mRtcExitBootServicesEvent
                  );
  ASSERT_EFI_ERROR (Status);

  Status = RtcRefresh ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "S2mpgRtc: PMIC RTC not readable (%r); GetTime will fail until it is\n", Status));
  } else {
    DEBUG ((DEBUG_INFO, "S2mpgRtc: PMIC RTC epoch %lu\n", (UINT64)mCacheEpoch));
  }

  return EFI_SUCCESS;
}
