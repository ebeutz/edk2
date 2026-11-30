/** @file
  Samsung/Exynos watchdog timer register definitions, plus the gs101/gs201
  PMU bits that gate it.

  Sources:
  - Linux drivers/watchdog/s3c2410_wdt.c (mainline) and the Pixel 7a Android
    kernel copy (android-gs-lynx-5.10-android13-d4), which has
    drv_data_gs201_cl0/cl1:
      noncpu_int_en = CLUSTERx_NONCPU_INT_EN (0x1244 / 0x1444), mask_bit = 2
      noncpu_out    = CLUSTERx_NONCPU_OUT    (0x1220 / 0x1420),
                      cnt_en_bit = 8 (cl0) / 7 (cl1)
      rst_stat_reg  = 0x3B44, rst_stat_bit = 0 (cl0) / 1 (cl1)
      quirks: PMU_CONFIG, RST_STAT, WTCLRINT_REG, DBGACK_BIT, WTMINCNT_REG
  - Linux drivers/soc/samsung/gs101-pmu.c: PMU_ALIVE registers are only
    writable from EL3 (SMC 0x82000504, TENSOR_SMC_PMU_SEC_REG) but readable
    with plain MMIO.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#define EXYNOS_WTCON     0x00
#define EXYNOS_WTDAT     0x04
#define EXYNOS_WTCNT     0x08
#define EXYNOS_WTCLRINT  0x0C
#define EXYNOS_WTMINCNT  0x10   // only on variants with QUIRK_HAS_WTMINCNT_REG (gs201 downstream)

#define EXYNOS_WTCON_RSTEN           BIT0
#define EXYNOS_WTCON_INTEN           BIT2
#define EXYNOS_WTCON_DIV_SHIFT       3
#define EXYNOS_WTCON_DIV_MASK        (0x3 << EXYNOS_WTCON_DIV_SHIFT)   // 16 << n
#define EXYNOS_WTCON_ENABLE          BIT5
#define EXYNOS_WTCON_PRESCALE_SHIFT  8
#define EXYNOS_WTCON_PRESCALE_MASK   (0xFF << EXYNOS_WTCON_PRESCALE_SHIFT)
#define EXYNOS_WTCON_DBGACK_MASK     BIT16
#define EXYNOS_WTCON_WINDOWED_WD     BIT20

#define EXYNOS_WTCNT_MAXCNT  0xFFFF   // 16-bit counter on gs101/gs201

//
// PMU_ALIVE offsets (read-only use here).
//
#define GS_PMU_CLUSTER0_NONCPU_OUT     0x1220
#define GS_PMU_CLUSTER0_NONCPU_INT_EN  0x1244
#define GS_PMU_CLUSTER1_NONCPU_OUT     0x1420
#define GS_PMU_CLUSTER1_NONCPU_INT_EN  0x1444
#define GS_PMU_RST_STAT                0x3B44

#define GS_PMU_NONCPU_INT_EN_WDT_RESET  BIT2   // 1 = WDT reset request propagated
#define GS_PMU_CL0_NONCPU_OUT_WDT_CNTEN  BIT8  // 1 = cluster0 WDT counter enabled
#define GS_PMU_CL1_NONCPU_OUT_WDT_CNTEN  BIT7  // 1 = cluster1 WDT counter enabled
#define GS_PMU_RST_STAT_CL0_WDTRESET    BIT0
#define GS_PMU_RST_STAT_CL1_WDTRESET    BIT1

//
// EL3 service used by Linux to write protected PMU registers (documented in
// gs101-pmu.c; listed for reference only, NOT used by TensorG2Pkg).
//
#define TENSOR_SMC_PMU_SEC_REG  0x82000504
#define TENSOR_PMUREG_READ      0
#define TENSOR_PMUREG_WRITE     1
#define TENSOR_PMUREG_RMW       2
