/** @file
  Google Tensor G2 (gs201) SoC address map (the subset used by TensorG2Pkg).

  Sources (treat as the ground truth for every value in this file):
  [GS201-DT]  Pixel 7a ("lynx") Android kernel device tree:
              https://android.googlesource.com/kernel/gs/+/refs/heads/android-gs-lynx-5.10-android13-d4/arch/arm64/boot/dts/google/gs201.dtsi
              https://android.googlesource.com/kernel/gs/+/refs/heads/android-gs-lynx-5.10-android13-d4/arch/arm64/boot/dts/google/gs201-ufs.dtsi
  [GS101-DT]  Mainline Linux arch/arm64/boot/dts/exynos/google/gs101.dtsi
              (Tensor G1; every address below is identical there).

  These are the default values of the TensorG2Pkg PCDs; drivers use the PCDs,
  not these macros, so a platform can override them. Nothing here has been
  validated on real hardware yet.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// Debug UART: USI0_UART in PERIC0. [GS201-DT] serial_0: uart@10A00000,
// "samsung,usi-serial-v2", samsung,fifo-size = <256>, reg-io-width = <4>,
// samsung,dbg-uart-baud = <115200>. The USI v2 wrapper registers start at
// +0xC0 ([GS101-DT] usi@10a000c0 { serial@10a00000 { reg = <.. 0xc0> } }).
//
#define TENSOR_G2_UART0_BASE  0x10A00000ULL
#define TENSOR_G2_UART0_FIFO  256

//
// Watchdogs. [GS201-DT] watchdog_cl0@10060000 ("google,gs201-cl0-wdt") and
// watchdog_cl1@10070000 ("google,gs201-cl1-wdt", use_multistage_wdt), both
// clocked from OSCCLK, timeout-sec = <30>.
//
#define TENSOR_G2_WDT_CL0_BASE  0x10060000ULL
#define TENSOR_G2_WDT_CL1_BASE  0x10070000ULL

//
// Oscillator. [GS201-DT] ext_24_5m: clock-frequency = <24576000>; the ARM
// generic timer runs at the same rate.
//
#define TENSOR_G2_OSCCLK_HZ  24576000U

//
// PMU_ALIVE. [GS201-DT] pmu_system_controller: system-controller@18060000,
// compatible "samsung,gs101-pmu". Writable only from EL3 (see ExynosWdt.h).
//
#define TENSOR_G2_PMU_ALIVE_BASE  0x18060000ULL

//
// UFS (embedded, HSI2 block). [GS201-DT] gs201-ufs.dtsi ufs@0x14700000:
//   <0x14700000 0x200>   HCI standard (UFSHCI 3.x register file)
//   <0x14701100 0x200>   Vendor specific HCI registers
//   <0x14780000 0xa000>  UNIPRO
//   <0x14600000 0x100>   UFS protector (secure, not accessible)
//   <0x14704000 0x3000>  PHY (PMA)
//   <0x14708000 0x804>   CPORT logger
// SYSREG_HSI2 system-controller@14420000, IO coherency at +0x710 (mask 0x3).
//
#define TENSOR_G2_UFS_HCI_BASE        0x14700000ULL
#define TENSOR_G2_UFS_HCI_SIZE        0x200
#define TENSOR_G2_UFS_VS_BASE         0x14701100ULL
#define TENSOR_G2_UFS_UNIPRO_BASE     0x14780000ULL
#define TENSOR_G2_UFS_PHY_BASE        0x14704000ULL
#define TENSOR_G2_SYSREG_HSI2_BASE    0x14420000ULL
#define TENSOR_G2_SYSREG_HSI2_UFS_IOCC  0x710
#define TENSOR_G2_UFS_PROTECTOR_BASE  0x14600000ULL    // secure (FMP/UFSP)
#define TENSOR_G2_UFS_IRQ_SPI         453              // coordinator notes, gs201.h
#define TENSOR_G2_PMU_UFS_PHY_ISO     0x3EC8           // PMU offset, bit 0; EL3-only write

//
// DMA from the UFS controller is filtered by the HSI2 System MMU / S2MPU
// (gs201-s2mpu.dtsi: s2mpu_hsi2 at 0x145E0000). TensorG2Pkg does not program it.
//
#define TENSOR_G2_S2MPU_HSI2_BASE     0x145E0000ULL

//
// GPIO controllers, see TensorG2Gpio.h.
//
#define TENSOR_G2_GPIO_ALIVE_BASE_ADDR      0x180D0000ULL
#define TENSOR_G2_GPIO_FAR_ALIVE_BASE_ADDR  0x180E0000ULL
