/** @file
  ACPM shared-SRAM layout, mailbox registers and PMIC message format.

  Layout facts (offsets of 32-bit fields) were taken from:
  - kernel/google-modules/soc/gs (android-gs-lynx-6.1-android16)
      drivers/soc/google/acpm/fw_header/framework.h (struct acpm_framework,
      struct ipc_channel, struct channel_info), acpm_ipc.c/.h, acpm_mfd.c,
      include/soc/google/acpm_mfd.h, include/soc/google/acpm_ipc_ctrl.h
  - Linux mainline drivers/firmware/samsung/exynos-acpm.c (struct acpm_shmem,
    struct acpm_chan_shmem), exynos-acpm-pmic.c, drivers/mailbox/exynos-mailbox.c
  Both describe the same 72-byte channel descriptor.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// struct acpm_framework ("initdata"), at SRAM + initdata offset.
//
#define ACPM_FW_IPC_CHANNELS   0x08   // SRAM offset of the channel descriptor array
#define ACPM_FW_NUM_IPC_CHANS  0x0C   // all channels (AP + CP + GNSS + ...)
#define ACPM_FW_IPC_AP_MAX     0x18   // number of AP channels (first entries)

//
// struct ipc_channel (72 bytes). The queue names are from the APM's point
// of view: the APM "RX" queue carries AP->APM requests, the APM "TX" queue
// carries APM->AP responses.
//
#define ACPM_CH_DESC_SIZE      72
#define ACPM_CH_ID             0x00
#define ACPM_CH_TYPE           0x0C   // 1 = queue, 2 = buffer
#define ACPM_CH_APM_RX_REAR    0x10   // AP request queue: rear (written by APM)
#define ACPM_CH_APM_RX_FRONT   0x14   // AP request queue: front (written by AP)
#define ACPM_CH_APM_RX_BASE    0x18   // AP request queue: base
#define ACPM_CH_APM_TX_REAR    0x28   // AP response queue: rear (written by AP)
#define ACPM_CH_APM_TX_FRONT   0x2C   // AP response queue: front (written by APM)
#define ACPM_CH_APM_TX_BASE    0x30   // AP response queue: base
#define ACPM_CH_QLEN           0x34   // entries per queue
#define ACPM_CH_MLEN           0x38   // bytes per entry
#define ACPM_CH_AP_POLL        0x44   // 1 = AP polls (no APM->AP interrupt)

#define ACPM_CH_TYPE_QUEUE   1U
#define ACPM_CH_TYPE_BUFFER  2U

//
// Sanity limits applied to the table read from SRAM.
//
#define ACPM_MAX_CHANNELS   32U
#define ACPM_MAX_QLEN       64U
#define ACPM_MAX_MLEN       256U
#define ACPM_MAX_DOORBELL   15U    // mailbox INTGR1 bits 15:0

//
// AP2APM mailbox registers (gs101/gs201 layout).
//
#define ACPM_MBOX_INTCR0  0x24     // AP side pending clear (W1C)
#define ACPM_MBOX_INTMR0  0x28     // AP side mask (not touched)
#define ACPM_MBOX_INTSR0  0x2C     // AP side status (diagnostics only)
#define ACPM_MBOX_INTGR1  0x40     // APM side generate: doorbell, BIT(channel id)

//
// Generic IPC header (cmd[0]).
//
#define ACPM_IPC_SEQ_SHIFT  16
#define ACPM_IPC_SEQ_MASK   0x3FU   // bits 21:16; 0 is never used
#define ACPM_IPC_SEQ_MAX    63U

//
// PMIC protocol: 4 x 32-bit words.
//   cmd[0]: [15:12] bus  [11:8] type  [7:0] reg  (+ sequence number)
//   cmd[1]: [7:0] function, [15:8] value / count / read result,
//           [23:16] update mask, [31:24] return code (response)
//   cmd[2]: bulk bytes 0..3, cmd[3]: bulk bytes 4..7 (or a ms time stamp)
//
#define ACPM_PMIC_MSG_WORDS  4U

#define ACPM_PMIC_REG_SHIFT    0
#define ACPM_PMIC_TYPE_SHIFT   8
#define ACPM_PMIC_BUS_SHIFT    12
#define ACPM_PMIC_FUNC_SHIFT   0
#define ACPM_PMIC_VALUE_SHIFT  8
#define ACPM_PMIC_RET_SHIFT    24

#define ACPM_PMIC_ADDR_MASK  0xFFFFU    // bus/type/reg bits of cmd[0]

#define ACPM_PMIC_FUNC_READ        0U
#define ACPM_PMIC_FUNC_WRITE       1U
#define ACPM_PMIC_FUNC_UPDATE      2U    // not used
#define ACPM_PMIC_FUNC_BULK_READ   3U
#define ACPM_PMIC_FUNC_BULK_WRITE  4U

//
// Give up on ACPM after this many consecutive timeouts.
//
#define ACPM_MAX_CONSECUTIVE_TIMEOUTS  2U

//
// Poll interval while waiting for a response ("determined experimentally"
// in mainline: 20 us).
//
#define ACPM_POLL_INTERVAL_US  20U
