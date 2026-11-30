/** @file
  Register facts for the Maxim MAX77759 ("MW") companion PMIC used on the
  Pixel 7a: USB-C port controller (TCPCI + vendor registers), top/PMIC block
  with the MAXQ mailbox, and the switching charger.

  Sources (GPL, used as references only; this file restates facts):
  [TCPCI]  mainline include/linux/usb/tcpci.h (USB-IF TCPCI register map)
  [TCPC]   soc/gs drivers/usb/typec/tcpm/google/tcpci_max77759.c,
           tcpci_max77759_vendor_reg.h, google_tcpci_shim.c
           (kernel/google-modules/soc/gs, android-gs-lynx-6.1-android16)
  [BMS]    kernel/google-modules/bms (android-gs-lynx-6.1-android16):
           max77759_A1_regs.h, max77759_regs.h, max77759.h,
           max77759_charger.c, max77759_usecase.c, max77729_pmic.c,
           max77759_maxq.c

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef MAX77759_H_
#define MAX77759_H_

//
// ---------------------------------------------------------------------------
// TCPC (I2C 0x25). 8-bit register addresses, 16-bit registers little endian.
// ---------------------------------------------------------------------------
//
#define TCPC_VENDOR_ID          0x00      // 16-bit
#define TCPC_PRODUCT_ID         0x02      // [TCPC] compares the low byte only
#define TCPC_BCD_DEV            0x04      // 16-bit, >= 2 means MAX77759 A1+
#define TCPC_ALERT              0x10      // 16-bit (read for logging only)
#define TCPC_TCPC_CTRL          0x19
#define TCPC_ROLE_CTRL          0x1A
#define TCPC_POWER_CTRL         0x1C
#define TCPC_CC_STATUS          0x1D
#define TCPC_POWER_STATUS       0x1E
#define TCPC_FAULT_STATUS       0x1F
#define TCPC_EXTENDED_STATUS    0x20
#define TCPC_COMMAND            0x23
#define TCPC_VBUS_VOLTAGE       0x70      // 16-bit

#define MAXIM_USB_VENDOR_ID     0x0B6A
#define MAX77759_TCPC_PID       0x59      // [TCPC] MAX77759_PRODUCT_ID
#define MAX77779_TCPC_PID       0x79      // later Pixels, not expected here

#define TCPC_TCPC_CTRL_ORIENTATION     BIT0
#define TCPC_TCPC_CTRL_EN_LK4CONN_ALRT BIT6

#define TCPC_ROLE_CTRL_DRP             BIT6
#define TCPC_ROLE_CTRL_RP_VAL_SHIFT    4
#define TCPC_ROLE_CTRL_RP_VAL_DEF      0x0
#define TCPC_ROLE_CTRL_CC2_SHIFT       2
#define TCPC_ROLE_CTRL_CC1_SHIFT       0
#define TCPC_ROLE_CTRL_CC_MASK         0x3
#define TCPC_ROLE_CTRL_CC_RP           0x1
#define TCPC_ROLE_CTRL_CC_RD           0x2
#define TCPC_ROLE_CTRL_CC_OPEN         0x3

#define TCPC_POWER_CTRL_FORCE_DISCHARGE  BIT2
#define TCPC_POWER_CTRL_AUTO_DISCHARGE   BIT4

#define TCPC_CC_STATUS_TOGGLING        BIT5   // "Looking4Connection"
#define TCPC_CC_STATUS_TERM            BIT4   // ConnectResult: 0 = we present Rp, 1 = Rd
#define TCPC_CC_STATUS_CC2(x)          (((x) >> 2) & 0x3)
#define TCPC_CC_STATUS_CC1(x)          ((x) & 0x3)
#define TCPC_CC_STATE_SRC_OPEN         0x0    // when TERM = 0 (we are Rp)
#define TCPC_CC_STATE_SRC_RA           0x1
#define TCPC_CC_STATE_SRC_RD           0x2

#define TCPC_POWER_STATUS_SINKING_VBUS  BIT0
#define TCPC_POWER_STATUS_VCONN_PRES    BIT1
#define TCPC_POWER_STATUS_VBUS_PRES     BIT2
#define TCPC_POWER_STATUS_VBUS_DET      BIT3   // VBUS detection enabled
#define TCPC_POWER_STATUS_SOURCING_VBUS BIT4
#define TCPC_POWER_STATUS_SRC_HI_VOLT   BIT5
#define TCPC_POWER_STATUS_UNINIT        BIT6
#define TCPC_POWER_STATUS_DBG_ACC_CON   BIT7

#define TCPC_EXTENDED_STATUS_VSAFE0V    BIT0

#define TCPC_CMD_DISABLE_VBUS_DETECT    0x22
#define TCPC_CMD_ENABLE_VBUS_DETECT     0x33
#define TCPC_CMD_DISABLE_SINK_VBUS      0x44
#define TCPC_CMD_SINK_VBUS              0x55
#define TCPC_CMD_DISABLE_SRC_VBUS       0x66
#define TCPC_CMD_SRC_VBUS_DEFAULT       0x77
#define TCPC_CMD_LOOK4CONNECTION        0x99

//
// MAX77759 TCPC vendor registers ([TCPC] tcpci_max77759_vendor_reg.h).
//
#define TCPC_VENDOR_CC_CTRL1            0x8C   // logged only
#define TCPC_VENDOR_CC_CTRL2            0x8D   // logged only
#define TCPC_VENDOR_CC_CTRL3            0x8E   // logged only
#define TCPC_VENDOR_EXTBST_CTRL         0x92   // drives the EXT_BST_EN pin
#define TCPC_VENDOR_EXTBST_EN           BIT0
#define TCPC_VENDOR_USBSW_CTRL          0x93   // USB D+/D- switch
#define TCPC_VENDOR_USBSW_CONNECT       0x09
#define TCPC_VENDOR_USBSW_DISCONNECT    0x00

//
// ---------------------------------------------------------------------------
// PMIC / top (I2C 0x66) and the MAXQ mailbox ([BMS] max77759_A1_regs.h,
// max77759_maxq.c, max77729_pmic.c).
// ---------------------------------------------------------------------------
//
#define PMIC_PMIC_ID                    0x00
#define PMIC_PMIC_ID_MW                 0x3B   // MAX77759
#define PMIC_PMIC_REVISION              0x01   // VER[7:3] REV[2:0]
#define PMIC_INTSRC                     0x22   // logged only
#define PMIC_DEVICE_ID                  0x60   // logged only
#define PMIC_DEVICE_REV                 0x61
#define PMIC_FW_REV                     0x62
#define PMIC_FW_SUB_REV                 0x63
#define PMIC_UIC_INT1                   0x64   // write 1 to clear
#define PMIC_UIC_INT1_APCMDRESI         BIT7   // MAXQ answered
#define PMIC_AP_DATAOUT0                0x81
#define PMIC_AP_DATAOUT32               0xA1   // writing it starts the command
#define PMIC_AP_DATAIN0                 0xB1

#define MAXQ_REQUEST_MAX_BYTES          33
#define MAXQ_REPLY_TIMEOUT_MS           200    // [BMS] MAXQ_REPLY_TIMEOUT_MS

#define MAXQ_OP_GPIO_CONTROL_READ       0x23   // req 1 byte, resp 2 bytes
#define MAXQ_OP_GPIO_CONTROL_WRITE      0x24   // req 2 bytes, resp 1 byte

//
// GPIO control byte returned/accepted by the MAXQ GPIO opcodes
// ([BMS] max77729_pmic.c). "GPIO5" = gpiochip offset 4 = max777x9_gpio 4.
//
#define MAXQ_GPIO5_DIR_OUT              BIT2   // 1 = output
#define MAXQ_GPIO5_VAL                  BIT3
#define MAXQ_GPIO6_DIR_OUT              BIT5
#define MAXQ_GPIO6_VAL                  BIT6

//
// ---------------------------------------------------------------------------
// Charger (I2C 0x69) ([BMS] max77759_A1_regs.h, max77759_regs.h).
// ---------------------------------------------------------------------------
//
#define CHG_INT_OK                      0xB4
#define CHG_INT_OK_CHGIN_OK             BIT6
#define CHG_INT_OK_WCIN_OK              BIT5
#define CHG_DETAILS_00                  0xB5   // CHGIN_DTLS[6:5] WCIN_DTLS[4:3]
#define CHG_DETAILS_01                  0xB6
#define CHG_DETAILS_02                  0xB7
#define CHG_CNFG_00                     0xB9
#define CHG_CNFG_00_MODE_MASK           0x0F
#define CHG_CNFG_00_BYPV_RAMP_BYPASS    BIT4
#define CHG_CNFG_00_CP_EN               BIT5
#define CHG_CNFG_06                     0xBF
#define CHG_CNFG_06_CHGPROT_MASK        (0x3 << 2)   // 0b11 = unlocked
#define CHG_CNFG_11                     0xC4   // VBYPSET, OTG voltage
#define CHG_CNFG_12                     0xC5
#define CHG_CNFG_12_WCINSEL             BIT6
#define CHG_CNFG_12_CHGINSEL            BIT5
#define CHG_CNFG_18                     0xCB
#define CHG_CNFG_18_OTG_V_PGM           BIT3

//
// CHG_CNFG_00.MODE values ([BMS] max77759_regs.h enum max77759_charger_modes).
//
#define CHG_MODE_ALL_OFF                0x0
#define CHG_MODE_BUCK_ON                0x4
#define CHG_MODE_CHGR_BUCK_ON           0x5
#define CHG_MODE_OTG_BOOST_ON           0xA

//
// CHG_CNFG_11 code for 5000 mV: (mV - 5000) / 50 ([BMS] max77759_usecase.c
// max77759_otg_vbyp_mv_to_code(); lynx DT has no max77759,usb-otg-mv so the
// driver default GS101_OTG_DEFAULT_MV = 5000 applies).
//
#define CHG_CNFG_11_OTG_VBYP_5000MV     0x00

#endif // MAX77759_H_
