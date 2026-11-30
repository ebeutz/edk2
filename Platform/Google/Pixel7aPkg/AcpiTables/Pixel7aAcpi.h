/** @file
  Common definitions for the Google Pixel 7a (Tensor G2 / gs201) static
  ACPI 6.4 tables.

  Confidence of the hardware values below (see INTEGRATION.md for sources):
    [DT]    taken from the gs201 kernel device tree (gs201.dtsi,
            gs201-cpu.dtsi, android-gs-lynx-6.1-android16) - confirmed.
    [ARM]   architectural / Arm TRM value.
    [GUESS] not verified for gs201; see comment at the definition.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#pragma once

#include <IndustryStandard/Acpi64.h>

//
// Table header identification. A neutral OEM ID is used on purpose: these
// tables are written by the EDK II port, not by the device manufacturer.
//
#define PIXEL7A_ACPI_OEM_ID            'E','D','K','2',' ',' '                 // 6 bytes
#define PIXEL7A_ACPI_OEM_TABLE_ID      SIGNATURE_64('P','I','X','E','L','7','A',' ')
#define PIXEL7A_ACPI_OEM_REVISION      0x00000001
#define PIXEL7A_ACPI_CREATOR_ID        SIGNATURE_32('E','D','K','2')
#define PIXEL7A_ACPI_CREATOR_REVISION  0x00000001

/**
  Initializer for an EFI_ACPI_DESCRIPTION_HEADER.

  The checksum is left at 0: AcpiTableDxe recomputes it when the table is
  installed.
**/
#define PIXEL7A_ACPI_HEADER(Signature, Type, Revision)  {                   \
    (Signature),                      /* Signature       */                 \
    sizeof (Type),                    /* Length          */                 \
    (Revision),                       /* Revision        */                 \
    0,                                /* Checksum        */                 \
    { PIXEL7A_ACPI_OEM_ID },          /* OemId           */                 \
    PIXEL7A_ACPI_OEM_TABLE_ID,        /* OemTableId      */                 \
    PIXEL7A_ACPI_OEM_REVISION,        /* OemRevision     */                 \
    PIXEL7A_ACPI_CREATOR_ID,          /* CreatorId       */                 \
    PIXEL7A_ACPI_CREATOR_REVISION     /* CreatorRevision */                 \
  }

//
// CPUs [DT]: 8 cores in one DynamIQ (DSU) cluster.
//   cpu0-3 Cortex-A55, cpu4-5 Cortex-A78, cpu6-7 Cortex-X1.
//   DT "reg" = 0x000, 0x100, ... 0x700: Aff1 = core index, Aff0 = Aff2 = 0.
// The cores also report MPIDR_EL1.MT = 1 (DynamIQ convention: Aff0 would be
// the thread number; these cores are single threaded) [ARM]. The MADT MPIDR
// field only carries the affinity fields (bits 31:24 must be zero), so the
// MT bit is NOT part of the values below.
//
#define PIXEL7A_CPU_COUNT         8
#define PIXEL7A_CPU_MPIDR(Core)   ((UINT64)(Core) << 8)

//
// ACPI processor UID == core index == DSDT \_SB.CPUx _UID == PPTT
// AcpiProcessorId.
//

//
// GICv3 [DT]: GICD 0x10400000 (64 KiB), GICR 0x10440000, 8 x 0x20000
// (RD_base + SGI_base, no VLPI frames). No GICv2 compatible CPU interface
// (GICC/GICH/GICV) is listed in the DT, so those MADT fields are 0.
//
#define PIXEL7A_GICD_BASE         0x10400000ULL
#define PIXEL7A_GICR_BASE         0x10440000ULL
#define PIXEL7A_GICR_STRIDE       0x20000
#define PIXEL7A_GICR_SIZE         (PIXEL7A_GICR_STRIDE * PIXEL7A_CPU_COUNT)

//
// PPIs, as GSIV (INTID = 16 + DT PPI number) [DT].
//
#define PIXEL7A_PMU_GSIV                23  // arm-pmu: GIC_PPI 7, level high
#define PIXEL7A_VGIC_MAINT_GSIV         25  // gic: GIC_PPI 9, level high
#define PIXEL7A_TIMER_SEC_PHYS_GSIV     29  // timer: GIC_PPI 13, level low
#define PIXEL7A_TIMER_NS_PHYS_GSIV      30  // timer: GIC_PPI 14, level low
#define PIXEL7A_TIMER_VIRT_GSIV         27  // timer: GIC_PPI 11, level low
#define PIXEL7A_TIMER_HYP_PHYS_GSIV     26  // timer: GIC_PPI 10, level low
//
// EL2 virtual timer (ARMv8.1 VHE; the A55/A78/X1 implement it). The DT
// does not list its PPI. BSA recommends INTID 28 but this is NOT verified
// for gs201, so it is left undescribed (0) [GUESS: omitted].
//
#define PIXEL7A_TIMER_HYP_VIRT_GSIV     0

//
// Exynos (Samsung) USI UART, PERIC0 USI0 [DT].
//
#define PIXEL7A_UART_BASE         0x10A00000ULL
#define PIXEL7A_UART_SIZE         0x100
#define PIXEL7A_UART_GSIV         (32 + 673)          // SPI 673

//
// DBG2 / SPCR serial interface subtype 0x000A "SAM5250" (Microsoft DBG2
// specification, Table 3). It names the Samsung Exynos 5250 UART, whose
// data path register layout (ULCON 0x00 ... UTRSTAT 0x10, UFSTAT 0x18,
// UTXH 0x20, URXH 0x24, exynos4210-style UFSTAT bits) is the one Linux
// drives with the same samsung_tty "exynos4210" port type it uses for this
// gs201 UART. It is the closest standard subtype; it is NOT known whether
// the Windows SAM5250 debug transport uses 32-bit accesses, which gs201
// requires (reg-io-width = 4). MdePkg has no define for it.
//
#define PIXEL7A_DBG2_SUBTYPE_SAM5250  0x000A

//
// Processor power efficiency class (MADT GICC). Lower = more efficient.
//
#define PIXEL7A_EFFICIENCY_A55    0
#define PIXEL7A_EFFICIENCY_A78    1
#define PIXEL7A_EFFICIENCY_X1     2
