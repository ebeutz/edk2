/** @file
  SerialPortLib for the Samsung/Exynos USI UART of Google Tensor G2 (gs201).

  Register layout: S5PV210/Exynos4210 style UART as described for
  "google,gs101-uart" in Linux drivers/tty/serial/samsung_tty.c (see
  Include/ExynosUart.h for the details and sources). The port only tolerates
  32-bit accesses (UPIO_MEM32 / reg-io-width = <4>), so only MmioRead32 and
  MmioWrite32 are used.

  Design notes:
  - No global or static writable data: the library must work from XIP SEC
    code with the MMU (and therefore caches) off.
  - With PcdExynosUartClockHz == 0 (the default) SerialPortInitialize() does
    not touch the divisor or line settings: the Android bootloader (ABL)
    configures the UART when "fastboot oem uart enable" has been used, at
    115200 8N1 by default or at the rate set by "fastboot oem uart config".
    It only makes sure the USI wrapper is out of reset, the FIFOs are on and
    TX/RX are in polling ("interrupt or polling") mode.
  - If ABL did not enable the UART, its clock and pin mux may be off. The
    write path therefore gives up after a bounded wait instead of hanging.

  Nothing in this file has been tested on real hardware yet.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

#include <ExynosUart.h>

//
// Upper bound on status polls while waiting for TX FIFO space or for the
// transmitter to drain. One character at 115200 baud is ~87 us and a full
// 256-byte FIFO drains in ~22 ms; an MMIO read takes well under 1 us, so
// this allows >100 ms per character before giving up. This is a guess
// chosen to be generous; it only matters when the UART is not clocked.
//
#define EXYNOS_UART_POLL_LIMIT  0x100000

#define EXYNOS_UART_SUPPORTED_SET_CONTROL  (EFI_SERIAL_REQUEST_TO_SEND             | \
                                            EFI_SERIAL_HARDWARE_LOOPBACK_ENABLE    | \
                                            EFI_SERIAL_HARDWARE_FLOW_CONTROL_ENABLE)

/**
  Return the UART MMIO base.
**/
STATIC
UINTN
UartBase (
  VOID
  )
{
  return (UINTN)PcdGet64 (PcdExynosUartBase);
}

/**
  Return TRUE if the FIFOs are enabled (UFCON.FIFOMODE).
**/
STATIC
BOOLEAN
FifoEnabled (
  IN UINTN  Base
  )
{
  return (MmioRead32 (Base + EXYNOS_UFCON) & EXYNOS_UFCON_FIFOMODE) != 0;
}

/**
  Return TRUE if the transmitter can accept another character.
**/
STATIC
BOOLEAN
TxReady (
  IN UINTN  Base
  )
{
  if (FifoEnabled (Base)) {
    return (MmioRead32 (Base + EXYNOS_UFSTAT) & EXYNOS_UFSTAT_TXFULL) == 0;
  }

  return (MmioRead32 (Base + EXYNOS_UTRSTAT) & EXYNOS_UTRSTAT_TXFE) != 0;
}

/**
  Return TRUE if at least one received character is waiting.
**/
STATIC
BOOLEAN
RxReady (
  IN UINTN  Base
  )
{
  if (FifoEnabled (Base)) {
    return (MmioRead32 (Base + EXYNOS_UFSTAT) &
            (EXYNOS_UFSTAT_RXCNT_MASK | EXYNOS_UFSTAT_RXFULL)) != 0;
  }

  return (MmioRead32 (Base + EXYNOS_UTRSTAT) & EXYNOS_UTRSTAT_RXDR) != 0;
}

/**
  Wait (bounded) until the FIFO and the shift register are both empty.

  @retval TRUE   The transmitter is idle.
  @retval FALSE  Timed out.
**/
STATIC
BOOLEAN
WaitTxIdle (
  IN UINTN  Base
  )
{
  UINTN  Count;

  for (Count = 0; Count < EXYNOS_UART_POLL_LIMIT; Count++) {
    if ((MmioRead32 (Base + EXYNOS_UTRSTAT) & EXYNOS_UTRSTAT_TXE) != 0) {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Program the baud rate divisor (only used when PcdExynosUartClockHz != 0).

  Same arithmetic as s3c24xx_serial_getclk()/set_termios() for ports with
  has_divslot and has_fracval: Div = Clk / Baud, UBRDIV = Div / 16 - 1,
  UFRACVAL = Div % 16.

  @retval RETURN_SUCCESS            Programmed (or already programmed).
  @retval RETURN_INVALID_PARAMETER  Baud rate cannot be produced from Clock.
**/
STATIC
RETURN_STATUS
ProgramDivisor (
  IN UINTN   Base,
  IN UINT32  ClockHz,
  IN UINT64  BaudRate
  )
{
  UINT64  Div;
  UINT32  Ubrdiv;
  UINT32  Ufracval;

  if ((BaudRate == 0) || (BaudRate > ClockHz)) {
    return RETURN_INVALID_PARAMETER;
  }

  Div = ClockHz / BaudRate;
  if ((Div < 16) || ((Div / 16) - 1 > 0xFFFF)) {
    return RETURN_INVALID_PARAMETER;
  }

  Ubrdiv   = (UINT32)(Div / 16) - 1;
  Ufracval = (UINT32)(Div % 16);

  if ((MmioRead32 (Base + EXYNOS_UBRDIV) != Ubrdiv) ||
      (MmioRead32 (Base + EXYNOS_UFRACVAL) != Ufracval))
  {
    WaitTxIdle (Base);
    MmioWrite32 (Base + EXYNOS_UBRDIV, Ubrdiv);
    MmioWrite32 (Base + EXYNOS_UFRACVAL, Ufracval);
  }

  return RETURN_SUCCESS;
}

/**
  Initialize the serial device hardware.

  @retval RETURN_SUCCESS        The serial device was initialized.
  @retval RETURN_DEVICE_ERROR   The serial device could not be initialized.
**/
RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  UINTN   Base;
  UINT32  ClockHz;
  UINT32  Reg;
  UINT32  NewReg;

  Base    = UartBase ();
  ClockHz = PcdGet32 (PcdExynosUartClockHz);

  if (Base == 0) {
    return RETURN_DEVICE_ERROR;
  }

  //
  // USI v2: the protocol block is held in reset until USI_CON.RESET is
  // cleared (exynos_usi_enable() in Linux). ABL normally has done this
  // already; only write if needed.
  //
  if (PcdGetBool (PcdExynosUartHasUsiV2)) {
    Reg = MmioRead32 (Base + EXYNOS_USI_CON);
    if ((Reg & EXYNOS_USI_CON_RESET) != 0) {
      MmioWrite32 (Base + EXYNOS_USI_CON, Reg & ~(UINT32)EXYNOS_USI_CON_RESET);
      Reg  = MmioRead32 (Base + EXYNOS_USI_OPTION);
      Reg &= ~(UINT32)EXYNOS_USI_OPTION_CLKSTOP_ON;
      Reg |= EXYNOS_USI_OPTION_CLKREQ_ON;
      MmioWrite32 (Base + EXYNOS_USI_OPTION, Reg);
    }
  }

  if (ClockHz != 0) {
    //
    // Full (re)configuration: 8N1, no flow control, FIFOs reset and enabled,
    // UART interrupts masked (this library polls).
    //
    WaitTxIdle (Base);
    MmioWrite32 (Base + EXYNOS_UINTM, EXYNOS_UINT_ALL);
    MmioWrite32 (Base + EXYNOS_UINTP, EXYNOS_UINT_ALL);
    MmioWrite32 (Base + EXYNOS_ULCON, EXYNOS_ULCON_CS8 | EXYNOS_ULCON_PNONE);
    MmioWrite32 (Base + EXYNOS_UMCON, 0);
    MmioWrite32 (
      Base + EXYNOS_UFCON,
      EXYNOS_UFCON_FIFOMODE | EXYNOS_UFCON_RESETRX | EXYNOS_UFCON_RESETTX
      );
    if (RETURN_ERROR (ProgramDivisor (Base, ClockHz, PcdGet32 (PcdExynosUartBaudRate)))) {
      return RETURN_DEVICE_ERROR;
    }
  } else if (!FifoEnabled (Base)) {
    //
    // Keep ABL's line settings but make sure the FIFOs are on so the
    // UFSTAT based flow below has room to work with.
    //
    MmioWrite32 (Base + EXYNOS_UFCON, MmioRead32 (Base + EXYNOS_UFCON) | EXYNOS_UFCON_FIFOMODE);
  }

  //
  // Ensure TX and RX are enabled in "interrupt or polling" mode, and that
  // loopback and send-break are off. Writes only if something differs.
  //
  Reg     = MmioRead32 (Base + EXYNOS_UCON);
  NewReg  = Reg & ~(UINT32)(EXYNOS_UCON_RXMODE_MASK | EXYNOS_UCON_TXMODE_MASK |
                            EXYNOS_UCON_LOOPBACK | EXYNOS_UCON_SBREAK);
  NewReg |= EXYNOS_UCON_RXMODE_CPU | EXYNOS_UCON_TXMODE_CPU;
  if (NewReg != Reg) {
    MmioWrite32 (Base + EXYNOS_UCON, NewReg);
  }

  return RETURN_SUCCESS;
}

/**
  Write data from buffer to serial device.

  @param  Buffer           Pointer to the data buffer to be written.
  @param  NumberOfBytes    Number of bytes to written to the serial device.

  @retval 0                NumberOfBytes is 0.
  @retval >0               The number of bytes written to the serial device.
                           If this value is less than NumberOfBytes, then the
                           write operation failed (UART appears stuck).
**/
UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  UINTN  Base;
  UINTN  Index;
  UINTN  Count;

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  Base = UartBase ();

  for (Index = 0; Index < NumberOfBytes; Index++) {
    for (Count = 0; !TxReady (Base); Count++) {
      if (Count >= EXYNOS_UART_POLL_LIMIT) {
        return Index;
      }
    }

    MmioWrite32 (Base + EXYNOS_UTXH, Buffer[Index]);
  }

  return NumberOfBytes;
}

/**
  Read data from serial device and save the data in buffer. Blocks until
  NumberOfBytes bytes have been received.

  @param  Buffer           Pointer to the data buffer to store the data read.
  @param  NumberOfBytes    Number of bytes to read from the serial device.

  @retval 0                NumberOfBytes is 0.
  @retval >0               The number of bytes read from the serial device.
**/
UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  UINTN  Base;
  UINTN  Index;

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  Base = UartBase ();

  for (Index = 0; Index < NumberOfBytes; Index++) {
    while (!RxReady (Base)) {
    }

    Buffer[Index] = (UINT8)MmioRead32 (Base + EXYNOS_URXH);
  }

  return NumberOfBytes;
}

/**
  Polls a serial device to see if there is any data waiting to be read.

  @retval TRUE             Data is waiting to be read from the serial device.
  @retval FALSE            There is no data waiting to be read.
**/
BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return RxReady (UartBase ());
}

/**
  Sets the control bits on a serial device.

  Supported: EFI_SERIAL_REQUEST_TO_SEND (UMCON.RTS),
  EFI_SERIAL_HARDWARE_LOOPBACK_ENABLE (UCON.LOOPBACK) and
  EFI_SERIAL_HARDWARE_FLOW_CONTROL_ENABLE (UMCON.AFC). Whether the debug
  UART's RTS/CTS pins are wired on the Pixel 7a is unknown (probably not:
  only TX/RX are routed to the USB-C SBU pins).

  @param Control                Sets the bits of Control that are settable.

  @retval RETURN_SUCCESS        The new control bits were set.
  @retval RETURN_UNSUPPORTED    A requested bit is not supported.
**/
RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  UINTN   Base;
  UINT32  Ucon;
  UINT32  Umcon;

  if ((Control & ~(UINT32)EXYNOS_UART_SUPPORTED_SET_CONTROL) != 0) {
    return RETURN_UNSUPPORTED;
  }

  Base  = UartBase ();
  Ucon  = MmioRead32 (Base + EXYNOS_UCON);
  Umcon = MmioRead32 (Base + EXYNOS_UMCON);

  if ((Control & EFI_SERIAL_HARDWARE_LOOPBACK_ENABLE) != 0) {
    Ucon |= EXYNOS_UCON_LOOPBACK;
  } else {
    Ucon &= ~(UINT32)EXYNOS_UCON_LOOPBACK;
  }

  if ((Control & EFI_SERIAL_REQUEST_TO_SEND) != 0) {
    Umcon |= EXYNOS_UMCON_RTS;
  } else {
    Umcon &= ~(UINT32)EXYNOS_UMCON_RTS;
  }

  if ((Control & EFI_SERIAL_HARDWARE_FLOW_CONTROL_ENABLE) != 0) {
    Umcon |= EXYNOS_UMCON_AFC;
  } else {
    Umcon &= ~(UINT32)EXYNOS_UMCON_AFC;
  }

  MmioWrite32 (Base + EXYNOS_UMCON, Umcon);
  MmioWrite32 (Base + EXYNOS_UCON, Ucon);

  return RETURN_SUCCESS;
}

/**
  Retrieve the status of the control bits on a serial device.

  @param Control                A pointer to return the current control signals.

  @retval RETURN_SUCCESS        The control bits were read.
**/
RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  UINTN   Base;
  UINT32  Ucon;
  UINT32  Umcon;

  if (Control == NULL) {
    return RETURN_INVALID_PARAMETER;
  }

  Base     = UartBase ();
  *Control = 0;
  Ucon     = MmioRead32 (Base + EXYNOS_UCON);
  Umcon    = MmioRead32 (Base + EXYNOS_UMCON);

  if ((MmioRead32 (Base + EXYNOS_UMSTAT) & EXYNOS_UMSTAT_CTS) != 0) {
    *Control |= EFI_SERIAL_CLEAR_TO_SEND;
  }

  if ((Umcon & EXYNOS_UMCON_RTS) != 0) {
    *Control |= EFI_SERIAL_REQUEST_TO_SEND;
  }

  if ((Umcon & EXYNOS_UMCON_AFC) != 0) {
    *Control |= EFI_SERIAL_HARDWARE_FLOW_CONTROL_ENABLE;
  }

  if ((Ucon & EXYNOS_UCON_LOOPBACK) != 0) {
    *Control |= EFI_SERIAL_HARDWARE_LOOPBACK_ENABLE;
  }

  if (!RxReady (Base)) {
    *Control |= EFI_SERIAL_INPUT_BUFFER_EMPTY;
  }

  if ((MmioRead32 (Base + EXYNOS_UTRSTAT) & EXYNOS_UTRSTAT_TXE) != 0) {
    *Control |= EFI_SERIAL_OUTPUT_BUFFER_EMPTY;
  }

  return RETURN_SUCCESS;
}

/**
  Sets the baud rate, receive FIFO depth, transmit/receive time out, parity,
  data bits, and stop bits on a serial device (best effort).

  - The baud rate can only be changed when PcdExynosUartClockHz is non-zero;
    otherwise the configured PcdExynosUartBaudRate is reported back (the
    divisor programmed by ABL is assumed to match it).
  - The receive FIFO depth is fixed (PcdExynosUartFifoSize) and is reported
    back; the timeout is not implemented in hardware and is passed through.
  - Parity, data bits and stop bits are programmed into ULCON, but ULCON is
    only written when the requested framing differs from the current one.

  @retval RETURN_SUCCESS            The attributes were set (or reported).
  @retval RETURN_INVALID_PARAMETER  An attribute value is not supported.
**/
RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  UINTN          Base;
  UINT32         ClockHz;
  UINT32         Ulcon;
  UINT32         NewUlcon;
  RETURN_STATUS  Status;

  if ((BaudRate == NULL) || (ReceiveFifoDepth == NULL) || (Timeout == NULL) ||
      (Parity == NULL) || (DataBits == NULL) || (StopBits == NULL))
  {
    return RETURN_INVALID_PARAMETER;
  }

  Base    = UartBase ();
  ClockHz = PcdGet32 (PcdExynosUartClockHz);

  //
  // Framing.
  //
  if (*DataBits == 0) {
    *DataBits = 8;
  }

  if ((*DataBits < 5) || (*DataBits > 8)) {
    return RETURN_INVALID_PARAMETER;
  }

  NewUlcon = (UINT32)(*DataBits - 5) & EXYNOS_ULCON_CS_MASK;

  switch (*Parity) {
    case DefaultParity:
      *Parity = NoParity;
    // Fall through
    case NoParity:
      NewUlcon |= EXYNOS_ULCON_PNONE;
      break;
    case EvenParity:
      NewUlcon |= EXYNOS_ULCON_PEVEN;
      break;
    case OddParity:
      NewUlcon |= EXYNOS_ULCON_PODD;
      break;
    case MarkParity:
      NewUlcon |= EXYNOS_ULCON_PMARK;
      break;
    case SpaceParity:
      NewUlcon |= EXYNOS_ULCON_PSPACE;
      break;
    default:
      return RETURN_INVALID_PARAMETER;
  }

  switch (*StopBits) {
    case DefaultStopBits:
      *StopBits = OneStopBit;
    // Fall through
    case OneStopBit:
      break;
    case OneFiveStopBits:
      //
      // STOPB selects 1.5 stop bits only for 5-bit characters.
      //
      if (*DataBits != 5) {
        return RETURN_INVALID_PARAMETER;
      }

      NewUlcon |= EXYNOS_ULCON_STOPB;
      break;
    case TwoStopBits:
      if (*DataBits == 5) {
        return RETURN_INVALID_PARAMETER;
      }

      NewUlcon |= EXYNOS_ULCON_STOPB;
      break;
    default:
      return RETURN_INVALID_PARAMETER;
  }

  //
  // Baud rate.
  //
  if (*BaudRate == 0) {
    *BaudRate = PcdGet32 (PcdExynosUartBaudRate);
  }

  if (ClockHz != 0) {
    Status = ProgramDivisor (Base, ClockHz, *BaudRate);
    if (RETURN_ERROR (Status)) {
      return Status;
    }
  } else {
    *BaudRate = PcdGet32 (PcdExynosUartBaudRate);
  }

  //
  // FIFO depth is fixed by the hardware; timeout is not a hardware setting.
  //
  *ReceiveFifoDepth = PcdGet32 (PcdExynosUartFifoSize);

  Ulcon = MmioRead32 (Base + EXYNOS_ULCON);
  if ((Ulcon & EXYNOS_ULCON_CFG_MASK) != NewUlcon) {
    WaitTxIdle (Base);
    MmioWrite32 (Base + EXYNOS_ULCON, (Ulcon & ~(UINT32)EXYNOS_ULCON_CFG_MASK) | NewUlcon);
  }

  return RETURN_SUCCESS;
}
