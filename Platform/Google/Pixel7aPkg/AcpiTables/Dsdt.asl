/** @file
  Differentiated System Description Table (DSDT) for the Google Pixel 7a
  (Tensor G2 / gs201).

  Minimal by design: only the eight processor devices. _UID matches the
  MADT GICC AcpiProcessorUid and the PPTT AcpiProcessorId of each core.
  No device has an ACPI binding yet (no _HID exists for the Samsung UART,
  UFS, USB, display, ...); the OS uses the UEFI GOP framebuffer for output.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

DefinitionBlock ("Dsdt.aml", "DSDT", 2, "EDK2  ", "PIXEL7A ", 0x00000001)
{
  Scope (\_SB)
  {
    //
    // cpu0-3: Cortex-A55, cpu4-5: Cortex-A78, cpu6-7: Cortex-X1
    //
    Device (CPU0) {
      Name (_HID, "ACPI0007")
      Name (_UID, 0)
    }

    Device (CPU1) {
      Name (_HID, "ACPI0007")
      Name (_UID, 1)
    }

    Device (CPU2) {
      Name (_HID, "ACPI0007")
      Name (_UID, 2)
    }

    Device (CPU3) {
      Name (_HID, "ACPI0007")
      Name (_UID, 3)
    }

    Device (CPU4) {
      Name (_HID, "ACPI0007")
      Name (_UID, 4)
    }

    Device (CPU5) {
      Name (_HID, "ACPI0007")
      Name (_UID, 5)
    }

    Device (CPU6) {
      Name (_HID, "ACPI0007")
      Name (_UID, 6)
    }

    Device (CPU7) {
      Name (_HID, "ACPI0007")
      Name (_UID, 7)
    }
  }
}
