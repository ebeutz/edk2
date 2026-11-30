/** @file
  Samsung/Exynos UART register definitions (S5PV210/Exynos4210 layout as used
  by the Google gs101/gs201 "USI" UARTs).

  Sources:
  - Linux include/linux/serial_s3c.h (register offsets and bit fields).
  - Linux drivers/tty/serial/samsung_tty.c: gs101_serial_drv_data uses
    S5PV210_UFSTAT_* FIFO fields, UPIO_MEM32 (32-bit accesses only),
    has_divslot + has_fracval (UFRACVAL), num_clks = 1.
  - Linux drivers/soc/samsung/exynos-usi.c (USI_CON / USI_OPTION).
  - gs201.dtsi bootargs: earlycon=exynos4210,mmio32,0x10A00000 (the
    exynos4210 earlycon uses the S5PV210 UFSTAT layout).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// Register offsets (all registers are accessed as 32-bit words).
//
#define EXYNOS_ULCON     0x00         // Line control
#define EXYNOS_UCON      0x04         // Control
#define EXYNOS_UFCON     0x08         // FIFO control
#define EXYNOS_UMCON     0x0C         // Modem control
#define EXYNOS_UTRSTAT   0x10         // TX/RX status
#define EXYNOS_UERSTAT   0x14         // RX error status
#define EXYNOS_UFSTAT    0x18         // FIFO status
#define EXYNOS_UMSTAT    0x1C         // Modem status
#define EXYNOS_UTXH      0x20         // TX holding (write)
#define EXYNOS_URXH      0x24         // RX buffer (read)
#define EXYNOS_UBRDIV    0x28         // Baud rate divisor (integer part - 1)
#define EXYNOS_UFRACVAL  0x2C         // Baud rate divisor fraction (1/16ths)
#define EXYNOS_UINTP     0x30         // Interrupt pending
#define EXYNOS_UINTSP    0x34         // Interrupt source pending
#define EXYNOS_UINTM     0x38         // Interrupt mask

//
// USI v2 wrapper registers, relative to the UART base (the USI block sits
// at UART base + 0xC0; exynos-usi.c USI_CON = 0x04, USI_OPTION = 0x08).
//
#define EXYNOS_USI_CON                0xC4
#define EXYNOS_USI_CON_RESET          BIT0
#define EXYNOS_USI_OPTION             0xC8
#define EXYNOS_USI_OPTION_CLKREQ_ON   BIT1
#define EXYNOS_USI_OPTION_CLKSTOP_ON  BIT2

//
// ULCON
//
#define EXYNOS_ULCON_CS_MASK    (BIT1 | BIT0)
#define EXYNOS_ULCON_CS5        0x0
#define EXYNOS_ULCON_CS6        0x1
#define EXYNOS_ULCON_CS7        0x2
#define EXYNOS_ULCON_CS8        0x3
#define EXYNOS_ULCON_STOPB      BIT2
#define EXYNOS_ULCON_PMASK      (0x7 << 3)
#define EXYNOS_ULCON_PNONE      (0x0 << 3)
#define EXYNOS_ULCON_PODD       (0x4 << 3)
#define EXYNOS_ULCON_PEVEN      (0x5 << 3)
#define EXYNOS_ULCON_PMARK      (0x6 << 3)   // forced 1 (S3C datasheets)
#define EXYNOS_ULCON_PSPACE     (0x7 << 3)   // forced 0 (S3C datasheets)
#define EXYNOS_ULCON_IRM        BIT6
#define EXYNOS_ULCON_CFG_MASK   (EXYNOS_ULCON_CS_MASK | EXYNOS_ULCON_STOPB | EXYNOS_ULCON_PMASK)

//
// UCON (S3C64XX_UCON_* in serial_s3c.h)
//
#define EXYNOS_UCON_RXMODE_MASK   (0x3 << 0)
#define EXYNOS_UCON_RXMODE_CPU    (0x1 << 0)   // interrupt/polling mode
#define EXYNOS_UCON_TXMODE_MASK   (0x3 << 2)
#define EXYNOS_UCON_TXMODE_CPU    (0x1 << 2)
#define EXYNOS_UCON_SBREAK        BIT4
#define EXYNOS_UCON_LOOPBACK      BIT5
#define EXYNOS_UCON_ERRINT_EN     BIT6
#define EXYNOS_UCON_TIMEOUT_EN    BIT7
#define EXYNOS_UCON_RXINT_LEVEL   BIT8
#define EXYNOS_UCON_TXINT_LEVEL   BIT9

//
// UFCON
//
#define EXYNOS_UFCON_FIFOMODE     BIT0
#define EXYNOS_UFCON_RESETRX      BIT1
#define EXYNOS_UFCON_RESETTX      BIT2

//
// UMCON / UMSTAT
//
#define EXYNOS_UMCON_RTS          BIT0   // S3C2410_UMCOM_RTS_LOW
#define EXYNOS_UMCON_AFC          BIT4   // S3C2410_UMCOM_AFC (auto flow control)
#define EXYNOS_UMSTAT_CTS         BIT0

//
// UTRSTAT
//
#define EXYNOS_UTRSTAT_RXDR       BIT0   // RX buffer has data
#define EXYNOS_UTRSTAT_TXFE       BIT1   // TX buffer (FIFO) empty
#define EXYNOS_UTRSTAT_TXE        BIT2   // Transmitter (FIFO + shifter) empty

//
// UERSTAT
//
#define EXYNOS_UERSTAT_OVERRUN    BIT0
#define EXYNOS_UERSTAT_PARITY     BIT1
#define EXYNOS_UERSTAT_FRAME      BIT2
#define EXYNOS_UERSTAT_BREAK      BIT3

//
// UFSTAT, S5PV210/Exynos layout (S5PV210_UFSTAT_* in serial_s3c.h), used by
// gs101_serial_drv_data in samsung_tty.c.
//
#define EXYNOS_UFSTAT_RXCNT_MASK   0x000000FFU
#define EXYNOS_UFSTAT_RXCNT_SHIFT  0
#define EXYNOS_UFSTAT_RXFULL       BIT8
#define EXYNOS_UFSTAT_RXERR        BIT9   // Exynos datasheets; informational only
#define EXYNOS_UFSTAT_TXCNT_MASK   0x00FF0000U
#define EXYNOS_UFSTAT_TXCNT_SHIFT  16
#define EXYNOS_UFSTAT_TXFULL       BIT24

//
// UINTM / UINTP
//
#define EXYNOS_UINT_RXD           BIT0
#define EXYNOS_UINT_ERROR         BIT1
#define EXYNOS_UINT_TXD           BIT2
#define EXYNOS_UINT_MODEM         BIT3
#define EXYNOS_UINT_ALL           (EXYNOS_UINT_RXD | EXYNOS_UINT_ERROR | EXYNOS_UINT_TXD | EXYNOS_UINT_MODEM)
