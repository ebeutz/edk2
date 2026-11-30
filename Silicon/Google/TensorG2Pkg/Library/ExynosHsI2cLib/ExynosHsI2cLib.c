/** @file
  Polling I2C master for the Samsung/Exynos HSI2C controller (Google Tensor
  G2 / gs201, USI v2), using the controller's "auto" mode: the controller
  generates START, address, data, (repeated) START and STOP by itself; the
  CPU only feeds/drains the FIFOs and watches INT_STATUS.

  Register behaviour follows the Pixel 7a kernel driver i2c-exynos5.c and
  mainline Linux (GPL, used as a reference only); the code is original.
  Not yet run on hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/ExynosHsI2cLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#include "ExynosHsI2cRegs.h"

#define HSI2C_DEFAULT_TIMEOUT_US  100000   // Linux: 100 ms minimum per message
#define HSI2C_POLL_STEP_US        1
#define HSI2C_IDLE_TIMEOUT_US     1000
#define HSI2C_READ_DONE_GRACE_US  1000
#define HSI2C_RECOVERY_PULSES     100      // what Linux recover_gpio_pins() does
#define HSI2C_RECOVERY_HALF_US    5

/**
  Compute fast-mode timing from the IPCLK rate, using the same formulas as
  the Linux driver's fast-speed path (thermometer-coded tSCL_H/tSTART_HD).
**/
STATIC
VOID
HsI2cComputeFsTiming (
  IN OUT EXYNOS_HSI2C_BUS  *Bus
  )
{
  UINT32  SrcMhz;
  UINT32  Div;
  UINT32  SclH;
  UINT32  StartHd;

  Div = Bus->SourceClockHz / (Bus->BusClockHz * 16);
  if (Div > 0xFF) {
    Div = 0xFF;
  }

  SrcMhz = Bus->SourceClockHz / 1000000;
  SclH   = (9 * SrcMhz) / ((Div + 1) * 10);
  StartHd = (SclH > 0) ? SclH - 1 : 0;
  if (SclH > 8) {
    SclH = 8;
  }

  if (StartHd > 8) {
    StartHd = 8;
  }

  Bus->TimingFs3 = (Bus->TimingFs3 & ~HSI2C_FS3_CLK_DIV_MASK) |
                   (Div << HSI2C_FS3_CLK_DIV_SHIFT);
  Bus->TimingFs2 = (Bus->TimingFs2 & ~HSI2C_FS2_SCL_H_MASK) |
                   ((0xFFu << SclH) & 0xFFu);
  Bus->TimingFs1 = (Bus->TimingFs1 & ~HSI2C_FS1_START_HD_MASK) |
                   (((0xFFu << StartHd) & 0xFFu) << HSI2C_FS1_START_HD_SHIFT);
}

/**
  Software-reset the controller and re-apply timing + master/auto mode.
**/
STATIC
VOID
HsI2cResetController (
  IN EXYNOS_HSI2C_BUS  *Bus
  )
{
  UINTN   Base;
  UINT32  Ctl;

  Base = Bus->Base;

  Ctl = MmioRead32 (Base + HSI2C_CTL);
  MmioWrite32 (Base + HSI2C_CTL, Ctl | HSI2C_CTL_SW_RST);
  MmioWrite32 (Base + HSI2C_CTL, Ctl & ~HSI2C_CTL_SW_RST);

  MmioWrite32 (Base + HSI2C_TIMING_FS1, Bus->TimingFs1);
  MmioWrite32 (Base + HSI2C_TIMING_FS2, Bus->TimingFs2);
  MmioWrite32 (Base + HSI2C_TIMING_FS3, Bus->TimingFs3);

  MmioWrite32 (Base + HSI2C_CTL, HSI2C_CTL_MASTER);
  MmioWrite32 (
    Base + HSI2C_CONF,
    (MmioRead32 (Base + HSI2C_CONF) & ~HSI2C_CONF_HS_MODE) | HSI2C_CONF_AUTO_MODE
    );
  MmioWrite32 (Base + HSI2C_INT_ENABLE, 0);
  MmioWrite32 (Base + HSI2C_INT_STATUS, MmioRead32 (Base + HSI2C_INT_STATUS));
}

/**
  Check (and optionally fix) the SCL/SDA pin mux.
**/
STATIC
EFI_STATUS
HsI2cCheckPinMux (
  IN EXYNOS_HSI2C_BUS  *Bus
  )
{
  UINT32  Con;
  UINT32  Want;
  UINT32  Mask;

  if (Bus->GpioBankBase == 0) {
    return EFI_SUCCESS;
  }

  Con  = MmioRead32 (Bus->GpioBankBase + GPIO_CON);
  Mask = GPIO_CON_MASK (Bus->SclPin) | GPIO_CON_MASK (Bus->SdaPin);
  Want = ((UINT32)Bus->PinFunction << GPIO_CON_SHIFT (Bus->SclPin)) |
         ((UINT32)Bus->PinFunction << GPIO_CON_SHIFT (Bus->SdaPin));

  DEBUG ((
    DEBUG_INFO,
    "HsI2c@0x%lx: GPIO CON@0x%lx=0x%08x DAT=0x%x (want func %u on pins %u/%u)\n",
    (UINT64)Bus->Base,
    (UINT64)Bus->GpioBankBase,
    Con,
    MmioRead32 (Bus->GpioBankBase + GPIO_DAT),
    Bus->PinFunction,
    Bus->SclPin,
    Bus->SdaPin
    ));

  if ((Con & Mask) == Want) {
    return EFI_SUCCESS;
  }

  if (!Bus->FixPinMux) {
    DEBUG ((DEBUG_ERROR, "HsI2c@0x%lx: SCL/SDA not muxed to HSI2C\n", (UINT64)Bus->Base));
    return EFI_UNSUPPORTED;
  }

  DEBUG ((
    DEBUG_INFO,
    "HsI2c@0x%lx: W GPIO CON@0x%lx 0x%08x -> 0x%08x\n",
    (UINT64)Bus->Base,
    (UINT64)Bus->GpioBankBase,
    Con,
    (Con & ~Mask) | Want
    ));
  MmioWrite32 (Bus->GpioBankBase + GPIO_CON, (Con & ~Mask) | Want);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
ExynosHsI2cInit (
  IN OUT EXYNOS_HSI2C_BUS  *Bus
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINT32      Value;
  UINT32      Div;

  if ((Bus == NULL) || (Bus->Base == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Base             = Bus->Base;
  Bus->Initialized = FALSE;

  //
  // 1. USI protocol select (Linux: regmap_update_bits(usi_reg, usi_offset,
  //    USI_SW_CONF_MASK, USI_I2C_SW_CONF)).
  //
  if (Bus->UsiSwConfAddr != 0) {
    Value = MmioRead32 (Bus->UsiSwConfAddr);
    DEBUG ((DEBUG_INFO, "HsI2c@0x%lx: USI SW_CONF@0x%lx=0x%x\n", (UINT64)Base, (UINT64)Bus->UsiSwConfAddr, Value));
    if ((Value & USI_SW_CONF_MASK) != USI_SW_CONF_I2C) {
      DEBUG ((
        DEBUG_INFO,
        "HsI2c@0x%lx: W USI SW_CONF 0x%x -> 0x%x\n",
        (UINT64)Base,
        Value,
        (Value & ~USI_SW_CONF_MASK) | USI_SW_CONF_I2C
        ));
      MmioWrite32 (Bus->UsiSwConfAddr, (Value & ~USI_SW_CONF_MASK) | USI_SW_CONF_I2C);
    }
  }

  //
  // 2. Pins.
  //
  Status = HsI2cCheckPinMux (Bus);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // 3. USI_CON.RESET is active high and 1 out of reset; it must be 0 before
  //    any transfer.
  //
  Value = MmioRead32 (Base + HSI2C_USI_CON);
  DEBUG ((
    DEBUG_INFO,
    "HsI2c@0x%lx: USI_CON=0x%x USI_OPTION=0x%x\n",
    (UINT64)Base,
    Value,
    MmioRead32 (Base + HSI2C_USI_OPTION)
    ));
  if ((Value & HSI2C_USI_CON_RESET) != 0) {
    DEBUG ((DEBUG_INFO, "HsI2c@0x%lx: W USI_CON 0x%x -> 0x%x\n", (UINT64)Base, Value, Value & ~HSI2C_USI_CON_RESET));
    MmioWrite32 (Base + HSI2C_USI_CON, Value & ~HSI2C_USI_CON_RESET);
  }

  //
  // 4. Capture what the previous stage left.
  //
  Bus->TimingFs1 = MmioRead32 (Base + HSI2C_TIMING_FS1);
  Bus->TimingFs2 = MmioRead32 (Base + HSI2C_TIMING_FS2);
  Bus->TimingFs3 = MmioRead32 (Base + HSI2C_TIMING_FS3);
  Bus->Conf      = MmioRead32 (Base + HSI2C_CONF);
  DEBUG ((
    DEBUG_INFO,
    "HsI2c@0x%lx: found CTL=0x%08x CONF=0x%08x TRANS_STATUS=0x%08x FS1=0x%08x FS2=0x%08x FS3=0x%08x\n",
    (UINT64)Base,
    MmioRead32 (Base + HSI2C_CTL),
    Bus->Conf,
    MmioRead32 (Base + HSI2C_TRANS_STATUS),
    Bus->TimingFs1,
    Bus->TimingFs2,
    Bus->TimingFs3
    ));

  if ((Bus->TimingFs1 | Bus->TimingFs2 | Bus->TimingFs3) == 0) {
    if ((Bus->SourceClockHz == 0) || (Bus->BusClockHz == 0)) {
      DEBUG ((DEBUG_ERROR, "HsI2c@0x%lx: no timing left by ABL and no source clock given\n", (UINT64)Base));
      return EFI_UNSUPPORTED;
    }

    HsI2cComputeFsTiming (Bus);
    DEBUG ((
      DEBUG_INFO,
      "HsI2c@0x%lx: computed timing for %u Hz from %u Hz: FS1=0x%08x FS2=0x%08x FS3=0x%08x\n",
      (UINT64)Base,
      Bus->BusClockHz,
      Bus->SourceClockHz,
      Bus->TimingFs1,
      Bus->TimingFs2,
      Bus->TimingFs3
      ));
  } else {
    Div = (Bus->TimingFs3 & HSI2C_FS3_CLK_DIV_MASK) >> HSI2C_FS3_CLK_DIV_SHIFT;
    DEBUG ((
      DEBUG_INFO,
      "HsI2c@0x%lx: keeping ABL timing, FS div=%u => SCL ~%u Hz if IPCLK=%u Hz\n",
      (UINT64)Base,
      Div,
      (Bus->SourceClockHz != 0) ? Bus->SourceClockHz / ((Div + 1) * 16) : 0,
      Bus->SourceClockHz
      ));
  }

  //
  // 5. Reset and configure (Linux: exynos5_i2c_reset() + exynos5_i2c_init()).
  //
  DEBUG ((DEBUG_INFO, "HsI2c@0x%lx: W CTL SW_RST, timing, CTL=MASTER, CONF|=AUTO_MODE\n", (UINT64)Base));
  HsI2cResetController (Bus);

  Bus->Initialized = TRUE;
  return EFI_SUCCESS;
}

/**
  Run one auto-mode message.

  @param[in] Stop  TRUE: STOP after this message. FALSE: the next message
                   starts with a repeated START.
**/
STATIC
EFI_STATUS
HsI2cXferMsg (
  IN     EXYNOS_HSI2C_BUS  *Bus,
  IN     UINT8             SlaveAddress,
  IN     BOOLEAN           IsRead,
  IN OUT UINT8             *Buffer,
  IN     UINTN             Length,
  IN     BOOLEAN           Stop
  )
{
  UINTN       Base;
  UINT32      Ctl;
  UINT32      AutoConf;
  UINT32      Addr;
  UINT32      Trig;
  UINT32      IntStatus;
  UINT32      FifoStatus;
  UINTN       Index;
  UINT64      Waited;
  UINT64      TimeoutUs;
  UINT64      ReadDoneAt;
  BOOLEAN     Done;
  EFI_STATUS  Status;

  Base = Bus->Base;

  //
  // Linux: (len * 9 bits * 1000 / f_scl) * 3 ms, at least 100 ms.
  //
  TimeoutUs = (Bus->TimeoutUs != 0) ? Bus->TimeoutUs : HSI2C_DEFAULT_TIMEOUT_US;
  if (Bus->BusClockHz != 0) {
    TimeoutUs = MAX (TimeoutUs, (UINT64)Length * 9 * 3000000 / Bus->BusClockHz);
  }

  Ctl      = MmioRead32 (Base + HSI2C_CTL);
  AutoConf = MmioRead32 (Base + HSI2C_AUTO_CONF);

  MmioWrite32 (Base + HSI2C_TIMEOUT, MmioRead32 (Base + HSI2C_TIMEOUT) & ~HSI2C_TIMEOUT_EN);
  MmioWrite32 (Base + HSI2C_TRAILING_CTL, HSI2C_TRAILING_COUNT_MAX);

  Trig = (UINT32)MIN (Length, (UINTN)HSI2C_FIFO_TRIG_MAX);
  if (Trig == 0) {
    Trig = 1;
  }

  MmioWrite32 (
    Base + HSI2C_FIFO_CTL,
    HSI2C_FIFO_CTL_RXFIFO_EN | HSI2C_FIFO_CTL_TXFIFO_EN |
    HSI2C_FIFO_CTL_RXTRIG (Trig) | HSI2C_FIFO_CTL_TXTRIG (Trig)
    );

  if (IsRead) {
    Ctl       = (Ctl & ~HSI2C_CTL_TXCHON) | HSI2C_CTL_RXCHON;
    AutoConf |= HSI2C_AUTO_CONF_READ_WRITE;
  } else {
    Ctl       = (Ctl & ~HSI2C_CTL_RXCHON) | HSI2C_CTL_TXCHON;
    AutoConf &= ~HSI2C_AUTO_CONF_READ_WRITE;
  }

  if (Stop) {
    AutoConf |= HSI2C_AUTO_CONF_STOP_AFTER_TRANS;
  } else {
    AutoConf &= ~HSI2C_AUTO_CONF_STOP_AFTER_TRANS;
  }

  //
  // Clear stale status (write-1-to-clear).
  //
  MmioWrite32 (Base + HSI2C_INT_STATUS, MmioRead32 (Base + HSI2C_INT_STATUS));

  Addr  = MmioRead32 (Base + HSI2C_ADDR);
  Addr &= ~(HSI2C_ADDR_SLV_MASK | HSI2C_ADDR_MAS_MASK | HSI2C_ADDR_MASTER_ID_MASK);
  Addr |= (HSI2C_ADDR_MASTER_ID_FS << HSI2C_ADDR_MASTER_ID_SHIFT) |
          (((UINT32)SlaveAddress & 0x7F) << HSI2C_ADDR_MAS_SHIFT);
  MmioWrite32 (Base + HSI2C_ADDR, Addr);

  MmioWrite32 (Base + HSI2C_CTL, Ctl);

  //
  // The interrupt line is never enabled at the GIC; INT_ENABLE only makes the
  // status bits latch.
  //
  MmioWrite32 (Base + HSI2C_INT_ENABLE, HSI2C_INT_TRANS_DONE | HSI2C_INT_ERRORS);

  AutoConf = (AutoConf & ~HSI2C_AUTO_CONF_LEN_MASK) | ((UINT32)Length & HSI2C_AUTO_CONF_LEN_MASK);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, AutoConf);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, MmioRead32 (Base + HSI2C_AUTO_CONF) | HSI2C_AUTO_CONF_MASTER_RUN);

  Index      = 0;
  Waited     = 0;
  ReadDoneAt = MAX_UINT64;
  Done       = FALSE;
  IntStatus  = 0;
  Status     = EFI_TIMEOUT;

  while (Waited < TimeoutUs) {
    FifoStatus = MmioRead32 (Base + HSI2C_FIFO_STATUS);
    if (IsRead) {
      while ((Index < Length) && ((FifoStatus & HSI2C_FIFO_RX_EMPTY) == 0)) {
        Buffer[Index++] = (UINT8)MmioRead32 (Base + HSI2C_RX_DATA);
        FifoStatus      = MmioRead32 (Base + HSI2C_FIFO_STATUS);
      }
    } else {
      while ((Index < Length) && (HSI2C_FIFO_TX_LEVEL (FifoStatus) < HSI2C_TX_FIFO_DEPTH)) {
        MmioWrite32 (Base + HSI2C_TX_DATA, Buffer[Index++]);
        FifoStatus = MmioRead32 (Base + HSI2C_FIFO_STATUS);
      }
    }

    IntStatus = MmioRead32 (Base + HSI2C_INT_STATUS);
    if ((IntStatus & HSI2C_INT_ERRORS) != 0) {
      if ((IntStatus & HSI2C_INT_NO_DEV) != 0) {
        Status = EFI_NO_RESPONSE;
      } else if ((IntStatus & HSI2C_INT_TIMEOUT) != 0) {
        Status = EFI_TIMEOUT;
      } else {
        Status = EFI_DEVICE_ERROR;
      }

      break;
    }

    if (Index == Length) {
      if (IsRead) {
        //
        // All bytes are in. TRANS_DONE normally follows immediately; do not
        // fail if it does not (Linux does not wait for it on reads either).
        //
        if (ReadDoneAt == MAX_UINT64) {
          ReadDoneAt = Waited;
        }

        if (((IntStatus & HSI2C_INT_TRANS_DONE) != 0) ||
            (Waited - ReadDoneAt >= HSI2C_READ_DONE_GRACE_US))
        {
          Done = TRUE;
        }
      } else if (((IntStatus & HSI2C_INT_TRANS_DONE) != 0) &&
                 ((FifoStatus & HSI2C_FIFO_TX_EMPTY) != 0))
      {
        Done = TRUE;
      }
    }

    if (Done) {
      Status = EFI_SUCCESS;
      break;
    }

    MicroSecondDelay (HSI2C_POLL_STEP_US);
    Waited += HSI2C_POLL_STEP_US;
  }

  MmioWrite32 (Base + HSI2C_INT_ENABLE, 0);
  MmioWrite32 (Base + HSI2C_INT_STATUS, MmioRead32 (Base + HSI2C_INT_STATUS));

  if (!EFI_ERROR (Status) && Stop) {
    //
    // Let the STOP condition finish before the next transaction (Linux
    // waits for the master state machine when scl-clk-stretching is set).
    //
    Waited = 0;
    while (((MmioRead32 (Base + HSI2C_TRANS_STATUS) & HSI2C_TRANS_MASTER_BUSY) != 0) &&
           (Waited < HSI2C_IDLE_TIMEOUT_US))
    {
      MicroSecondDelay (10);
      Waited += 10;
    }
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((
      (Status == EFI_NO_RESPONSE) ? DEBUG_VERBOSE : DEBUG_WARN,
      "HsI2c@0x%lx: %a 0x%02x len %u failed (%r) at byte %u: INT_STATUS=0x%08x TRANS_STATUS=0x%08x FIFO_STATUS=0x%08x\n",
      (UINT64)Base,
      IsRead ? "read" : "write",
      SlaveAddress,
      (UINT32)Length,
      Status,
      (UINT32)Index,
      IntStatus,
      MmioRead32 (Base + HSI2C_TRANS_STATUS),
      MmioRead32 (Base + HSI2C_FIFO_STATUS)
      ));
    //
    // Linux resets the controller after every failed message.
    //
    HsI2cResetController (Bus);
  }

  return Status;
}

/**
  Run up to two messages, retrying once after a timeout (Linux adapter
  retries = 2 for -EAGAIN). A NACK is not retried.
**/
STATIC
EFI_STATUS
HsI2cXfer (
  IN     EXYNOS_HSI2C_BUS  *Bus,
  IN     UINT8             SlaveAddress,
  IN     CONST UINT8       *WriteBuffer,
  IN     UINTN             WriteLength,
  OUT    UINT8             *ReadBuffer,
  IN     UINTN             ReadLength
  )
{
  EFI_STATUS  Status;
  UINTN       Attempt;

  if ((Bus == NULL) || !Bus->Initialized || (SlaveAddress > 0x7F)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((WriteLength > HSI2C_AUTO_CONF_LEN_MASK) || (ReadLength > HSI2C_AUTO_CONF_LEN_MASK) ||
      ((WriteLength == 0) && (ReadLength == 0)) ||
      ((WriteLength != 0) && (WriteBuffer == NULL)) ||
      ((ReadLength != 0) && (ReadBuffer == NULL)))
  {
    return EFI_INVALID_PARAMETER;
  }

  Status = EFI_DEVICE_ERROR;
  for (Attempt = 0; Attempt < 2; Attempt++) {
    Status = EFI_SUCCESS;
    if (WriteLength != 0) {
      Status = HsI2cXferMsg (
                 Bus,
                 SlaveAddress,
                 FALSE,
                 (UINT8 *)WriteBuffer,
                 WriteLength,
                 (BOOLEAN)(ReadLength == 0)
                 );
    }

    if (!EFI_ERROR (Status) && (ReadLength != 0)) {
      Status = HsI2cXferMsg (Bus, SlaveAddress, TRUE, ReadBuffer, ReadLength, TRUE);
    }

    if (Status != EFI_TIMEOUT) {
      break;
    }

    //
    // A timeout may mean a slave holds SDA low; try to free the bus once.
    //
    if (Bus->GpioBankBase != 0) {
      ExynosHsI2cRecoverBus (Bus);
    }

    MicroSecondDelay (200);
  }

  return Status;
}

EFI_STATUS
EFIAPI
ExynosHsI2cWrite (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             SlaveAddress,
  IN CONST UINT8       *Buffer,
  IN UINTN             Length
  )
{
  if (Length == 0) {
    return EFI_INVALID_PARAMETER;
  }

  return HsI2cXfer (Bus, SlaveAddress, Buffer, Length, NULL, 0);
}

EFI_STATUS
EFIAPI
ExynosHsI2cRead (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  OUT UINT8             *Buffer,
  IN  UINTN             Length
  )
{
  if (Length == 0) {
    return EFI_INVALID_PARAMETER;
  }

  return HsI2cXfer (Bus, SlaveAddress, NULL, 0, Buffer, Length);
}

EFI_STATUS
EFIAPI
ExynosHsI2cWriteRead (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  IN  CONST UINT8       *WriteBuffer,
  IN  UINTN             WriteLength,
  OUT UINT8             *ReadBuffer,
  IN  UINTN             ReadLength
  )
{
  if ((WriteLength == 0) || (ReadLength == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  return HsI2cXfer (Bus, SlaveAddress, WriteBuffer, WriteLength, ReadBuffer, ReadLength);
}

EFI_STATUS
EFIAPI
ExynosHsI2cReadReg8 (
  IN  EXYNOS_HSI2C_BUS  *Bus,
  IN  UINT8             SlaveAddress,
  IN  UINT8             Register,
  OUT UINT8             *Value
  )
{
  return ExynosHsI2cWriteRead (Bus, SlaveAddress, &Register, 1, Value, 1);
}

EFI_STATUS
EFIAPI
ExynosHsI2cWriteReg8 (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             SlaveAddress,
  IN UINT8             Register,
  IN UINT8             Value
  )
{
  UINT8  Buffer[2];

  Buffer[0] = Register;
  Buffer[1] = Value;
  return ExynosHsI2cWrite (Bus, SlaveAddress, Buffer, sizeof (Buffer));
}

/**
  Set the CON nibble of one pin.
**/
STATIC
VOID
HsI2cSetPinCon (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             Pin,
  IN UINT32            Function
  )
{
  UINT32  Con;

  Con = MmioRead32 (Bus->GpioBankBase + GPIO_CON);
  Con = (Con & ~GPIO_CON_MASK (Pin)) | (Function << GPIO_CON_SHIFT (Pin));
  MmioWrite32 (Bus->GpioBankBase + GPIO_CON, Con);
}

STATIC
BOOLEAN
HsI2cPinHigh (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             Pin
  )
{
  return (BOOLEAN)((MmioRead32 (Bus->GpioBankBase + GPIO_DAT) & (1u << Pin)) != 0);
}

STATIC
VOID
HsI2cSetPinLevel (
  IN EXYNOS_HSI2C_BUS  *Bus,
  IN UINT8             Pin,
  IN BOOLEAN           High
  )
{
  UINT32  Dat;

  Dat = MmioRead32 (Bus->GpioBankBase + GPIO_DAT);
  if (High) {
    Dat |= (1u << Pin);
  } else {
    Dat &= ~(1u << Pin);
  }

  MmioWrite32 (Bus->GpioBankBase + GPIO_DAT, Dat);
}

EFI_STATUS
EFIAPI
ExynosHsI2cRecoverBus (
  IN EXYNOS_HSI2C_BUS  *Bus
  )
{
  UINT32      OrigCon;
  UINTN       Pulse;
  UINTN       Waited;
  EFI_STATUS  Status;

  if ((Bus == NULL) || (Bus->GpioBankBase == 0)) {
    return EFI_UNSUPPORTED;
  }

  OrigCon = MmioRead32 (Bus->GpioBankBase + GPIO_CON);

  //
  // Sample the lines as inputs.
  //
  HsI2cSetPinCon (Bus, Bus->SclPin, GPIO_CON_INPUT);
  HsI2cSetPinCon (Bus, Bus->SdaPin, GPIO_CON_INPUT);
  MicroSecondDelay (HSI2C_RECOVERY_HALF_US);

  DEBUG ((
    DEBUG_WARN,
    "HsI2c@0x%lx: bus recovery: SCL=%u SDA=%u\n",
    (UINT64)Bus->Base,
    HsI2cPinHigh (Bus, Bus->SclPin),
    HsI2cPinHigh (Bus, Bus->SdaPin)
    ));

  //
  // Wait (bounded, 500 ms like Linux) for a slave stretching SCL.
  //
  for (Waited = 0; !HsI2cPinHigh (Bus, Bus->SclPin) && (Waited < 500); Waited++) {
    MicroSecondDelay (1000);
  }

  if (!HsI2cPinHigh (Bus, Bus->SdaPin)) {
    HsI2cSetPinLevel (Bus, Bus->SclPin, TRUE);
    HsI2cSetPinCon (Bus, Bus->SclPin, GPIO_CON_OUTPUT);
    for (Pulse = 0; Pulse < HSI2C_RECOVERY_PULSES; Pulse++) {
      HsI2cSetPinLevel (Bus, Bus->SclPin, FALSE);
      MicroSecondDelay (HSI2C_RECOVERY_HALF_US);
      HsI2cSetPinLevel (Bus, Bus->SclPin, TRUE);
      MicroSecondDelay (HSI2C_RECOVERY_HALF_US);
      if (HsI2cPinHigh (Bus, Bus->SdaPin)) {
        break;
      }
    }

    HsI2cSetPinCon (Bus, Bus->SclPin, GPIO_CON_INPUT);
    DEBUG ((DEBUG_WARN, "HsI2c@0x%lx: bus recovery: %u SCL pulses\n", (UINT64)Bus->Base, (UINT32)Pulse));
  }

  Status = HsI2cPinHigh (Bus, Bus->SdaPin) ? EFI_SUCCESS : EFI_DEVICE_ERROR;

  //
  // Give the pins back to the controller and reset it.
  //
  MmioWrite32 (Bus->GpioBankBase + GPIO_CON, OrigCon);
  if (Bus->Initialized) {
    HsI2cResetController (Bus);
  }

  DEBUG ((DEBUG_WARN, "HsI2c@0x%lx: bus recovery %r\n", (UINT64)Bus->Base, Status));
  return Status;
}
