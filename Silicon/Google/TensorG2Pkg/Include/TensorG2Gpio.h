/** @file
  Google Tensor G2 (gs201) GPIO (Samsung pin controller) definitions: the
  subset needed by the Pixel 7a platform (volume keys).

  Sources:
  - gs201.dtsi: pinctrl_0: pinctrl@180D0000 (GPIO_ALIVE),
                pinctrl_1: pinctrl@180E0000 (GPIO_FAR_ALIVE).
  - drivers/pinctrl/samsung/pinctrl-gs201.c (Pixel 7a kernel,
    android-gs-lynx-5.10-android13-d4): bank_type_7 registers
    { CON 0x00, DAT 0x04, PUD 0x08, DRV 0x0C }; ALIVE banks gpa0..gpa5 at
    0x00..0xA0, gpa9 at 0xC0, gpa10 at 0xE0; FAR_ALIVE banks gpa6 at 0x00,
    gpa7 at 0x20, gpa8 at 0x40, gpa11 at 0x60.
  - gs201-common.dtsi: gpio_keys KEY_VOLUMEDOWN = <&gpa10 1 0xf>
    ("VOL_DN_L"), KEY_VOLUMEUP = gpa8-5 ("VOL_UP_L"), both active low;
    the power key comes from the S2MPG12 PMIC (not a GPIO here).

  The keys are read-only inputs already configured by the bootloader; only
  the DAT register needs to be read. Nothing here was verified on hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#define TENSOR_G2_GPIO_ALIVE_BASE      0x180D0000ULL
#define TENSOR_G2_GPIO_FAR_ALIVE_BASE  0x180E0000ULL

//
// Per-bank register offsets (bank_type_7, alive/far-alive banks).
//
#define TENSOR_G2_GPIO_CON  0x00   // 4 bits per pin: 0 = input, 1 = output, 0xF = EINT
#define TENSOR_G2_GPIO_DAT  0x04   // 1 bit per pin
#define TENSOR_G2_GPIO_PUD  0x08
#define TENSOR_G2_GPIO_DRV  0x0C

//
// Bank offsets used by the platform.
//
#define TENSOR_G2_GPIO_BANK_GPA10  0xE0   // in GPIO_ALIVE
#define TENSOR_G2_GPIO_BANK_GPA8   0x40   // in GPIO_FAR_ALIVE

//
// Volume keys (active low: the bit reads 0 while the key is pressed).
//
#define TENSOR_G2_VOLDOWN_DAT_REG  (TENSOR_G2_GPIO_ALIVE_BASE + TENSOR_G2_GPIO_BANK_GPA10 + TENSOR_G2_GPIO_DAT) // 0x180D00E4
#define TENSOR_G2_VOLDOWN_BIT      BIT1                                                                       // gpa10-1
#define TENSOR_G2_VOLUP_DAT_REG    (TENSOR_G2_GPIO_FAR_ALIVE_BASE + TENSOR_G2_GPIO_BANK_GPA8 + TENSOR_G2_GPIO_DAT) // 0x180E0044
#define TENSOR_G2_VOLUP_BIT        BIT5                                                                       // gpa8-5
