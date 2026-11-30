/** @file
  Power key state of the Pixel 7a (S2MPG12 PWRON) for UEFI input drivers.

  ACPM source: S2MPG12 PM STATUS1 (type 0x1, reg 0x0A) bit 0 is the
  current PWRON level, 1 = pressed. Evidence: the Google s2mpg12-irq.c
  driver reads STATUS1 & S2MPG12_STATUS1_PWRON to decide whether the last
  edge was a press (PWRONR, reported as "pressed" by s2mpg12-key.c) or a
  release. Reading STATUS1 has no side effect (the clear-on-read INT1..INT5
  registers are never read).

  GPIO source: gpa10-0 data bit, active low (see S2mpgPowerKeyLib.h).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/ExynosAcpmLib.h>
#include <Library/IoLib.h>
#include <Library/S2mpgPowerKeyLib.h>
#include <S2mpg12.h>

#define PWRKEY_MAX_ACPM_FAILURES  3U

#define GPIO_CON_FUNC_INPUT  0x0U
#define GPIO_CON_FUNC_EINT   0xFU

STATIC BOOLEAN     mInitDone;
STATIC EFI_STATUS  mInitStatus;
STATIC UINT32      mAcpmFailures;

STATIC
EFI_STATUS
PowerKeyGpioCheck (
  VOID
  )
{
  UINT32  Function;

  Function = (MmioRead32 ((UINTN)TENSOR_G2_PWRKEY_GPIO_CON) >> (4 * TENSOR_G2_PWRKEY_GPIO_PIN)) & 0xF;
  if ((Function != GPIO_CON_FUNC_INPUT) && (Function != GPIO_CON_FUNC_EINT)) {
    DEBUG ((DEBUG_WARN, "S2mpgPowerKey: gpa10-%u function 0x%x is not input/EINT\n", TENSOR_G2_PWRKEY_GPIO_PIN, Function));
    return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
S2mpgPowerKeyRead (
  IN  UINT8    Source,
  OUT BOOLEAN  *Pressed
  )
{
  EFI_STATUS  Status;
  UINT8       Status1;

  if (Pressed == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Source) {
    case S2MPG_PWRKEY_SOURCE_ACPM:
      Status = AcpmPmicRead (ACPM_PMIC_BUS_MAIN, S2MPG12_TYPE_PM, S2MPG12_PM_STATUS1, &Status1);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      *Pressed = (Status1 & S2MPG12_STATUS1_PWRON) != 0;
      return EFI_SUCCESS;

    case S2MPG_PWRKEY_SOURCE_GPIO:
      Status = PowerKeyGpioCheck ();
      if (EFI_ERROR (Status)) {
        return Status;
      }

      *Pressed = (MmioRead32 ((UINTN)TENSOR_G2_PWRKEY_GPIO_DAT) & (1U << TENSOR_G2_PWRKEY_GPIO_PIN)) == 0;
      return EFI_SUCCESS;

    default:
      return EFI_INVALID_PARAMETER;
  }
}

EFI_STATUS
EFIAPI
S2mpgPowerKeyInit (
  VOID
  )
{
  UINT8    ChipId;
  BOOLEAN  Pressed;
  BOOLEAN  ViaAcpm;
  BOOLEAN  ViaGpio;

  if (mInitDone) {
    return mInitStatus;
  }

  mInitDone = TRUE;

  if (S2MPG_PWRKEY_SOURCE == S2MPG_PWRKEY_SOURCE_GPIO) {
    mInitStatus = PowerKeyGpioCheck ();
  } else {
    mInitStatus = AcpmInitialize ();
    if (!EFI_ERROR (mInitStatus)) {
      if (!EFI_ERROR (AcpmPmicRead (ACPM_PMIC_BUS_MAIN, S2MPG12_TYPE_COMMON, S2MPG12_COMMON_CHIPID, &ChipId))) {
        DEBUG ((DEBUG_INFO, "S2mpgPowerKey: main PMIC CHIPID 0x%02x\n", ChipId));
      }

      mInitStatus = S2mpgPowerKeyRead (S2MPG_PWRKEY_SOURCE_ACPM, &Pressed);
    }
  }

  //
  // Log both readings once; this is the on-device check of whether the
  // GPIO tracks the key.
  //
  DEBUG_CODE_BEGIN ();
  if (!EFI_ERROR (S2mpgPowerKeyRead (S2MPG_PWRKEY_SOURCE_GPIO, &ViaGpio))) {
    DEBUG ((DEBUG_INFO, "S2mpgPowerKey: GPIO gpa10-%u says %a\n", TENSOR_G2_PWRKEY_GPIO_PIN, ViaGpio ? "pressed" : "released"));
  }

  if ((S2MPG_PWRKEY_SOURCE == S2MPG_PWRKEY_SOURCE_ACPM) && !EFI_ERROR (mInitStatus) &&
      !EFI_ERROR (S2mpgPowerKeyRead (S2MPG_PWRKEY_SOURCE_ACPM, &ViaAcpm)))
  {
    DEBUG ((DEBUG_INFO, "S2mpgPowerKey: PMIC STATUS1 says %a\n", ViaAcpm ? "pressed" : "released"));
  }

  DEBUG_CODE_END ();

  if (EFI_ERROR (mInitStatus)) {
    DEBUG ((DEBUG_ERROR, "S2mpgPowerKey: source %u unusable (%r), power key disabled\n", S2MPG_PWRKEY_SOURCE, mInitStatus));
  }

  return mInitStatus;
}

BOOLEAN
EFIAPI
S2mpgPowerKeyPressed (
  VOID
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Pressed;

  if (EFI_ERROR (S2mpgPowerKeyInit ())) {
    return FALSE;
  }

  if (S2MPG_PWRKEY_SOURCE == S2MPG_PWRKEY_SOURCE_GPIO) {
    return (MmioRead32 ((UINTN)TENSOR_G2_PWRKEY_GPIO_DAT) & (1U << TENSOR_G2_PWRKEY_GPIO_PIN)) == 0;
  }

  if (mAcpmFailures >= PWRKEY_MAX_ACPM_FAILURES) {
    return FALSE;
  }

  Status = S2mpgPowerKeyRead (S2MPG_PWRKEY_SOURCE_ACPM, &Pressed);
  if (EFI_ERROR (Status)) {
    if (Status == EFI_NOT_READY) {
      return FALSE;               // re-entered while an exchange was running
    }

    mAcpmFailures++;
    if (mAcpmFailures >= PWRKEY_MAX_ACPM_FAILURES) {
      DEBUG ((DEBUG_ERROR, "S2mpgPowerKey: ACPM failing (%r), power key disabled\n", Status));
    }

    return FALSE;
  }

  mAcpmFailures = 0;
  return Pressed;
}
