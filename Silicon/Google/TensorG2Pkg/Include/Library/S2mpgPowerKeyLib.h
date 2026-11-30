/** @file
  Power key state on Google Tensor G2 (Pixel 7a).

  The power key is wired to the PWRONB input of the S2MPG12 main PMIC; its
  current level is S2MPG12 PM STATUS1 bit 0 (PWRON, 1 = pressed), read over
  ACPM. The same net (PMIC_PWRON_OD_L) also reaches AP GPIO gpa10-0, which
  Linux muxes as an EINT input with pull-up ("key_power" in
  gs201-common.dtsi). Reading that GPIO is far cheaper than an ACPM
  round-trip but is NOT confirmed to reflect the key (see README.md), so the
  default source is ACPM. Both sources are strictly read-only.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#include <Uefi/UefiBaseType.h>

#define S2MPG_PWRKEY_SOURCE_ACPM  0   // S2MPG12 PM STATUS1.PWRON via ACPM
#define S2MPG_PWRKEY_SOURCE_GPIO  1   // AP GPIO gpa10-0, active low

//
// Source used by S2mpgPowerKeyPressed(). Should become a PCD.
//
#ifndef S2MPG_PWRKEY_SOURCE
#define S2MPG_PWRKEY_SOURCE  S2MPG_PWRKEY_SOURCE_ACPM
#endif

//
// gpa10-0 (PMIC_PWRON_OD_L): GPIO_ALIVE 0x180D0000, bank gpa10 at +0xE0
// (CON +0x0, DAT +0x4). Sources: gs201.dtsi pinctrl_0 @180D0000,
// pinctrl-gs201.c bank "gpa10" offset 0xe0, gs201-common.dtsi key_power.
// Should become PCDs.
//
#ifndef TENSOR_G2_PWRKEY_GPIO_CON
#define TENSOR_G2_PWRKEY_GPIO_CON  0x180D00E0ULL
#endif
#ifndef TENSOR_G2_PWRKEY_GPIO_DAT
#define TENSOR_G2_PWRKEY_GPIO_DAT  0x180D00E4ULL
#endif
#ifndef TENSOR_G2_PWRKEY_GPIO_PIN
#define TENSOR_G2_PWRKEY_GPIO_PIN  0U
#endif

/**
  One-time initialisation (also done implicitly by the other functions).
  For the ACPM source: locates the ACPM PMIC channel and reads STATUS1 once.
  For the GPIO source: checks that gpa10-0 is configured as input or EINT
  (the pin is never reconfigured).

  @retval EFI_SUCCESS       The configured source is usable.
  @retval others            It is not; S2mpgPowerKeyPressed() returns FALSE.
**/
EFI_STATUS
EFIAPI
S2mpgPowerKeyInit (
  VOID
  );

/**
  Read the power key from an explicit source (for bring-up: lets a test tool
  compare the ACPM and GPIO readings).

  @param[in]  Source   S2MPG_PWRKEY_SOURCE_ACPM or S2MPG_PWRKEY_SOURCE_GPIO.
  @param[out] Pressed  TRUE while the key is held.

  @retval EFI_SUCCESS            Pressed is valid.
  @retval EFI_INVALID_PARAMETER  Bad Source or NULL Pressed.
  @retval EFI_UNSUPPORTED        The GPIO is not configured as an input.
  @retval others                 ACPM error (see ExynosAcpmLib.h).
**/
EFI_STATUS
EFIAPI
S2mpgPowerKeyRead (
  IN  UINT8    Source,
  OUT BOOLEAN  *Pressed
  );

/**
  @return TRUE while the power key is held, FALSE if it is released or the
          configured source is unusable (after a few consecutive ACPM
          failures the ACPM source is disabled for the rest of the boot so
          that key polling never stalls on IPC timeouts).
**/
BOOLEAN
EFIAPI
S2mpgPowerKeyPressed (
  VOID
  );
