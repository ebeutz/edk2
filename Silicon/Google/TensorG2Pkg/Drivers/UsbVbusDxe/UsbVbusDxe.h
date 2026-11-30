/** @file
  Private definitions of the Pixel 7a (lynx) USB VBUS (OTG source) driver.

  NOTE (tunables): every UVB_* value below is a candidate PCD. They are
  #defines only because TensorG2Pkg.dec is owned elsewhere; see README.md
  ("PCDs requested") for the proposed names. Values and their sources:

  [GS201-USI]   gs201-usi.dtsi   hsi2c_13: hsi2c@10D60000,
                samsung,usi-phandle = <&sysreg_peric1> (syscon@10C21000),
                samsung,usi-offset = <0x14>, default-clk = <200000000>,
                gpio_scl = <&gpp25 0>, gpio_sda = <&gpp25 1>
  [GS201-PIN]   gs201-pinctrl.dtsi hsi2c13_bus: gpp25-0/1, function 2;
                gs201.dtsi pinctrl_5: pinctrl@10C40000 (GPIO_PERIC1);
                soc/gs pinctrl-gs201.c: gpp25 bank at offset 0xA0
  [CLOUD-BATT]  gs201-cloudripper-battery.dtsi (included by lynx):
                &hsi2c_13 clock-frequency = <400000>,
                max77729pmic@66, max77759chrg@69, max77759fg@36
  [TYPEC]       gs201-common-typec.dtsi: &hsi2c_13 max77759tcpc@25
  [CMU]         soc/gs cal-if/gs201/cmucal-sfr.c: CMU_PERIC1 0x10C00000,
                CLK_CON_GAT_..._USI13_USI_IPCLKPORT_IPCLK 0x2050,
                ..._PCLK 0x2054 (CG_VAL bit 21, MANUAL bit 20,
                ENABLE_AUTOMATIC_CLKGATING bit 28), QCH_CON_USI13_USI 0x3048,
                PLL_CON0_MUX_CLKCMU_PERIC1_USI13_USI_USER 0x660 (SEL bit 4),
                CLK_CON_DIV_DIV_CLK_PERIC1_USI13_USI 0x1818 (DIVRATIO [3:0])
  (all from the android-gs-lynx-6.1-android16 kernel trees)

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef USB_VBUS_DXE_H_
#define USB_VBUS_DXE_H_

#include <Uefi.h>
#include <Library/ExynosHsI2cLib.h>
#include <Protocol/TensorG2UsbVbus.h>

#include "Max77759.h"

//
// ---- Bus ----------------------------------------------------------------
//
#define UVB_I2C_BASE               0x10D60000ULL   // [GS201-USI] hsi2c_13
#define UVB_I2C_USI_SW_CONF_ADDR   0x10C21014ULL   // [GS201-USI] sysreg_peric1 + 0x14
#define UVB_I2C_GPIO_BANK_BASE     0x10C400A0ULL   // [GS201-PIN] gpp25 CON
#define UVB_I2C_SCL_PIN            0
#define UVB_I2C_SDA_PIN            1
#define UVB_I2C_PIN_FUNCTION       2
#define UVB_I2C_BUS_HZ             400000          // [CLOUD-BATT]
#define UVB_I2C_SOURCE_CLOCK_HZ    200000000       // [GS201-USI] default-clk (only
                                                   // used if ABL left no timing)
//
// CMU_PERIC1 base, used READ-ONLY to check that ABL left the USI13 clocks
// ungated before touching the HSI2C block. 0 = skip the check.
//
#define UVB_CMU_PERIC1_BASE        0x10C00000ULL   // [CMU]
#define UVB_CMU_USI13_IPCLK_GATE   0x2050
#define UVB_CMU_USI13_PCLK_GATE    0x2054
#define UVB_CMU_USI13_QCH_CON      0x3048
#define UVB_CMU_USI13_MUX          0x0660
#define UVB_CMU_USI13_DIV          0x1818
#define UVB_CMU_GATE_MANUAL        BIT20
#define UVB_CMU_GATE_CG_VAL        BIT21
#define UVB_CMU_GATE_AUTO          BIT28

//
// ---- Slaves on hsi2c_13 ---------------------------------------------------
//
#define UVB_TCPC_ADDR              0x25   // [TYPEC] max77759tcpc@25
#define UVB_PMIC_ADDR              0x66   // [CLOUD-BATT] max77729pmic@66 ("also as max77759 pmic")
#define UVB_CHG_ADDR               0x69   // [CLOUD-BATT] max77759chrg@69

//
// ---- Policy / timing --------------------------------------------------------
//
// How long the FIRST SetVbus(TRUE) polls after arming DRP toggling. Later
// calls (the USB host driver retries every second on EFI_NOT_READY) only
// read CC_STATUS once, so a retry costs a few I2C reads.
#define UVB_CC_ARM_POLL_MS         300
// tCCDebounce: TCPM uses PD_T_CC_DEBOUNCE = 200 ms before SRC_ATTACHED.
#define UVB_CC_DEBOUNCE_MS         200
// After turning VBUS off: how long to wait (log only) for vSafe0V.
#define UVB_VSAFE0V_WAIT_MS        500
// gs101_otg_enable(): 5 ms between boost on and load switch.
#define UVB_BST_TO_LSW_MS          5
// gs101_otg_enable(): "time for VBUS to be on" 30 ms.
#define UVB_VBUS_RAMP_MS           30
// Extra time we allow for POWER_STATUS.VBUS_PRES after the ramp.
#define UVB_VBUS_PRESENT_TIMEOUT_MS 200
// gs101_to_standby() from OTG: 100 ms after boost off (discharge).
#define UVB_VBUS_OFF_SETTLE_MS     100

#define USB_VBUS_DEV_SIGNATURE     SIGNATURE_32 ('U', 'V', 'B', 'S')

///
/// Registers saved at driver entry and restored at SetVbus(FALSE) /
/// ExitBootServices.
///
typedef struct {
  UINT8      TcpcCtrl;
  UINT8      RoleCtrl;
  UINT8      PowerCtrl;
  UINT8      CcStatus;
  UINT8      PowerStatus;
  UINT8      ExtBstCtrl;
  UINT8      UsbSwCtrl;
  UINT8      ChgCnfg00;
  UINT8      ChgCnfg06;
  UINT8      ChgCnfg11;
  UINT8      ChgCnfg12;
  UINT8      ChgCnfg18;
  UINT8      MaxqGpio;
} UVB_SAVED_REGS;

///
/// What SetVbus(TRUE) has changed so far (drives rollback).
///
typedef struct {
  BOOLEAN    VbusDetect;
  BOOLEAN    Cc;
  BOOLEAN    TcpcSrcCmd;
  BOOLEAN    Insel;
  BOOLEAN    Bypass;
  BOOLEAN    BoostOn;
  BOOLEAN    ExtBst;
  BOOLEAN    Mode;
  BOOLEAN    UsbSw;
} UVB_CHANGES;

typedef struct {
  UINT32                         Signature;
  EFI_HANDLE                     Handle;
  TENSOR_G2_USB_VBUS_PROTOCOL    Vbus;
  EXYNOS_HSI2C_BUS               Bus;
  BOOLEAN                        ProbeOk;
  CONST CHAR8                    *ProbeError;
  BOOLEAN                        VbusOn;
  BOOLEAN                        Toggling;         // we armed DRP toggling
  BOOLEAN                        DebugAccessory;   // never touch CC again
  CONST CHAR8                    *LastNotReady;    // log de-duplication
  BOOLEAN                        InExitBootServices;
  UVB_SAVED_REGS                 Saved;
  UVB_CHANGES                    Changes;
  EFI_EVENT                      ExitBootServicesEvent;
} USB_VBUS_DEV;

#define USB_VBUS_DEV_FROM_PROTOCOL(a) \
  CR (a, USB_VBUS_DEV, Vbus, USB_VBUS_DEV_SIGNATURE)

#endif // USB_VBUS_DXE_H_
