/** @file
  Exynos/Tensor ACPM (APM firmware) IPC client: polled access to the PMICs
  that sit behind the APM co-processor.

  On Google Tensor (gs101/gs201) the AP cannot reach the main/sub PMICs
  directly. It sends 16-byte commands to the ACPM firmware running on the APM
  core through queues in the APM SRAM and rings the AP->APM mailbox doorbell;
  the firmware performs the SPEEDY/I3C transfer and posts a response.

  This library implements the polling-mode client for the PMIC channel only.
  See Library/ExynosAcpmLib/README.md for the protocol, the gs201 addresses and
  their provenance, and the safety rules. Nothing here has run on hardware.

  Rules enforced by the library (not configurable at run time):
  - Reads of known clear-on-read interrupt status registers are refused
    (EFI_ACCESS_DENIED): reading them would silently ack PMIC interrupts.
  - Writes are refused (EFI_ACCESS_DENIED) unless they target the RTC block of
    the main PMIC (type 0x2, bus 0) registers RTC_UPDATE and MSEC..YEAR. In
    particular regulator/buck/LDO registers can never be written through
    this library.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#include <Uefi/UefiBaseType.h>

//
// gs201 defaults. They SHOULD BECOME PCDs (TensorG2Pkg.dec) once the
// coordinator adds them; until then a platform may override them with
// -D on the compiler command line (each one is wrapped in #ifndef).
//
// Source for all of the addresses: Pixel 7a kernel device tree,
// kernel/devices/google/gs201 (android-gs-lynx-6.1-android16) dts/gs201.dtsi:
//   acpm_ipc { compatible = "google,gs-acpm-ipc";
//              reg = <0x0 0x18210000 0x01000>,   /* AP2APM MAILBOX */
//                    <0x0 0x18500000 0x48000>,   /* APM SRAM */
//                    <0x0 0x1802048C 0x00014>;   /* ALIVE_FRC_CTRL */
//              initdata-base = <0xA000>; ... }
// and dts/gs201-pmic.dtsi: s2mpg12mfd/s2mpg13mfd { acpm-ipc-channel = <2>; }.
//
#ifndef TENSOR_G2_ACPM_MAILBOX_BASE
#define TENSOR_G2_ACPM_MAILBOX_BASE  0x18210000ULL        // AP2APM mailbox
#endif
#ifndef TENSOR_G2_ACPM_SRAM_BASE
#define TENSOR_G2_ACPM_SRAM_BASE  0x18500000ULL           // APM SRAM
#endif
#ifndef TENSOR_G2_ACPM_SRAM_SIZE
#define TENSOR_G2_ACPM_SRAM_SIZE  0x48000U
#endif
#ifndef TENSOR_G2_ACPM_INITDATA_OFFSET
#define TENSOR_G2_ACPM_INITDATA_OFFSET  0xA000U           // struct acpm_framework
#endif
#ifndef TENSOR_G2_ACPM_PMIC_CHANNEL_ID
#define TENSOR_G2_ACPM_PMIC_CHANNEL_ID  2U                // "acpm-ipc-channel"
#endif

//
// Polling budgets (microseconds). Should become PCDs.
//   Response: mainline exynos-acpm.c ACPM_POLL_TIMEOUT_US = 100 ms.
//   TX slot:  mainline waits up to 500 ms; we give up sooner so that a dead
//             firmware does not stall the boot.
//
#ifndef EXYNOS_ACPM_RESPONSE_TIMEOUT_US
#define EXYNOS_ACPM_RESPONSE_TIMEOUT_US  100000U
#endif
#ifndef EXYNOS_ACPM_TX_SLOT_TIMEOUT_US
#define EXYNOS_ACPM_TX_SLOT_TIMEOUT_US  50000U
#endif

//
// PMIC addressing used by the ACPM PMIC protocol.
//
// "Bus" is the SPEEDY/I3C channel field (cmd[0] bits 15:12): 0 = main PMIC
// (S2MPG12 on gs201, S2MPG10 on gs101), 1 = sub PMIC (S2MPG13 / S2MPG11).
// Source: s2mpg12-core.c / s2mpg13-core.c ("u8 channel = 0 / 1") in
// kernel/google-modules/soc/gs; mainline sec-acpm.c speedy_channel 0 / 1.
//
// "Type" is the register block (cmd[0] bits 11:8), see S2mpg12.h.
//
#define ACPM_PMIC_BUS_MAIN  0U
#define ACPM_PMIC_BUS_SUB   1U

//
// Maximum number of bytes per bulk transfer (firmware limit, 2 x 32-bit
// payload words).
//
#define ACPM_PMIC_BULK_MAX  8U

/**
  Locate and validate the ACPM channel table in the APM SRAM and find the
  PMIC channel. Idempotent; called implicitly by every other function.

  Performs only 32-bit reads of the APM SRAM, plus draining stale responses
  left in the PMIC channel's response queue (RX rear := RX front), which is
  what the Linux driver does on every poll.

  @retval EFI_SUCCESS       The PMIC channel is usable.
  @retval EFI_NOT_FOUND     The SRAM does not contain a plausible ACPM table
                            or no PMIC channel was found.
  @retval EFI_UNSUPPORTED   The PMIC channel has an unusable geometry.
  @retval EFI_DEVICE_ERROR  An earlier transaction timed out repeatedly and
                            the library stopped talking to ACPM.
**/
EFI_STATUS
EFIAPI
AcpmInitialize (
  VOID
  );

/**
  Read one PMIC register.

  @param[in]  Bus    ACPM_PMIC_BUS_MAIN or ACPM_PMIC_BUS_SUB.
  @param[in]  Type   Register block (S2MPG12_TYPE_*), 0..15.
  @param[in]  Reg    Register offset inside the block.
  @param[out] Value  Register value.

  @retval EFI_SUCCESS            The value was read.
  @retval EFI_INVALID_PARAMETER  Bad argument.
  @retval EFI_ACCESS_DENIED      The register is clear-on-read and refused.
  @retval EFI_TIMEOUT            ACPM did not answer in time.
  @retval EFI_DEVICE_ERROR       ACPM reported an error, or is unusable.
**/
EFI_STATUS
EFIAPI
AcpmPmicRead (
  IN  UINT8  Bus,
  IN  UINT8  Type,
  IN  UINT8  Reg,
  OUT UINT8  *Value
  );

/**
  Read up to ACPM_PMIC_BULK_MAX consecutive PMIC registers in one transfer.

  @param[in]  Bus     ACPM_PMIC_BUS_MAIN or ACPM_PMIC_BUS_SUB.
  @param[in]  Type    Register block (S2MPG12_TYPE_*), 0..15.
  @param[in]  Reg     First register.
  @param[in]  Count   Number of registers, 1..ACPM_PMIC_BULK_MAX; Reg + Count
                      must not exceed 0x100.
  @param[out] Buffer  Receives Count bytes.

  @retval (as AcpmPmicRead)
**/
EFI_STATUS
EFIAPI
AcpmPmicBulkRead (
  IN  UINT8  Bus,
  IN  UINT8  Type,
  IN  UINT8  Reg,
  IN  UINTN  Count,
  OUT UINT8  *Buffer
  );

/**
  Write one PMIC register. Only the RTC registers of the main PMIC listed in
  the file header are accepted; everything else is EFI_ACCESS_DENIED.

  @retval EFI_SUCCESS            The register was written.
  @retval EFI_ACCESS_DENIED      The target is not on the write allow-list.
  @retval (others as AcpmPmicRead)
**/
EFI_STATUS
EFIAPI
AcpmPmicWrite (
  IN UINT8  Bus,
  IN UINT8  Type,
  IN UINT8  Reg,
  IN UINT8  Value
  );

/**
  Write up to ACPM_PMIC_BULK_MAX consecutive PMIC registers in one transfer.
  Every register of the range must be on the write allow-list.

  @retval (as AcpmPmicWrite)
**/
EFI_STATUS
EFIAPI
AcpmPmicBulkWrite (
  IN UINT8        Bus,
  IN UINT8        Type,
  IN UINT8        Reg,
  IN UINTN        Count,
  IN CONST UINT8  *Buffer
  );

/**
  Leave the PMIC channel in a clean state for the next owner (the OS):
  waits (bounded, EXYNOS_ACPM_RESPONSE_TIMEOUT_US) until the firmware has
  consumed every queued request, then drains the response queue.
  Call it from an ExitBootServices handler. Safe to call when ACPM was never
  used or is not present (it does nothing then).
**/
VOID
EFIAPI
AcpmQuiesce (
  VOID
  );
