/** @file
  Pixel 7a (lynx, Google Tensor G2 / gs201) USB-C VBUS source ("OTG") driver.

  Produces TENSOR_G2_USB_VBUS_PROTOCOL. SetVbus(TRUE) makes the phone a
  Type-C source that powers a bus-powered device; SetVbus(FALSE) and
  ExitBootServices put everything back the way ABL left it.

  Hardware (see README.md for sources and confidence):
    hsi2c_13 (0x10D60000) carries the Maxim MAX77759 companion PMIC:
      0x25  TCPC (TCPCI + vendor registers)
      0x66  top/PMIC block with the MAXQ mailbox (GPIO5 = OTG_BOOST_EN)
      0x69  charger
    lynx is "max77759,ext-otg-only": VBUS comes from an EXTERNAL boost
    enabled by MAX77759 GPIO5 (via MAXQ) and switched onto VBUS by the
    load switch driven from the TCPC EXT_BST_EN pin (VENDOR_EXTBST_CTRL).
    The charger itself stays in MODE 0 (all off) with CHGIN masked.

  Every register write mirrors what the Pixel kernel (tcpci_max77759.c +
  google_tcpci_shim.c + TCPM, max77759_charger.c + max77759_usecase.c)
  does for the lynx GSU_MODE_USB_OTG use case; differences are listed in
  README.md. Nothing here has run on hardware yet.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/ExynosHsI2cLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/TensorG2UsbVbus.h>

#include "UsbVbusDxe.h"

#define UVB_TAG  "UsbVbus: "

// ---------------------------------------------------------------------------
// Register access with logging
// ---------------------------------------------------------------------------

STATIC
CONST CHAR8 *
UvbChipName (
  IN UINT8  Addr
  )
{
  switch (Addr) {
    case UVB_TCPC_ADDR:
      return "tcpc";
    case UVB_PMIC_ADDR:
      return "pmic";
    case UVB_CHG_ADDR:
      return "chg";
    default:
      return "?";
  }
}

STATIC
VOID
UvbDelayMs (
  IN UINTN  Ms
  )
{
  MicroSecondDelay (Ms * 1000);
}

STATIC
EFI_STATUS
UvbRead8 (
  IN  USB_VBUS_DEV  *Dev,
  IN  UINT8         Addr,
  IN  UINT8         Reg,
  OUT UINT8         *Value
  )
{
  EFI_STATUS  Status;

  Status = ExynosHsI2cReadReg8 (&Dev->Bus, Addr, Reg, Value);
  if (EFI_ERROR (Status)) {
    *Value = 0;
    DEBUG ((DEBUG_ERROR, UVB_TAG "R %a[0x%02x] failed: %r\n", UvbChipName (Addr), Reg, Status));
  }

  return Status;
}

STATIC
EFI_STATUS
UvbRead16 (
  IN  USB_VBUS_DEV  *Dev,
  IN  UINT8         Addr,
  IN  UINT8         Reg,
  OUT UINT16        *Value
  )
{
  EFI_STATUS  Status;
  UINT8       Buffer[2];

  Status = ExynosHsI2cWriteRead (&Dev->Bus, Addr, &Reg, 1, Buffer, 2);
  if (EFI_ERROR (Status)) {
    *Value = 0;
    DEBUG ((DEBUG_ERROR, UVB_TAG "R16 %a[0x%02x] failed: %r\n", UvbChipName (Addr), Reg, Status));
    return Status;
  }

  *Value = (UINT16)(Buffer[0] | ((UINT16)Buffer[1] << 8));
  return EFI_SUCCESS;
}

/**
  Plain write, always logged at DEBUG_INFO.
**/
STATIC
EFI_STATUS
UvbWrite8 (
  IN USB_VBUS_DEV  *Dev,
  IN UINT8         Addr,
  IN UINT8         Reg,
  IN UINT8         Value,
  IN CONST CHAR8   *Why
  )
{
  EFI_STATUS  Status;

  Status = ExynosHsI2cWriteReg8 (&Dev->Bus, Addr, Reg, Value);
  DEBUG ((
    EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
    UVB_TAG "W %a[0x%02x] <- 0x%02x (%a): %r\n",
    UvbChipName (Addr),
    Reg,
    Value,
    Why,
    Status
    ));
  return Status;
}

/**
  Read-modify-write; skips the write when nothing changes. Logs old/new.
**/
STATIC
EFI_STATUS
UvbUpdate8 (
  IN USB_VBUS_DEV  *Dev,
  IN UINT8         Addr,
  IN UINT8         Reg,
  IN UINT8         Mask,
  IN UINT8         Value,
  IN CONST CHAR8   *Why
  )
{
  EFI_STATUS  Status;
  UINT8       Old;
  UINT8       New;

  Status = UvbRead8 (Dev, Addr, Reg, &Old);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  New = (UINT8)((Old & ~Mask) | (Value & Mask));
  if (New == Old) {
    DEBUG ((DEBUG_INFO, UVB_TAG "   %a[0x%02x] already 0x%02x (%a)\n", UvbChipName (Addr), Reg, Old, Why));
    return EFI_SUCCESS;
  }

  Status = ExynosHsI2cWriteReg8 (&Dev->Bus, Addr, Reg, New);
  DEBUG ((
    EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
    UVB_TAG "W %a[0x%02x] 0x%02x -> 0x%02x (%a): %r\n",
    UvbChipName (Addr),
    Reg,
    Old,
    New,
    Why,
    Status
    ));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Read back: some charger registers are write-protected (CHGPROT) and
  // ignore writes silently.
  //
  if (!EFI_ERROR (UvbRead8 (Dev, Addr, Reg, &Old)) && (Old != New)) {
    DEBUG ((
      DEBUG_WARN,
      UVB_TAG "   %a[0x%02x] reads back 0x%02x, expected 0x%02x\n",
      UvbChipName (Addr),
      Reg,
      Old,
      New
      ));
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UvbTcpcCommand (
  IN USB_VBUS_DEV  *Dev,
  IN UINT8         Command,
  IN CONST CHAR8   *Why
  )
{
  return UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_COMMAND, Command, Why);
}

// ---------------------------------------------------------------------------
// MAXQ mailbox (MAX77759 PMIC 0x66)
// ---------------------------------------------------------------------------

/**
  Issue one MAXQ opcode and fetch the reply. Mirrors max77759_maxq.c:
  request bytes -> AP_DATAOUT0.., a write to AP_DATAOUT32 starts it, reply
  at AP_DATAIN0 (byte 0 echoes the opcode). Linux waits for UIC_INT1.
  APCMDRESI by interrupt (or sleeps 200 ms in poll mode); we poll that bit
  for up to 200 ms and clear it (write-1-to-clear) like the Linux IRQ
  handler does.
**/
STATIC
EFI_STATUS
UvbMaxqCommand (
  IN  USB_VBUS_DEV  *Dev,
  IN  CONST UINT8   *Request,
  IN  UINTN         RequestLength,
  OUT UINT8         *Response,
  IN  UINTN         ResponseLength
  )
{
  EFI_STATUS  Status;
  UINT8       Buffer[1 + MAXQ_REQUEST_MAX_BYTES];
  UINT8       Reg;
  UINT8       Int1;
  UINTN       Ms;
  BOOLEAN     Answered;

  if ((RequestLength == 0) || (RequestLength > MAXQ_REQUEST_MAX_BYTES) || (ResponseLength == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = UvbWrite8 (Dev, UVB_PMIC_ADDR, PMIC_UIC_INT1, PMIC_UIC_INT1_APCMDRESI, "clear MAXQ APCMDRESI");
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Buffer[0] = PMIC_AP_DATAOUT0;
  CopyMem (&Buffer[1], Request, RequestLength);
  Status = ExynosHsI2cWrite (&Dev->Bus, UVB_PMIC_ADDR, Buffer, RequestLength + 1);
  DEBUG ((
    EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
    UVB_TAG "W pmic[0x%02x..] <- opcode 0x%02x + %u byte(s) [0x%02x] (MAXQ request): %r\n",
    PMIC_AP_DATAOUT0,
    Request[0],
    (UINT32)(RequestLength - 1),
    (RequestLength > 1) ? Request[1] : 0,
    Status
    ));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (RequestLength < MAXQ_REQUEST_MAX_BYTES) {
    Status = UvbWrite8 (Dev, UVB_PMIC_ADDR, PMIC_AP_DATAOUT32, 0, "MAXQ request go");
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Answered = FALSE;
  for (Ms = 0; Ms < MAXQ_REPLY_TIMEOUT_MS; Ms++) {
    UvbDelayMs (1);
    if (!EFI_ERROR (ExynosHsI2cReadReg8 (&Dev->Bus, UVB_PMIC_ADDR, PMIC_UIC_INT1, &Int1)) &&
        ((Int1 & PMIC_UIC_INT1_APCMDRESI) != 0))
    {
      Answered = TRUE;
      break;
    }
  }

  if (Answered) {
    UvbWrite8 (Dev, UVB_PMIC_ADDR, PMIC_UIC_INT1, PMIC_UIC_INT1_APCMDRESI, "ack MAXQ APCMDRESI");
  } else {
    DEBUG ((DEBUG_WARN, UVB_TAG "MAXQ: no APCMDRESI after %u ms, reading reply anyway\n", MAXQ_REPLY_TIMEOUT_MS));
  }

  Reg    = PMIC_AP_DATAIN0;
  Status = ExynosHsI2cWriteRead (&Dev->Bus, UVB_PMIC_ADDR, &Reg, 1, Response, ResponseLength);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "MAXQ: reply read failed: %r\n", Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "MAXQ: opcode 0x%02x reply [0x%02x 0x%02x] after %u ms\n",
    Request[0],
    Response[0],
    (ResponseLength > 1) ? Response[1] : 0,
    (UINT32)Ms
    ));

  if (Response[0] != Request[0]) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "MAXQ: reply opcode 0x%02x != request 0x%02x\n", Response[0], Request[0]));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UvbMaxqGpioRead (
  IN  USB_VBUS_DEV  *Dev,
  OUT UINT8         *Value
  )
{
  EFI_STATUS  Status;
  UINT8       Request;
  UINT8       Response[2];

  Request = MAXQ_OP_GPIO_CONTROL_READ;
  Status  = UvbMaxqCommand (Dev, &Request, 1, Response, sizeof (Response));
  if (!EFI_ERROR (Status)) {
    *Value = Response[1];
    DEBUG ((
      DEBUG_INFO,
      UVB_TAG "MAXQ GPIO control 0x%02x: GPIO5 %a=%u, GPIO6 %a=%u\n",
      *Value,
      ((*Value & MAXQ_GPIO5_DIR_OUT) != 0) ? "out" : "in",
      ((*Value & MAXQ_GPIO5_VAL) != 0) ? 1 : 0,
      ((*Value & MAXQ_GPIO6_DIR_OUT) != 0) ? "out" : "in",
      ((*Value & MAXQ_GPIO6_VAL) != 0) ? 1 : 0
      ));
  }

  return Status;
}

/**
  Set MAX77759 GPIO5 ("OTG_BOOST_EN", DT max77759,bst-on = <&max777x9_gpio 4>)
  the way max77759_gpio_set() does: read the control byte, refuse if GPIO5
  is not an output, change only the GPIO5 value bit, write if different.
**/
STATIC
EFI_STATUS
UvbSetBoostEnable (
  IN USB_VBUS_DEV  *Dev,
  IN BOOLEAN       On
  )
{
  EFI_STATUS  Status;
  UINT8       Old;
  UINT8       New;
  UINT8       Request[2];
  UINT8       Response[1];

  Status = UvbMaxqGpioRead (Dev, &Old);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Old & MAXQ_GPIO5_DIR_OUT) == 0) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "MAX77759 GPIO5 (OTG_BOOST_EN) is not an output (0x%02x)\n", Old));
    return EFI_DEVICE_ERROR;
  }

  New = On ? (UINT8)(Old | MAXQ_GPIO5_VAL) : (UINT8)(Old & ~MAXQ_GPIO5_VAL);
  if (New == Old) {
    DEBUG ((DEBUG_INFO, UVB_TAG "   MAXQ GPIO5 already %u\n", On ? 1 : 0));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_INFO, UVB_TAG "W MAXQ GPIO control 0x%02x -> 0x%02x (OTG_BOOST_EN=%u)\n", Old, New, On ? 1 : 0));
  Request[0] = MAXQ_OP_GPIO_CONTROL_WRITE;
  Request[1] = New;
  return UvbMaxqCommand (Dev, Request, sizeof (Request), Response, sizeof (Response));
}

// ---------------------------------------------------------------------------
// State dump
// ---------------------------------------------------------------------------

STATIC
UINT32
UvbVbusMilliVolts (
  IN USB_VBUS_DEV  *Dev
  )
{
  UINT16  Raw;

  //
  // TCPCI VBUS_VOLTAGE: [9:0] in 25 mV units, [11:10] scale (x1/x2/x4).
  // Only valid when POWER_CTRL.VBUS_VOLT_MON is 0 (monitoring enabled).
  //
  if (EFI_ERROR (UvbRead16 (Dev, UVB_TCPC_ADDR, TCPC_VBUS_VOLTAGE, &Raw))) {
    return 0;
  }

  return ((UINT32)(Raw & 0x3FF) * 25) << ((Raw >> 10) & 0x3);
}

STATIC
VOID
UvbDumpState (
  IN USB_VBUS_DEV  *Dev,
  IN CONST CHAR8   *When
  )
{
  UINT8  Tcpc[8];
  UINT8  Chg[8];

  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_TCPC_CTRL, &Tcpc[0]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, &Tcpc[1]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_CTRL, &Tcpc[2]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_CC_STATUS, &Tcpc[3]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &Tcpc[4]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_FAULT_STATUS, &Tcpc[5]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_EXTENDED_STATUS, &Tcpc[6]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_EXTBST_CTRL, &Tcpc[7]);
  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "[%a] TCPC: TCPC_CTRL=0x%02x ROLE_CTRL=0x%02x POWER_CTRL=0x%02x CC_STATUS=0x%02x "
    "POWER_STATUS=0x%02x FAULT=0x%02x EXT_STATUS=0x%02x EXTBST=0x%02x VBUS~%u mV\n",
    When,
    Tcpc[0],
    Tcpc[1],
    Tcpc[2],
    Tcpc[3],
    Tcpc[4],
    Tcpc[5],
    Tcpc[6],
    Tcpc[7],
    UvbVbusMilliVolts (Dev)
    ));

  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_INT_OK, &Chg[0]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_DETAILS_00, &Chg[1]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_DETAILS_01, &Chg[2]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_00, &Chg[3]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, &Chg[4]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_11, &Chg[5]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_12, &Chg[6]);
  UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_18, &Chg[7]);
  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "[%a] CHG: INT_OK=0x%02x DETAILS_00=0x%02x DETAILS_01=0x%02x CNFG_00=0x%02x "
    "CNFG_06=0x%02x CNFG_11=0x%02x CNFG_12=0x%02x CNFG_18=0x%02x\n",
    When,
    Chg[0],
    Chg[1],
    Chg[2],
    Chg[3],
    Chg[4],
    Chg[5],
    Chg[6],
    Chg[7]
    ));
}

// ---------------------------------------------------------------------------
// Probe
// ---------------------------------------------------------------------------

/**
  Read-only look at the CMU_PERIC1 gates of USI13 so that a gated clock is
  reported instead of hanging on the first HSI2C access.
**/
STATIC
BOOLEAN
UvbClocksLookOn (
  VOID
  )
{
  UINT32  IpClk;
  UINT32  PClk;
  UINT32  Mux;
  UINT32  Div;
  UINT32  Qch;

  if (UVB_CMU_PERIC1_BASE == 0) {
    return TRUE;
  }

  IpClk = MmioRead32 (UVB_CMU_PERIC1_BASE + UVB_CMU_USI13_IPCLK_GATE);
  PClk  = MmioRead32 (UVB_CMU_PERIC1_BASE + UVB_CMU_USI13_PCLK_GATE);
  Mux   = MmioRead32 (UVB_CMU_PERIC1_BASE + UVB_CMU_USI13_MUX);
  Div   = MmioRead32 (UVB_CMU_PERIC1_BASE + UVB_CMU_USI13_DIV);
  Qch   = MmioRead32 (UVB_CMU_PERIC1_BASE + UVB_CMU_USI13_QCH_CON);
  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "CMU_PERIC1 USI13: IPCLK gate=0x%08x PCLK gate=0x%08x QCH=0x%08x MUX=0x%08x (%a) DIV=0x%08x (/%u)\n",
    IpClk,
    PClk,
    Qch,
    Mux,
    ((Mux & BIT4) != 0) ? "CLKCMU_PERIC1_IP" : "OSCCLK",
    Div,
    (Div & 0xF) + 1
    ));

  //
  // MANUAL=1 with CG_VAL=0 is a clock forced off.
  //
  if ((((IpClk & UVB_CMU_GATE_MANUAL) != 0) && ((IpClk & UVB_CMU_GATE_CG_VAL) == 0)) ||
      (((PClk & UVB_CMU_GATE_MANUAL) != 0) && ((PClk & UVB_CMU_GATE_CG_VAL) == 0)))
  {
    return FALSE;
  }

  return TRUE;
}

STATIC
EFI_STATUS
UvbProbe (
  IN USB_VBUS_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  UINT16      Vid;
  UINT16      Bcd;
  UINT8       Pid;
  UINT8       Value;
  UINT8       Rev;
  UINT8       Info[4];
  UINTN       Ms;

  if (!UvbClocksLookOn ()) {
    Dev->ProbeError = "USI13 (hsi2c_13) clock is gated off in CMU_PERIC1; not touching the bus";
    return EFI_NOT_READY;
  }

  Dev->Bus.Base          = (UINTN)UVB_I2C_BASE;
  Dev->Bus.UsiSwConfAddr = (UINTN)UVB_I2C_USI_SW_CONF_ADDR;
  Dev->Bus.GpioBankBase  = (UINTN)UVB_I2C_GPIO_BANK_BASE;
  Dev->Bus.SclPin        = UVB_I2C_SCL_PIN;
  Dev->Bus.SdaPin        = UVB_I2C_SDA_PIN;
  Dev->Bus.PinFunction   = UVB_I2C_PIN_FUNCTION;
  Dev->Bus.FixPinMux     = TRUE;
  Dev->Bus.SourceClockHz = UVB_I2C_SOURCE_CLOCK_HZ;
  Dev->Bus.BusClockHz    = UVB_I2C_BUS_HZ;

  Status = ExynosHsI2cInit (&Dev->Bus);
  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "hsi2c_13 init failed";
    return Status;
  }

  //
  // TCPC identity ([TCPC] probe: PRODUCT_ID 0x59, BCD_DEV >= 2 for A1).
  //
  Status = UvbRead16 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_ID, &Vid);
  if (!EFI_ERROR (Status)) {
    Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_PRODUCT_ID, &Pid);
  }

  if (!EFI_ERROR (Status)) {
    Status = UvbRead16 (Dev, UVB_TCPC_ADDR, TCPC_BCD_DEV, &Bcd);
  }

  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "TCPC at 0x25 does not answer";
    return Status;
  }

  DEBUG ((DEBUG_INFO, UVB_TAG "TCPC 0x25: VID=0x%04x PID=0x%02x BCD_DEV=0x%04x\n", Vid, Pid, Bcd));
  if (Pid != MAX77759_TCPC_PID) {
    Dev->ProbeError = "TCPC at 0x25 is not a MAX77759 (PRODUCT_ID != 0x59)";
    return EFI_UNSUPPORTED;
  }

  if (Vid != MAXIM_USB_VENDOR_ID) {
    DEBUG ((DEBUG_WARN, UVB_TAG "TCPC VID 0x%04x is not Maxim's 0x%04x (continuing, PID matched)\n", Vid, MAXIM_USB_VENDOR_ID));
  }

  //
  // google_tcpci_shim_init() waits up to 2 s for POWER_STATUS.UNINIT to clear.
  //
  for (Ms = 0; Ms < 2000; Ms += 10) {
    Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &Value);
    if (EFI_ERROR (Status) || ((Value & TCPC_POWER_STATUS_UNINIT) == 0)) {
      break;
    }

    UvbDelayMs (10);
  }

  if (EFI_ERROR (Status) || ((Value & TCPC_POWER_STATUS_UNINIT) != 0)) {
    Dev->ProbeError = "TCPC stays in POWER_STATUS.UNINIT";
    return EFI_DEVICE_ERROR;
  }

  //
  // PMIC identity ([BMS] max77729_pmic.c: PMIC_ID 0x3B = MAX77759 "MW").
  //
  Status = UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_PMIC_ID, &Value);
  if (!EFI_ERROR (Status)) {
    Status = UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_PMIC_REVISION, &Rev);
  }

  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "MAX77759 PMIC at 0x66 does not answer";
    return Status;
  }

  UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_DEVICE_ID, &Info[0]);
  UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_DEVICE_REV, &Info[1]);
  UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_FW_REV, &Info[2]);
  UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_FW_SUB_REV, &Info[3]);
  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "PMIC 0x66: PMIC_ID=0x%02x REVISION=0x%02x (VER %u REV %u) DEVICE_ID=0x%02x DEVICE_REV=0x%02x FW=%u.%u\n",
    Value,
    Rev,
    Rev >> 3,
    Rev & 0x7,
    Info[0],
    Info[1],
    Info[2],
    Info[3]
    ));
  if (Value != PMIC_PMIC_ID_MW) {
    Dev->ProbeError = "PMIC at 0x66 is not a MAX77759 (PMIC_ID != 0x3B)";
    return EFI_UNSUPPORTED;
  }

  //
  // Charger: no ID register; a successful read proves it is there.
  //
  Status = UvbRead8 (Dev, UVB_CHG_ADDR, CHG_INT_OK, &Value);
  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "MAX77759 charger at 0x69 does not answer";
    return Status;
  }

  //
  // Save what ABL left.
  //
  Status = EFI_SUCCESS;
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_TCPC_CTRL, &Dev->Saved.TcpcCtrl);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, &Dev->Saved.RoleCtrl);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_CTRL, &Dev->Saved.PowerCtrl);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_CC_STATUS, &Dev->Saved.CcStatus);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &Dev->Saved.PowerStatus);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_EXTBST_CTRL, &Dev->Saved.ExtBstCtrl);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_USBSW_CTRL, &Dev->Saved.UsbSwCtrl);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_00, &Dev->Saved.ChgCnfg00);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, &Dev->Saved.ChgCnfg06);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_11, &Dev->Saved.ChgCnfg11);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_12, &Dev->Saved.ChgCnfg12);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_18, &Dev->Saved.ChgCnfg18);
  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "could not save the TCPC/charger registers";
    return EFI_DEVICE_ERROR;
  }

  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "saved: TCPC_CTRL=0x%02x ROLE_CTRL=0x%02x POWER_CTRL=0x%02x CC_STATUS=0x%02x POWER_STATUS=0x%02x "
    "EXTBST=0x%02x USBSW=0x%02x | CNFG_00=0x%02x CNFG_06=0x%02x CNFG_11=0x%02x CNFG_12=0x%02x CNFG_18=0x%02x\n",
    Dev->Saved.TcpcCtrl,
    Dev->Saved.RoleCtrl,
    Dev->Saved.PowerCtrl,
    Dev->Saved.CcStatus,
    Dev->Saved.PowerStatus,
    Dev->Saved.ExtBstCtrl,
    Dev->Saved.UsbSwCtrl,
    Dev->Saved.ChgCnfg00,
    Dev->Saved.ChgCnfg06,
    Dev->Saved.ChgCnfg11,
    Dev->Saved.ChgCnfg12,
    Dev->Saved.ChgCnfg18
    ));

  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_CC_CTRL1, &Info[0]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_CC_CTRL2, &Info[1]);
  UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_CC_CTRL3, &Info[2]);
  UvbRead8 (Dev, UVB_PMIC_ADDR, PMIC_INTSRC, &Info[3]);
  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "TCPC VENDOR_CC_CTRL1/2/3=0x%02x/0x%02x/0x%02x PMIC INTSRC=0x%02x\n",
    Info[0],
    Info[1],
    Info[2],
    Info[3]
    ));

  Status = UvbMaxqGpioRead (Dev, &Dev->Saved.MaxqGpio);
  if (EFI_ERROR (Status)) {
    Dev->ProbeError = "MAXQ GPIO control read failed (needed for OTG_BOOST_EN)";
    return Status;
  }

  if ((Dev->Saved.MaxqGpio & MAXQ_GPIO5_DIR_OUT) == 0) {
    //
    // max77759_gpio_set() refuses ("not output") in this case, so the
    // kernel could not turn the boost on either. Do not reconfigure it.
    //
    Dev->ProbeError = "MAX77759 GPIO5 (OTG_BOOST_EN) is configured as input";
    return EFI_UNSUPPORTED;
  }

  if ((Dev->Saved.PowerStatus & TCPC_POWER_STATUS_DBG_ACC_CON) != 0) {
    //
    // Debug accessory (SBU UART cable): do not disturb the CC lines.
    //
    DEBUG ((DEBUG_WARN, UVB_TAG "debug accessory connected at entry; SetVbus(TRUE) will not touch the port\n"));
    Dev->DebugAccessory = TRUE;
  }

  if (((Dev->Saved.MaxqGpio & MAXQ_GPIO5_VAL) != 0) ||
      ((Dev->Saved.ExtBstCtrl & TCPC_VENDOR_EXTBST_EN) != 0))
  {
    DEBUG ((
      DEBUG_WARN,
      UVB_TAG "ABL left the OTG path on (GPIO5=%u EXTBST=0x%02x); it will be forced OFF on restore\n",
      ((Dev->Saved.MaxqGpio & MAXQ_GPIO5_VAL) != 0) ? 1 : 0,
      Dev->Saved.ExtBstCtrl
      ));
  }

  UvbDumpState (Dev, "probe");
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Restore / disable
// ---------------------------------------------------------------------------

/**
  Undo everything recorded in Dev->Changes, in the order of
  gs101_to_standby() for the OTG use case (load switch off, boost off,
  100 ms, charger mode), then the charger input select and the TCPC.
  Power-path controls are always forced OFF (never restored to "on").
**/
STATIC
EFI_STATUS
UvbRestore (
  IN USB_VBUS_DEV  *Dev,
  IN CONST CHAR8   *Why
  )
{
  EFI_STATUS   Status;
  EFI_STATUS   Result;
  UINT8        Value;
  UINTN        Ms;
  BOOLEAN      PowerPath;
  BOOLEAN      Unlocked;
  UVB_CHANGES  None;

  ZeroMem (&None, sizeof (None));
  if (!Dev->VbusOn && (CompareMem (&Dev->Changes, &None, sizeof (None)) == 0)) {
    DEBUG ((DEBUG_INFO, UVB_TAG "restore (%a): nothing changed\n", Why));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_INFO, UVB_TAG "restore (%a)\n", Why));
  Result    = EFI_SUCCESS;
  PowerPath = (BOOLEAN)(Dev->Changes.ExtBst || Dev->Changes.BoostOn);

  //
  // Data switch (enable_data_path_locked(): USBSW_DISCONNECT when the host
  // data role ends). Put back what ABL had.
  //
  if (Dev->Changes.UsbSw) {
    Status = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_USBSW_CTRL, Dev->Saved.UsbSwCtrl, "restore USB data switch");
    Result = EFI_ERROR (Status) ? Status : Result;
    Dev->Changes.UsbSw = FALSE;
  }

  //
  // gs101_ls_mode(0): EXT_BST_EN low -> load switch opens.
  //
  if (Dev->Changes.ExtBst) {
    Status = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_EXTBST_CTRL, 0, "EXT_BST_EN=0, load switch off");
    Result = EFI_ERROR (Status) ? Status : Result;
    if (!EFI_ERROR (Status)) {
      Dev->Changes.ExtBst = FALSE;
    }
  }

  //
  // gs101_ext_mode(EXT_MODE_OFF): bst_on (MAX77759 GPIO5) low.
  //
  if (Dev->Changes.BoostOn) {
    Status = UvbSetBoostEnable (Dev, FALSE);
    Result = EFI_ERROR (Status) ? Status : Result;
    if (!EFI_ERROR (Status)) {
      Dev->Changes.BoostOn = FALSE;
    }
  }

  if (PowerPath) {
    UvbDelayMs (UVB_VBUS_OFF_SETTLE_MS);
  }

  if (Dev->Changes.ExtBst && Dev->Changes.BoostOn) {
    //
    // Neither the load switch nor the boost could be turned off: VBUS may
    // still be driven. Keep CHGIN masked and the charger as configured for
    // OTG rather than letting it see our own 5 V as an input.
    //
    DEBUG ((DEBUG_ERROR, UVB_TAG "could not cut the OTG power path; charger left in OTG configuration\n"));
    return EFI_DEVICE_ERROR;
  }

  //
  // Charger mode back to what ABL left (Linux: MODE_ALL_OFF for STBY).
  //
  if (Dev->Changes.Mode) {
    Status = UvbWrite8 (Dev, UVB_CHG_ADDR, CHG_CNFG_00, Dev->Saved.ChgCnfg00, "restore CHG_CNFG_00");
    Result = EFI_ERROR (Status) ? Status : Result;
    Dev->Changes.Mode = FALSE;
  }

  if (Dev->Changes.Bypass) {
    Status = UvbWrite8 (Dev, UVB_CHG_ADDR, CHG_CNFG_11, Dev->Saved.ChgCnfg11, "restore VBYPSET");
    Result = EFI_ERROR (Status) ? Status : Result;
    Status = UvbUpdate8 (
               Dev,
               UVB_CHG_ADDR,
               CHG_CNFG_18,
               CHG_CNFG_18_OTG_V_PGM,
               Dev->Saved.ChgCnfg18,
               "restore OTG_V_PGM"
               );
    Result = EFI_ERROR (Status) ? Status : Result;
    Dev->Changes.Bypass = FALSE;
  }

  //
  // CHGIN/WCIN input select: CHG_CNFG_12 is protected by CHGPROT
  // (max77759_chgr_insel_write(): unlock, write, re-lock).
  //
  if (Dev->Changes.Insel) {
    Unlocked = FALSE;
    Status   = UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, &Value);
    if (!EFI_ERROR (Status) && ((Value & CHG_CNFG_06_CHGPROT_MASK) != CHG_CNFG_06_CHGPROT_MASK)) {
      Status   = UvbUpdate8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, CHG_CNFG_06_CHGPROT_MASK, CHG_CNFG_06_CHGPROT_MASK, "CHGPROT unlock");
      Unlocked = !EFI_ERROR (Status);
    }

    if (!EFI_ERROR (Status)) {
      Status = UvbUpdate8 (
                 Dev,
                 UVB_CHG_ADDR,
                 CHG_CNFG_12,
                 CHG_CNFG_12_CHGINSEL | CHG_CNFG_12_WCINSEL,
                 Dev->Saved.ChgCnfg12,
                 "restore CHGINSEL/WCINSEL"
                 );
    }

    Result = EFI_ERROR (Status) ? Status : Result;
    if (Unlocked) {
      UvbUpdate8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, CHG_CNFG_06_CHGPROT_MASK, Dev->Saved.ChgCnfg06, "CHGPROT re-lock");
    }

    Dev->Changes.Insel = FALSE;
  }

  //
  // TCPM set_vbus(false, ...) -> shim: DISABLE_SRC_VBUS. Re-arm sinking
  // only if ABL had the TCPC sinking.
  //
  if (Dev->Changes.TcpcSrcCmd) {
    Status = UvbTcpcCommand (Dev, TCPC_CMD_DISABLE_SRC_VBUS, "DISABLE_SRC_VBUS");
    Result = EFI_ERROR (Status) ? Status : Result;
    if ((Dev->Saved.PowerStatus & TCPC_POWER_STATUS_SINKING_VBUS) != 0) {
      UvbTcpcCommand (Dev, TCPC_CMD_SINK_VBUS, "restore SINK_VBUS");
    }

    Dev->Changes.TcpcSrcCmd = FALSE;
  }

  //
  // CC terminations as ABL left them; restart DRP toggling if ABL was
  // toggling.
  //
  if (Dev->Changes.Cc) {
    UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, Dev->Saved.RoleCtrl, "restore ROLE_CTRL");
    UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_TCPC_CTRL, Dev->Saved.TcpcCtrl, "restore TCPC_CTRL");
    UvbUpdate8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_CTRL, 0xFF, Dev->Saved.PowerCtrl, "restore POWER_CTRL");
    if (((Dev->Saved.RoleCtrl & TCPC_ROLE_CTRL_DRP) != 0) &&
        ((Dev->Saved.CcStatus & TCPC_CC_STATUS_TOGGLING) != 0))
    {
      UvbTcpcCommand (Dev, TCPC_CMD_LOOK4CONNECTION, "restart DRP toggling");
    }

    Dev->Changes.Cc = FALSE;
    Dev->Toggling   = FALSE;
  }

  if (Dev->Changes.VbusDetect) {
    UvbTcpcCommand (Dev, TCPC_CMD_DISABLE_VBUS_DETECT, "restore VBUS detection off");
    Dev->Changes.VbusDetect = FALSE;
  }

  if (PowerPath) {
    for (Ms = 0; Ms < UVB_VSAFE0V_WAIT_MS; Ms += 10) {
      if (!EFI_ERROR (UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_EXTENDED_STATUS, &Value)) &&
          ((Value & TCPC_EXTENDED_STATUS_VSAFE0V) != 0))
      {
        break;
      }

      UvbDelayMs (10);
    }

    DEBUG ((DEBUG_INFO, UVB_TAG "VBUS %a vSafe0V after %u ms\n", (Ms < UVB_VSAFE0V_WAIT_MS) ? "reached" : "NOT at", (UINT32)Ms));
  }

  Dev->VbusOn = FALSE;
  UvbDumpState (Dev, "after restore");
  DEBUG ((EFI_ERROR (Result) ? DEBUG_ERROR : DEBUG_INFO, UVB_TAG "restore done: %r\n", Result));
  return Result;
}

// ---------------------------------------------------------------------------
// Enable
// ---------------------------------------------------------------------------

/**
  Log a "not ready" reason at DEBUG_WARN the first time it is seen and at
  DEBUG_VERBOSE when it repeats (the USB host driver retries every second).
**/
STATIC
EFI_STATUS
UvbNotReady (
  IN USB_VBUS_DEV  *Dev,
  IN CONST CHAR8   *Reason
  )
{
  DEBUG ((
    (Reason != Dev->LastNotReady) ? DEBUG_WARN : DEBUG_VERBOSE,
    UVB_TAG "not sourcing VBUS: %a\n",
    Reason
    ));
  Dev->LastNotReady = Reason;
  return EFI_NOT_READY;
}

/**
  Refuse when something else powers VBUS (charger, PC, wireless pad) or the
  charger is in a mode the lynx OTG use case does not start from. Cheap and
  non-blocking (a handful of register reads).
**/
STATIC
EFI_STATUS
UvbCheckNoExternalPower (
  IN USB_VBUS_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  UINT8       PowerStatus;
  UINT8       ExtStatus;
  UINT8       IntOk;
  UINT8       Cnfg00;
  UINT8       Mode;

  Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &PowerStatus);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  if ((PowerStatus & TCPC_POWER_STATUS_DBG_ACC_CON) != 0) {
    Dev->DebugAccessory = TRUE;
    return UvbNotReady (Dev, "debug accessory (UART cable) connected");
  }

  if ((PowerStatus & TCPC_POWER_STATUS_VBUS_DET) == 0) {
    //
    // Without VBUS detection POWER_STATUS.VBUS_PRES is meaningless. The
    // generic TCPCI init issues ENABLE_VBUS_DETECT; do the same.
    //
    Status = UvbTcpcCommand (Dev, TCPC_CMD_ENABLE_VBUS_DETECT, "ENABLE_VBUS_DETECT");
    if (EFI_ERROR (Status)) {
      return EFI_DEVICE_ERROR;
    }

    Dev->Changes.VbusDetect = TRUE;
    UvbDelayMs (10);
    Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &PowerStatus);
    if (EFI_ERROR (Status)) {
      return EFI_DEVICE_ERROR;
    }
  }

  Status  = UvbRead8 (Dev, UVB_CHG_ADDR, CHG_INT_OK, &IntOk);
  Status |= UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_00, &Cnfg00);
  Status |= UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_EXTENDED_STATUS, &ExtStatus);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  if (((PowerStatus & TCPC_POWER_STATUS_VBUS_PRES) != 0) || ((IntOk & CHG_INT_OK_CHGIN_OK) != 0)) {
    DEBUG ((DEBUG_VERBOSE, UVB_TAG "POWER_STATUS=0x%02x CHG_INT_OK=0x%02x\n", PowerStatus, IntOk));
    return UvbNotReady (Dev, "VBUS already present (charger or host attached)");
  }

  if ((IntOk & CHG_INT_OK_WCIN_OK) != 0) {
    //
    // lynx would use GSU_MODE_USB_OTG_WLC_RX (wireless charger CPOUT and
    // extbst-mode handling); not implemented.
    //
    return UvbNotReady (Dev, "wireless charging input active");
  }

  Mode = Cnfg00 & CHG_CNFG_00_MODE_MASK;
  if ((Mode != CHG_MODE_ALL_OFF) && (Mode != CHG_MODE_BUCK_ON) && (Mode != CHG_MODE_CHGR_BUCK_ON)) {
    DEBUG ((DEBUG_VERBOSE, UVB_TAG "CHG_CNFG_00=0x%02x\n", Cnfg00));
    return UvbNotReady (Dev, "charger is in a boost mode set by someone else");
  }

  if ((ExtStatus & TCPC_EXTENDED_STATUS_VSAFE0V) == 0) {
    return UvbNotReady (Dev, "VBUS not at vSafe0V yet");
  }

  return EFI_SUCCESS;
}

/**
  (Re)start DRP toggling the way max77759_start_toggling() does: clear
  AUTO_DISCHARGE and EXTBST, ROLE_CTRL = DRP | Rp default | CC1=CC2=Rp,
  EN_LK4CONN_ALRT, LOOK4CONNECTION. TCPM passes Rp default because the
  lynx source PDO is 5 V / 900 mA.
**/
STATIC
EFI_STATUS
UvbStartToggling (
  IN USB_VBUS_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  UINT8       RoleCtrl;

  Dev->Changes.Cc = TRUE;
  Status          = UvbUpdate8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_CTRL, TCPC_POWER_CTRL_AUTO_DISCHARGE, 0, "AUTO_DISCHARGE off before toggling");
  if (!EFI_ERROR (Status)) {
    Status = UvbUpdate8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_EXTBST_CTRL, 0xFF, 0, "EXTBST off before toggling");
  }

  RoleCtrl = (UINT8)(TCPC_ROLE_CTRL_DRP |
                     (TCPC_ROLE_CTRL_RP_VAL_DEF << TCPC_ROLE_CTRL_RP_VAL_SHIFT) |
                     (TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC2_SHIFT) |
                     (TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC1_SHIFT));
  if (!EFI_ERROR (Status)) {
    Status = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, RoleCtrl, "DRP toggling, Rp default");
  }

  if (!EFI_ERROR (Status)) {
    Status = UvbUpdate8 (Dev, UVB_TCPC_ADDR, TCPC_TCPC_CTRL, TCPC_TCPC_CTRL_EN_LK4CONN_ALRT, TCPC_TCPC_CTRL_EN_LK4CONN_ALRT, "EN_LK4CONN_ALRT");
  }

  if (!EFI_ERROR (Status)) {
    Status = UvbTcpcCommand (Dev, TCPC_CMD_LOOK4CONNECTION, "LOOK4CONNECTION");
  }

  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  Dev->Toggling = TRUE;
  return EFI_SUCCESS;
}

/**
  Look for a sink (Rd) on one CC line. The first call arms DRP toggling and
  polls for up to UVB_CC_ARM_POLL_MS; later calls only read CC_STATUS once,
  so the USB host driver's 1 s retry timer stays cheap. Toggling is left
  running between calls (what Linux does while unattached) and undone by
  SetVbus(FALSE) / ExitBootServices.

  On a sink: TCPM SRC_ATTACH_WAIT (set_cc(Rp default), tCCDebounce), then
  SRC_ATTACHED set_polarity().

  @param[out] OnCc2  TRUE if the sink is on CC2.

  @retval EFI_SUCCESS       Sink attached and debounced, polarity set.
  @retval EFI_NOT_READY     No sink (yet).
  @retval EFI_DEVICE_ERROR  I2C failure.
**/
STATIC
EFI_STATUS
UvbPollSink (
  IN  USB_VBUS_DEV  *Dev,
  OUT BOOLEAN       *OnCc2
  )
{
  EFI_STATUS  Status;
  UINT8       CcStatus;
  UINT8       RoleCtrl;
  UINT8       Cc1;
  UINT8       Cc2;
  UINTN       Ms;
  UINTN       PollMs;

  PollMs = 0;
  if (!Dev->Toggling) {
    DEBUG ((DEBUG_INFO, UVB_TAG "arming DRP toggling to look for a sink\n"));
    Status = UvbStartToggling (Dev);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    PollMs = UVB_CC_ARM_POLL_MS;
  }

  CcStatus = 0;
  for (Ms = 0; ; Ms += 10) {
    Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_CC_STATUS, &CcStatus);
    if (EFI_ERROR (Status)) {
      return EFI_DEVICE_ERROR;
    }

    if (((CcStatus & TCPC_CC_STATUS_TOGGLING) == 0) || (Ms >= PollMs)) {
      break;
    }

    UvbDelayMs (10);
  }

  if ((CcStatus & TCPC_CC_STATUS_TOGGLING) != 0) {
    return UvbNotReady (Dev, "no partner yet (TCPC toggling)");
  }

  Cc1 = TCPC_CC_STATUS_CC1 (CcStatus);
  Cc2 = TCPC_CC_STATUS_CC2 (CcStatus);
  if ((CcStatus & TCPC_CC_STATUS_TERM) != 0) {
    //
    // We ended up presenting Rd: the partner is a source. Leave it alone
    // while it is (or may become) a charger; re-arm only once it is gone.
    //
    if ((Cc1 == 0) && (Cc2 == 0)) {
      Dev->Toggling = FALSE;
      return UvbNotReady (Dev, "source partner detached; re-arming toggling next time");
    }

    return UvbNotReady (Dev, "partner presents Rp (source/charger)");
  }

  if ((Cc1 == TCPC_CC_STATE_SRC_RD) && (Cc2 == TCPC_CC_STATE_SRC_RD)) {
    //
    // Rd/Rd = debug accessory (e.g. the SBU UART cable). Give the CC lines
    // back to their ABL configuration and never touch them again.
    //
    Dev->DebugAccessory = TRUE;
    UvbRestore (Dev, "debug accessory");
    return UvbNotReady (Dev, "Rd on both CC lines (debug accessory)");
  }

  if ((Cc1 != TCPC_CC_STATE_SRC_RD) && (Cc2 != TCPC_CC_STATE_SRC_RD)) {
    //
    // Toggling stopped without a sink (e.g. Ra only): look again next time.
    //
    DEBUG ((DEBUG_VERBOSE, UVB_TAG "CC_STATUS=0x%02x, no Rd; re-arming\n", CcStatus));
    Dev->Toggling = FALSE;
    return UvbNotReady (Dev, "no sink (Rd) on CC");
  }

  *OnCc2 = (BOOLEAN)(Cc2 == TCPC_CC_STATE_SRC_RD);
  DEBUG ((DEBUG_INFO, UVB_TAG "sink (Rd) on CC%u, CC_STATUS=0x%02x\n", *OnCc2 ? 2 : 1, CcStatus));

  //
  // SRC_ATTACH_WAIT: tcpm_set_cc(Rp default) -> ROLE_CTRL Rp on both, no DRP.
  //
  Dev->Toggling = FALSE;
  RoleCtrl      = (UINT8)((TCPC_ROLE_CTRL_RP_VAL_DEF << TCPC_ROLE_CTRL_RP_VAL_SHIFT) |
                          (TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC2_SHIFT) |
                          (TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC1_SHIFT));
  Status = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, RoleCtrl, "Rp default on CC1+CC2");
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  UvbDelayMs (UVB_CC_DEBOUNCE_MS);

  Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_CC_STATUS, &CcStatus);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  if (((CcStatus & TCPC_CC_STATUS_TERM) != 0) ||
      ((*OnCc2 ? TCPC_CC_STATUS_CC2 (CcStatus) : TCPC_CC_STATUS_CC1 (CcStatus)) != TCPC_CC_STATE_SRC_RD))
  {
    DEBUG ((DEBUG_WARN, UVB_TAG "sink went away during debounce (CC_STATUS=0x%02x)\n", CcStatus));
    return UvbNotReady (Dev, "sink went away during debounce");
  }

  //
  // SRC_ATTACHED: set_polarity(): Rp on the attached CC, the other open,
  // TCPC_CTRL.ORIENTATION.
  //
  if (*OnCc2) {
    RoleCtrl = (UINT8)((TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC2_SHIFT) |
                       (TCPC_ROLE_CTRL_CC_OPEN << TCPC_ROLE_CTRL_CC1_SHIFT));
  } else {
    RoleCtrl = (UINT8)((TCPC_ROLE_CTRL_CC_OPEN << TCPC_ROLE_CTRL_CC2_SHIFT) |
                       (TCPC_ROLE_CTRL_CC_RP << TCPC_ROLE_CTRL_CC1_SHIFT));
  }

  Status = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_ROLE_CTRL, RoleCtrl, *OnCc2 ? "polarity CC2" : "polarity CC1");
  if (!EFI_ERROR (Status)) {
    Status = UvbWrite8 (
               Dev,
               UVB_TCPC_ADDR,
               TCPC_TCPC_CTRL,
               *OnCc2 ? TCPC_TCPC_CTRL_ORIENTATION : 0,
               "orientation"
               );
  }

  return EFI_ERROR (Status) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

/**
  The lynx GSU_MODE_USB_OTG sequence (STANDBY -> USB_OTG), after the CC
  attach. See README.md for the exact list.
**/
STATIC
EFI_STATUS
UvbPowerOn (
  IN USB_VBUS_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  UINT8       Value;
  UINT8       PowerStatus;
  BOOLEAN     Unlocked;
  UINTN       Ms;

  //
  // 1. google_tcpci_shim_set_vbus(source=1, sink=0) after
  //    max77759_set_vbus() returned 0: DISABLE_SINK_VBUS, SRC_VBUS_DEFAULT.
  //
  Dev->Changes.TcpcSrcCmd = TRUE;
  Status                  = UvbTcpcCommand (Dev, TCPC_CMD_DISABLE_SINK_VBUS, "DISABLE_SINK_VBUS");
  if (!EFI_ERROR (Status)) {
    Status = UvbTcpcCommand (Dev, TCPC_CMD_SRC_VBUS_DEFAULT, "SRC_VBUS_DEFAULT");
  }

  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // 2. max77759_set_insel() for OTG: "all OTG cases MUST mask CHGIN":
  //    CHGINSEL=0, WCINSEL=1, under CHGPROT unlock.
  //
  Dev->Changes.Insel = TRUE;
  Unlocked           = FALSE;
  Status             = UvbRead8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, &Value);
  if (!EFI_ERROR (Status) && ((Value & CHG_CNFG_06_CHGPROT_MASK) != CHG_CNFG_06_CHGPROT_MASK)) {
    Status   = UvbUpdate8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, CHG_CNFG_06_CHGPROT_MASK, CHG_CNFG_06_CHGPROT_MASK, "CHGPROT unlock");
    Unlocked = !EFI_ERROR (Status);
  }

  if (!EFI_ERROR (Status)) {
    Status = UvbUpdate8 (
               Dev,
               UVB_CHG_ADDR,
               CHG_CNFG_12,
               CHG_CNFG_12_CHGINSEL | CHG_CNFG_12_WCINSEL,
               CHG_CNFG_12_WCINSEL,
               "OTG: mask CHGIN (CHGINSEL=0 WCINSEL=1)"
               );
  }

  if (Unlocked) {
    UvbUpdate8 (Dev, UVB_CHG_ADDR, CHG_CNFG_06, CHG_CNFG_06_CHGPROT_MASK, Dev->Saved.ChgCnfg06, "CHGPROT re-lock");
  }

  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // 3. gs101_otg_bypass_enable(otg_value): CHG_CNFG_11 = VBYPSET (5.0 V
  //    code), CHG_CNFG_18.OTG_V_PGM = 1.
  //
  Dev->Changes.Bypass = TRUE;
  Status              = UvbWrite8 (Dev, UVB_CHG_ADDR, CHG_CNFG_11, CHG_CNFG_11_OTG_VBYP_5000MV, "VBYPSET 5000 mV");
  if (!EFI_ERROR (Status)) {
    Status = UvbUpdate8 (Dev, UVB_CHG_ADDR, CHG_CNFG_18, CHG_CNFG_18_OTG_V_PGM, CHG_CNFG_18_OTG_V_PGM, "OTG_V_PGM=1");
  }

  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // 4. gs101_ext_mode(EXT_MODE_OTG_5_0V): bst_on = MAX77759 GPIO5 high
  //    (lynx has no bst_sel), then 5 ms.
  //
  Dev->Changes.BoostOn = TRUE;
  Status               = UvbSetBoostEnable (Dev, TRUE);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  UvbDelayMs (UVB_BST_TO_LSW_MS);

  //
  // 5. gs101_ls_mode(1): ext_bst_en_gpio_set(1) -> VENDOR_EXTBST_CTRL =
  //    EXT_BST_EN. The kernel toggles the input OVP (MAX77759 GPIO6) if VBUS
  //    is not at vSafe0V here; we refuse instead.
  //
  Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_EXTENDED_STATUS, &Value);
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  if ((Value & TCPC_EXTENDED_STATUS_VSAFE0V) == 0) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "VBUS left vSafe0V before the load switch was closed (EXTENDED_STATUS=0x%02x)\n", Value));
    return EFI_DEVICE_ERROR;
  }

  Dev->Changes.ExtBst = TRUE;
  Status              = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_EXTBST_CTRL, TCPC_VENDOR_EXTBST_EN, "EXT_BST_EN=1, load switch on");
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // 6. "time for VBUS to be on" (30 ms).
  //
  UvbDelayMs (UVB_VBUS_RAMP_MS);

  //
  // 7. max77759_mode_callback(): final CHG_CNFG_00 write. For lynx USB_OTG
  //    (ext boost) MODE = ALL_OFF and CP_EN = 0 (dc_on = 0); other bits kept.
  //
  Dev->Changes.Mode = TRUE;
  Status            = UvbUpdate8 (
                        Dev,
                        UVB_CHG_ADDR,
                        CHG_CNFG_00,
                        CHG_CNFG_00_MODE_MASK | CHG_CNFG_00_CP_EN,
                        CHG_MODE_ALL_OFF,
                        "OTG (ext boost): charger MODE=0 CP_EN=0"
                        );
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // 8. Check that VBUS is really there.
  //
  PowerStatus = 0;
  for (Ms = 0; Ms <= UVB_VBUS_PRESENT_TIMEOUT_MS; Ms += 10) {
    Status = UvbRead8 (Dev, UVB_TCPC_ADDR, TCPC_POWER_STATUS, &PowerStatus);
    if (!EFI_ERROR (Status) && ((PowerStatus & TCPC_POWER_STATUS_VBUS_PRES) != 0)) {
      break;
    }

    UvbDelayMs (10);
  }

  DEBUG ((
    DEBUG_INFO,
    UVB_TAG "POWER_STATUS=0x%02x (VBUS_PRES=%u SOURCING=%u SRC_HV=%u) VBUS~%u mV\n",
    PowerStatus,
    ((PowerStatus & TCPC_POWER_STATUS_VBUS_PRES) != 0) ? 1 : 0,
    ((PowerStatus & TCPC_POWER_STATUS_SOURCING_VBUS) != 0) ? 1 : 0,
    ((PowerStatus & TCPC_POWER_STATUS_SRC_HI_VOLT) != 0) ? 1 : 0,
    UvbVbusMilliVolts (Dev)
    ));

  if ((PowerStatus & TCPC_POWER_STATUS_VBUS_PRES) == 0) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "VBUS did not come up within %u ms\n", UVB_VBUS_RAMP_MS + UVB_VBUS_PRESENT_TIMEOUT_MS));
    return EFI_DEVICE_ERROR;
  }

  //
  // 9. Data path for the host role (enable_data_path_locked():
  //    VENDOR_USBSW_CTRL = USBSW_CONNECT).
  //
  Dev->Changes.UsbSw = TRUE;
  Status             = UvbWrite8 (Dev, UVB_TCPC_ADDR, TCPC_VENDOR_USBSW_CTRL, TCPC_VENDOR_USBSW_CONNECT, "USB D+/D- switch connect");
  if (EFI_ERROR (Status)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UvbEnable (
  IN USB_VBUS_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  BOOLEAN     OnCc2;

  if (Dev->DebugAccessory) {
    return UvbNotReady (Dev, "debug accessory seen earlier; CC lines left alone");
  }

  Status = UvbCheckNoExternalPower (Dev);
  if (!EFI_ERROR (Status)) {
    Status = UvbPollSink (Dev, &OnCc2);
  }

  if (!EFI_ERROR (Status)) {
    //
    // A source could have been plugged in during the debounce.
    //
    Status = UvbCheckNoExternalPower (Dev);
    if (Status == EFI_NOT_READY) {
      //
      // Undo the source terminations so the TCPC can attach as a sink.
      //
      UvbRestore (Dev, "source appeared");
    }
  }

  if (Status == EFI_NOT_READY) {
    //
    // Nothing on the power path was touched. CC toggling (if armed) stays
    // armed for the next call; SetVbus(FALSE)/ExitBootServices undo it.
    //
    return EFI_NOT_READY;
  }

  if (!EFI_ERROR (Status)) {
    UvbDumpState (Dev, "before power on");
    Status = UvbPowerOn (Dev);
  }

  if (EFI_ERROR (Status)) {
    UvbRestore (Dev, "enable failed");
    return EFI_DEVICE_ERROR;
  }

  Dev->VbusOn       = TRUE;
  Dev->LastNotReady = NULL;
  UvbDumpState (Dev, "VBUS on");
  DEBUG ((DEBUG_INFO, UVB_TAG "VBUS is ON (sink on CC%u)\n", OnCc2 ? 2 : 1));
  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
UvbSetVbus (
  IN TENSOR_G2_USB_VBUS_PROTOCOL  *This,
  IN BOOLEAN                      Enable
  )
{
  USB_VBUS_DEV  *Dev;
  EFI_STATUS    Status;
  EFI_TPL       OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = USB_VBUS_DEV_FROM_PROTOCOL (This);
  DEBUG ((DEBUG_VERBOSE, UVB_TAG "SetVbus(%a)\n", Enable ? "TRUE" : "FALSE"));

  if (!Dev->ProbeOk) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "SetVbus: unavailable: %a\n", Dev->ProbeError));
    return Enable ? EFI_DEVICE_ERROR : EFI_SUCCESS;
  }

  //
  // Serialise against timer callbacks of the consumer; the sequences use
  // busy-wait delays only, so TPL_NOTIFY is fine.
  //
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);

  if (Enable) {
    Status = Dev->VbusOn ? EFI_SUCCESS : UvbEnable (Dev);
  } else {
    Status = UvbRestore (Dev, "SetVbus(FALSE)");
    if (EFI_ERROR (Status)) {
      Status = EFI_DEVICE_ERROR;
    }
  }

  gBS->RestoreTPL (OldTpl);
  DEBUG ((
    (Status == EFI_NOT_READY) ? DEBUG_VERBOSE : DEBUG_INFO,
    UVB_TAG "SetVbus(%a): %r\n",
    Enable ? "TRUE" : "FALSE",
    Status
    ));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UvbGetVbus (
  IN  TENSOR_G2_USB_VBUS_PROTOCOL  *This,
  OUT BOOLEAN                      *Enabled
  )
{
  USB_VBUS_DEV  *Dev;

  if ((This == NULL) || (Enabled == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Dev      = USB_VBUS_DEV_FROM_PROTOCOL (This);
  *Enabled = Dev->VbusOn;
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
UvbExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  USB_VBUS_DEV  *Dev;
  UVB_CHANGES   None;

  Dev = (USB_VBUS_DEV *)Context;
  Dev->InExitBootServices = TRUE;
  if (!Dev->ProbeOk) {
    return;
  }

  ZeroMem (&None, sizeof (None));
  if (Dev->VbusOn || (CompareMem (&Dev->Changes, &None, sizeof (None)) != 0)) {
    UvbRestore (Dev, "ExitBootServices");
  } else {
    DEBUG ((DEBUG_INFO, UVB_TAG "ExitBootServices: nothing to restore\n"));
  }
}

EFI_STATUS
EFIAPI
UsbVbusDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS    Status;
  USB_VBUS_DEV  *Dev;

  Dev = AllocateZeroPool (sizeof (*Dev));
  if (Dev == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Dev->Signature     = USB_VBUS_DEV_SIGNATURE;
  Dev->Vbus.Revision = TENSOR_G2_USB_VBUS_PROTOCOL_REVISION;
  Dev->Vbus.SetVbus  = UvbSetVbus;
  Dev->Vbus.GetVbus  = UvbGetVbus;

  Status = UvbProbe (Dev);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      UVB_TAG "probe failed (%r): %a. The protocol is installed but SetVbus(TRUE) will return EFI_DEVICE_ERROR.\n",
      Status,
      (Dev->ProbeError != NULL) ? Dev->ProbeError : "?"
      ));
    Dev->ProbeOk = FALSE;
    if (Dev->ProbeError == NULL) {
      Dev->ProbeError = "probe failed";
    }
  } else {
    Dev->ProbeOk = TRUE;
    DEBUG ((DEBUG_INFO, UVB_TAG "MAX77759 TCPC/PMIC/charger found on hsi2c_13\n"));
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  UvbExitBootServices,
                  Dev,
                  &gEfiEventExitBootServicesGuid,
                  &Dev->ExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "cannot create the ExitBootServices event: %r\n", Status));
    FreePool (Dev);
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Dev->Handle,
                  &gTensorG2UsbVbusProtocolGuid,
                  &Dev->Vbus,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, UVB_TAG "cannot install the protocol: %r\n", Status));
    gBS->CloseEvent (Dev->ExitBootServicesEvent);
    FreePool (Dev);
    return Status;
  }

  return EFI_SUCCESS;
}
