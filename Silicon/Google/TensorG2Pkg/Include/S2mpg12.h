/** @file
  Samsung S2MPG12 (gs201 main PMIC) register subset used by TensorG2Pkg.

  The PMIC is only reachable through ACPM (see Library/ExynosAcpmLib.h). A
  register is addressed by (bus, type, reg): type selects the register block.

  Sources (register addresses only; this file is an independent BSD-licensed
  description):
  - kernel/google-modules/soc/gs (android-gs-lynx-6.1-android16):
      include/linux/mfd/samsung/s2mpg12-register.h
      include/linux/mfd/samsung/rtc-s2mpg12.h
      drivers/mfd/s2mpg12-core.c   (I2C_ADDR_TOP/PMIC/RTC/... = type values)
      drivers/mfd/s2mpg12-irq.c    (STATUS1.PWRON is the power key level)
      drivers/rtc/rtc-s2mpg12.c    (RUDR/WUDR update protocol, 24 h binary)
  - Linux mainline drivers/mfd/sec-acpm.c (same type values and
    clear-on-read INTx ranges for the gs101 S2MPG10/11 siblings).

  Nothing here was verified on hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// Register blocks ("type", ACPM cmd[0] bits 11:8).
//
#define S2MPG12_TYPE_COMMON   0x0
#define S2MPG12_TYPE_PM       0x1
#define S2MPG12_TYPE_RTC      0x2
#define S2MPG12_TYPE_METER    0xA
#define S2MPG12_TYPE_WLWP     0xB
#define S2MPG12_TYPE_GPIO     0xC
#define S2MPG12_TYPE_MT_TRIM  0xE
#define S2MPG12_TYPE_TRIM     0xF

//
// COMMON block.
//
#define S2MPG12_COMMON_IBI0    0x05   // IBI0..IBI3: interrupt sources (0x05..0x08)
#define S2MPG12_COMMON_IBI3    0x08
#define S2MPG12_COMMON_CHIPID  0x0B

//
// PM block.
//
#define S2MPG12_PM_INT1       0x00    // INT1..INT5 (0x00..0x04) are clear-on-read
#define S2MPG12_PM_INT5       0x04
#define S2MPG12_PM_INT1M      0x05
#define S2MPG12_PM_STATUS1    0x0A
#define S2MPG12_PM_STATUS2    0x0B
#define S2MPG12_PM_PWRONSRC   0x0C

#define S2MPG12_STATUS1_PWRON  BIT0   // 1 = power key currently pressed

//
// METER and GPIO blocks: interrupt registers (clear-on-read).
//
#define S2MPG12_METER_INT1  0x00
#define S2MPG12_METER_INT2  0x01
#define S2MPG12_GPIO_INT1   0x00
#define S2MPG12_GPIO_INT2   0x01

//
// RTC block.
//
#define S2MPG12_RTC_CTRL    0x00
#define S2MPG12_RTC_UPDATE  0x01
#define S2MPG12_RTC_MSEC    0x05
#define S2MPG12_RTC_SEC     0x06
#define S2MPG12_RTC_MIN     0x07
#define S2MPG12_RTC_HOUR    0x08
#define S2MPG12_RTC_WEEK    0x09
#define S2MPG12_RTC_DAY     0x0A
#define S2MPG12_RTC_MON     0x0B
#define S2MPG12_RTC_YEAR    0x0C

#define S2MPG12_RTC_TIME_REG_COUNT  7    // SEC, MIN, HOUR, WEEK, DAY, MON, YEAR

// RTC_CTRL
#define S2MPG12_RTC_CTRL_BCD_EN   BIT0   // Linux programs 0 (binary)
#define S2MPG12_RTC_CTRL_MODEL24  BIT1   // Linux programs 1 (24-hour)

// RTC_UPDATE
#define S2MPG12_RTC_UPDATE_RUDR    BIT0  // 0->1: latch counters into the read buffer
#define S2MPG12_RTC_UPDATE_WUDR    BIT1  // 0->1: commit the time buffer to the counters
#define S2MPG12_RTC_UPDATE_FREEZE  BIT2
#define S2MPG12_RTC_UPDATE_AUDR    BIT4  // 0->1: commit the alarm buffer

// RTC_HOUR
#define S2MPG12_RTC_HOUR_PM  BIT6
