/** @file
  Helpers for the Samsung/Exynos watchdog timers of Google Tensor G2 (gs201).

  This is a BASE library without writable global data, so it can be called
  from PrePi/SEC (MMU off) as well as from DXE. It only touches the watchdog
  MMIO blocks (non-secure); it never writes PMU registers (those need an EL3
  SMC on Tensor, see ExynosWdt.h).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#include <Base.h>

/**
  Stop one watchdog instance: clear WTCON.ENABLE, WTCON.RSTEN and WTCON.INTEN
  and acknowledge a pending watchdog interrupt (WTCLRINT). Mirrors
  __s3c2410wdt_stop() + s3c2410wdt_stop_intclear() in Linux.

  @param[in] Base  Watchdog MMIO base. 0 is ignored.

  @return The WTCON value read before the change (0 if Base is 0).
**/
UINT32
EFIAPI
ExynosWdtDisable (
  IN UINTN  Base
  );

/**
  Stop every watchdog instance configured through PcdExynosWdtBase and
  PcdExynosWdtCl1Base (a base of 0 means "absent").
**/
VOID
EFIAPI
ExynosWdtDisableAll (
  VOID
  );

/**
  Reload WTCNT from WTDAT ("pet" the watchdog). If WTDAT is 0, the maximum
  count is loaded into both. If windowed mode (WTCON bit 20) is on, WTMINCNT
  is first set to twice the reload value, like Linux does, so that a refresh
  is never "too early".

  @param[in] Base  Watchdog MMIO base. 0 is ignored.
**/
VOID
EFIAPI
ExynosWdtKick (
  IN UINTN  Base
  );

/**
  ExynosWdtKick() every instance configured through PcdExynosWdtBase and
  PcdExynosWdtCl1Base that is currently running (WTCON.ENABLE set).
**/
VOID
EFIAPI
ExynosWdtKickAll (
  VOID
  );

/**
  Return TRUE if WTCON.ENABLE is set.

  @param[in] Base  Watchdog MMIO base. 0 returns FALSE.
**/
BOOLEAN
EFIAPI
ExynosWdtIsRunning (
  IN UINTN  Base
  );

/**
  Compute the full reload period from WTCON (prescaler, divider) and WTDAT.

    Period = (WTDAT ? WTDAT : 0x10000) * (Prescaler + 1) * (16 << Div) / ClockHz

  @param[in] Base     Watchdog MMIO base.
  @param[in] ClockHz  Watchdog source clock in Hz (OSCCLK). 0 returns 0.

  @return Reload period in microseconds.
**/
UINT64
EFIAPI
ExynosWdtGetPeriodUs (
  IN UINTN   Base,
  IN UINT32  ClockHz
  );
