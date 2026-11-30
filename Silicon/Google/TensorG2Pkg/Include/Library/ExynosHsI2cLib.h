/** @file
  Polling I2C master for the Samsung/Exynos "HSI2C" controller (USI v2
  wrapper) found on Google Tensor G2 (gs201).

  BASE library without writable global data: all state lives in the
  caller-owned EXYNOS_HSI2C_BUS structure. No interrupts and no DMA are used.
  Every wait is bounded.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef EXYNOS_HSI2C_LIB_H_
#define EXYNOS_HSI2C_LIB_H_

#include <Uefi/UefiBaseType.h>

///
/// Static configuration plus runtime state of one HSI2C instance. Fill in
/// the configuration fields, zero the rest, then call ExynosHsI2cInit().
///
typedef struct {
  //
  // Configuration (set by the caller).
  //

  /// MMIO base of the HSI2C block (USI_CON/USI_OPTION at +0xC4/+0xC8).
  UINTN      Base;
  /// Physical address of the SYSREG "USI SW_CONF" register that selects the
  /// USI protocol (bits [2:0], 0x4 = I2C). 0 = do not touch.
  UINTN      UsiSwConfAddr;
  /// Address of the GPIO bank CON register (DAT at +4) holding SCL/SDA, used
  /// to check the pin mux and for bus recovery. 0 = no pin handling.
  UINTN      GpioBankBase;
  UINT8      SclPin;
  UINT8      SdaPin;
  /// GPIO CON nibble value that selects the HSI2C function (2 on gs201).
  UINT8      PinFunction;
  /// TRUE: if the pins are not muxed to PinFunction, mux them. FALSE: fail.
  BOOLEAN    FixPinMux;
  /// IPCLK rate in Hz. Only used when the previous boot stage left the
  /// fast-mode timing registers at 0 (or for logging). 0 = unknown.
  UINT32     SourceClockHz;
  /// Wanted SCL rate (fast mode, <= 1 MHz) when timing must be computed.
  UINT32     BusClockHz;
  /// Per-message timeout floor in microseconds (0 = 100 ms).
  UINT32     TimeoutUs;

  //
  // Runtime state (owned by the library).
  //
  BOOLEAN    Initialized;
  UINT32     TimingFs1;
  UINT32     TimingFs2;
  UINT32     TimingFs3;
  UINT32     Conf;
} EXYNOS_HSI2C_BUS;

/**
  Bring the controller into I2C master "auto" mode.

  Sequence: select I2C in the USI SW_CONF register if needed, check (and if
  FixPinMux, fix) the SCL/SDA pin mux, release USI_CON.RESET if set, capture
  the fast-mode timing registers left by the previous boot stage, software
  reset the controller, write the captured timing back (or compute timing
  from SourceClockHz/BusClockHz if the captured values are all zero), then
  select master + auto mode.

  The controller clock must already be running (the platform/ABL owns the
  CMU); this function does not touch the CMU.

  @param[in,out] Bus  Bus descriptor.

  @retval EFI_SUCCESS            Controller ready.
  @retval EFI_INVALID_PARAMETER  Bus or Bus->Base is 0.
  @retval EFI_UNSUPPORTED        No usable timing (none left by ABL and no
                                 SourceClockHz), or pin mux wrong and
                                 FixPinMux is FALSE.
**/
EFI_STATUS
EFIAPI
ExynosHsI2cInit (
  IN OUT EXYNOS_HSI2C_BUS  *Bus
  );

/**
  Write Length bytes to a 7-bit slave address, ending with STOP.

  @retval EFI_SUCCESS       Transfer complete.
  @retval EFI_NO_RESPONSE   Address not acknowledged.
  @retval EFI_DEVICE_ERROR  Data NACK, arbitration loss or controller error.
  @retval EFI_TIMEOUT       Transfer did not complete in time.
**/
EFI_STATUS
EFIAPI
ExynosHsI2cWrite (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             SlaveAddress,
  IN CONST UINT8       *Buffer,
  IN UINTN             Length
  );

/**
  Read Length bytes from a 7-bit slave address, ending with STOP.

  Return values as for ExynosHsI2cWrite().
**/
EFI_STATUS
EFIAPI
ExynosHsI2cRead (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  OUT UINT8             *Buffer,
  IN  UINTN             Length
  );

/**
  Write WriteLength bytes, then REPEATED START and read ReadLength bytes,
  then STOP (the usual "register read" transaction).

  Return values as for ExynosHsI2cWrite().
**/
EFI_STATUS
EFIAPI
ExynosHsI2cWriteRead (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  IN  CONST UINT8       *WriteBuffer,
  IN  UINTN             WriteLength,
  OUT UINT8             *ReadBuffer,
  IN  UINTN             ReadLength
  );

/**
  Read one 8-bit register (8-bit register address).
**/
EFI_STATUS
EFIAPI
ExynosHsI2cReadReg8 (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  IN  UINT8             Register,
  OUT UINT8             *Value
  );

/**
  Write one 8-bit register (8-bit register address).
**/
EFI_STATUS
EFIAPI
ExynosHsI2cWriteReg8 (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             SlaveAddress,
  IN UINT8             Register,
  IN UINT8             Value
  );

/**
  Try to free a bus held low by a slave: if SDA reads low, switch SCL to a
  GPIO output and clock it (at most 100 pulses, ~100 kHz) until SDA is
  released, then mux the pins back to HSI2C and software-reset the
  controller. Requires GpioBankBase.

  @retval EFI_SUCCESS       SDA is high (bus free) afterwards.
  @retval EFI_UNSUPPORTED   No GpioBankBase configured.
  @retval EFI_DEVICE_ERROR  SDA still low.
**/
EFI_STATUS
EFIAPI
ExynosHsI2cRecoverBus (
  IN EXYNOS_HSI2C_BUS  *Bus
  );

#endif // EXYNOS_HSI2C_LIB_H_
