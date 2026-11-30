/** @file
  Register layout of the Samsung/Exynos HSI2C controller as used on Google
  Tensor G2 (gs201), plus the USI v2 wrapper and GPIO bank fields this
  library needs.

  Facts (offsets and bit positions) were taken from:
  - Pixel 7a kernel, drivers/i2c/busses/i2c-exynos5.c in
    https://android.googlesource.com/kernel/google-modules/soc/gs/
    (branch android-gs-lynx-6.1-android16)
  - mainline Linux drivers/i2c/busses/i2c-exynos5.c (exynos7+ INT_STATUS
    error bits 8..11).
  - gs201 device tree (gs201-usi.dtsi): "samsung,usi-i2c-v2",
    samsung,usi-offset, USI_CON/USI_OPTION at +0xC4/+0xC8.
  Those sources are GPL; this file only restates register facts.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef EXYNOS_HSI2C_REGS_H_
#define EXYNOS_HSI2C_REGS_H_

#define HSI2C_CTL           0x00
#define HSI2C_FIFO_CTL      0x04
#define HSI2C_TRAILING_CTL  0x08
#define HSI2C_INT_ENABLE    0x20
#define HSI2C_INT_STATUS    0x24
#define HSI2C_FIFO_STATUS   0x30
#define HSI2C_TX_DATA       0x34
#define HSI2C_RX_DATA       0x38
#define HSI2C_CONF          0x40
#define HSI2C_AUTO_CONF     0x44
#define HSI2C_TIMEOUT       0x48
#define HSI2C_TRANS_STATUS  0x50
#define HSI2C_TIMING_FS1    0x60
#define HSI2C_TIMING_FS2    0x64
#define HSI2C_TIMING_FS3    0x68
#define HSI2C_ADDR          0x70

//
// USI v2 wrapper registers inside the HSI2C MMIO window.
//
#define HSI2C_USI_CON         0xC4
#define HSI2C_USI_CON_RESET   BIT0   // active high, 1 after reset
#define HSI2C_USI_OPTION      0xC8

//
// SYSREG USI SW_CONF (samsung,usi-phandle + samsung,usi-offset).
//
#define USI_SW_CONF_MASK  0x7
#define USI_SW_CONF_I2C   0x4

// CTL
#define HSI2C_CTL_MASTER   BIT3
#define HSI2C_CTL_RXCHON   BIT6
#define HSI2C_CTL_TXCHON   BIT7
#define HSI2C_CTL_SW_RST   BIT31

// FIFO_CTL
#define HSI2C_FIFO_CTL_RXFIFO_EN    BIT0
#define HSI2C_FIFO_CTL_TXFIFO_EN    BIT1
#define HSI2C_FIFO_CTL_RXTRIG(x)    ((UINT32)(x) << 4)
#define HSI2C_FIFO_CTL_TXTRIG(x)    ((UINT32)(x) << 16)
#define HSI2C_FIFO_TRIG_MAX         8

// TRAILING_CTL
#define HSI2C_TRAILING_COUNT_MAX  0xFFFFFF

// INT_ENABLE / INT_STATUS
#define HSI2C_INT_TRANS_DONE    BIT7
#define HSI2C_INT_TRANS_ABORT   BIT8
#define HSI2C_INT_NO_DEV_ACK    BIT9
#define HSI2C_INT_NO_DEV        BIT10
#define HSI2C_INT_TIMEOUT       BIT11
#define HSI2C_INT_ERRORS        (HSI2C_INT_TRANS_ABORT | HSI2C_INT_NO_DEV_ACK | \
                                 HSI2C_INT_NO_DEV | HSI2C_INT_TIMEOUT)

// FIFO_STATUS
#define HSI2C_FIFO_TX_LEVEL(x)   ((x) & 0x7F)
#define HSI2C_FIFO_TX_FULL       BIT7
#define HSI2C_FIFO_TX_EMPTY      BIT8
#define HSI2C_FIFO_RX_LEVEL(x)   (((x) >> 16) & 0x7F)
#define HSI2C_FIFO_RX_EMPTY      BIT24
#define HSI2C_TX_FIFO_DEPTH      16   // conservative (Linux EXYNOS5_FIFO_SIZE)

// CONF
#define HSI2C_CONF_AUTO_MODE  BIT31
#define HSI2C_CONF_HS_MODE    BIT29

// AUTO_CONF
#define HSI2C_AUTO_CONF_LEN_MASK         0xFFFF
#define HSI2C_AUTO_CONF_READ_WRITE       BIT16
#define HSI2C_AUTO_CONF_STOP_AFTER_TRANS BIT17
#define HSI2C_AUTO_CONF_MASTER_RUN       BIT31

// TIMEOUT
#define HSI2C_TIMEOUT_EN  BIT31

// TRANS_STATUS
#define HSI2C_TRANS_MASTER_BUSY   BIT17
#define HSI2C_TRANS_MASTER_ST(x)  ((x) & 0xF)

// TIMING_FS*
#define HSI2C_FS1_START_HD_SHIFT  16
#define HSI2C_FS1_START_HD_MASK   (0xFFu << HSI2C_FS1_START_HD_SHIFT)
#define HSI2C_FS2_SCL_H_SHIFT     0
#define HSI2C_FS2_SCL_H_MASK      0xFFu
#define HSI2C_FS3_CLK_DIV_SHIFT   16
#define HSI2C_FS3_CLK_DIV_MASK    (0xFFu << HSI2C_FS3_CLK_DIV_SHIFT)

// ADDR
#define HSI2C_ADDR_SLV_MASK         0x3FFu
#define HSI2C_ADDR_MAS_SHIFT        10
#define HSI2C_ADDR_MAS_MASK         (0x3FFu << HSI2C_ADDR_MAS_SHIFT)
#define HSI2C_ADDR_MASTER_ID_SHIFT  24
#define HSI2C_ADDR_MASTER_ID_MASK   (0xFFu << HSI2C_ADDR_MASTER_ID_SHIFT)
#define HSI2C_ADDR_MASTER_ID_FS     0x7   // what Linux uses outside HS mode

//
// Samsung/Exynos GPIO bank (gs201 "bank_type_6"): 4-bit CON field per pin,
// 1-bit DAT per pin.
//
#define GPIO_CON          0x0
#define GPIO_DAT          0x4
#define GPIO_CON_INPUT    0x0
#define GPIO_CON_OUTPUT   0x1
#define GPIO_CON_SHIFT(p) ((UINT32)(p) * 4)
#define GPIO_CON_MASK(p)  (0xFu << GPIO_CON_SHIFT (p))

#endif // EXYNOS_HSI2C_REGS_H_
