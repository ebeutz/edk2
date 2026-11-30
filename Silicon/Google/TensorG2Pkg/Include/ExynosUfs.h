/** @file
  Exynos UFS host controller vendor-specific register definitions (the
  "Vendor specific" region at HCI + 0x1100 on gs101/gs201).

  Sources:
  - Pixel 7a Android kernel drivers/scsi/ufs/ufs-vs-regs.h and ufs-exynos.c
    (android-gs-lynx-5.10-android13-d4).
  - Mainline Linux drivers/ufs/host/ufs-exynos.c (gs101_ufs_drvs).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#define EXYNOS_UFS_HCI_TXPRDT_ENTRY_SIZE     0x00   // [4:0] log2(PRDT entry size), BIT31 prefetch
#define EXYNOS_UFS_HCI_RXPRDT_ENTRY_SIZE     0x04
#define EXYNOS_UFS_PRDT_PREFETCH_EN          BIT31
#define EXYNOS_UFS_PRDT_SIZE_MASK            0x1F
#define EXYNOS_UFS_HCI_1US_TO_CNT_VAL        0x0C
#define EXYNOS_UFS_HCI_UTRL_NEXUS_TYPE       0x40   // bit n: slot n carries a SCSI command
#define EXYNOS_UFS_HCI_UTMRL_NEXUS_TYPE      0x44
#define EXYNOS_UFS_HCI_SW_RST                0x50   // BIT0 link, BIT1 UniPro
#define EXYNOS_UFS_HCI_DATA_REORDER          0x60
#define EXYNOS_UFS_HCI_AXIDMA_RWDATA_BURST_LEN  0x6C
#define EXYNOS_UFS_HCI_GPIO_OUT              0x70   // BIT0 = device RST_n
#define EXYNOS_UFS_HCI_UFSHCI_V2P1_CTRL      0x8C
#define EXYNOS_UFS_HCI_CLKSTOP_CTRL          0xB0
#define EXYNOS_UFS_HCI_FORCE_HCS             0xB4   // a.k.a. HCI_MISC
#define EXYNOS_UFS_HCI_IOP_ACG_DISABLE       0x100

//
// SYSREG_HSI2 + 0x710: UFS IO coherency (gs201-ufs.dtsi ufs-iocc,
// mainline UFS_GS101_RD_SHARABLE / UFS_GS101_WR_SHARABLE).
//
#define GS_SYSREG_HSI2_UFS_IOCC_OFFSET  0x710
#define GS_SYSREG_HSI2_UFS_IOCC_MASK    (BIT1 | BIT0)

//
// UPIU transaction codes (JESD220), used to classify a request.
//
#define UFS_UPIU_TRANS_NOP_OUT     0x00
#define UFS_UPIU_TRANS_COMMAND     0x01
#define UFS_UPIU_TRANS_TASK_MAN    0x04
#define UFS_UPIU_TRANS_QUERY_REQ   0x16
