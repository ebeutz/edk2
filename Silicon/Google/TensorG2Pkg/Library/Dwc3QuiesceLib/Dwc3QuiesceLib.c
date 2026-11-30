/** @file
  Early quiesce of a DWC3 USB controller left running by the previous boot
  stage.

  The Android bootloader serves fastboot with the DWC3 in device mode right
  before it jumps to us. Its event buffer lives in memory that our memory
  map may hand out again, and the controller keeps writing events there on
  any bus activity until it is halted. This runs from PrePi, before any
  memory is allocated, and mirrors the stop sequence of the Linux dwc3
  driver (dwc3_gadget_run_stop() and dwc3_event_buffers_cleanup()); the
  register offsets are those of the Synopsys DWC_usb3x programming model.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>

#include <Library/Dwc3QuiesceLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>

#define DWC3_GCTL                  0xC110
#define DWC3_GCTL_PRTCAPDIR_SHIFT  12
#define DWC3_GCTL_PRTCAPDIR_MASK   (0x3U << DWC3_GCTL_PRTCAPDIR_SHIFT)
#define DWC3_GCTL_PRTCAP_DEVICE    2
#define DWC3_GSNPSID               0xC120
#define DWC3_GHWPARAMS1            0xC144
#define DWC3_GHWPARAMS1_NUM_INT(x)  (((x) >> 15) & 0x3F)
#define DWC3_GEVNTADRLO(n)         (0xC400 + (n) * 0x10)
#define DWC3_GEVNTADRHI(n)         (0xC404 + (n) * 0x10)
#define DWC3_GEVNTSIZ(n)           (0xC408 + (n) * 0x10)
#define DWC3_GEVNTCOUNT(n)         (0xC40C + (n) * 0x10)
#define DWC3_GEVNTSIZ_INTMASK      BIT31
#define DWC3_GEVNTCOUNT_MASK       0xFFFC
#define DWC3_DCTL                  0xC704
#define DWC3_DCTL_RUN_STOP         BIT31
#define DWC3_DEVTEN                0xC708
#define DWC3_DSTS                  0xC70C
#define DWC3_DSTS_DEVCTRLHLT       BIT22

#define DWC3_MAX_EVENT_BUFFERS  4
#define DWC3_HALT_TIMEOUT_US    100000
#define DWC3_HALT_POLL_US       10

/**
  Check the Synopsys ID register for a DWC_usb3 / DWC_usb31 / DWC_usb32.

  @param[in]  Base  DWC3 register window.

  @retval TRUE  A DWC3 core answered.
**/
STATIC
BOOLEAN
Dwc3IsPresent (
  IN UINTN  Base
  )
{
  UINT32  Id;

  Id = MmioRead32 (Base + DWC3_GSNPSID) >> 16;
  return (BOOLEAN)((Id == 0x5533) || (Id == 0x3331) || (Id == 0x3332));
}

VOID
EFIAPI
Dwc3Quiesce (
  IN UINTN  Base
  )
{
  UINT32  Gctl;
  UINT32  Count;
  UINTN   Buffers;
  UINTN   Index;
  UINTN   Waited;

  if ((Base == 0) || !Dwc3IsPresent (Base)) {
    return;
  }

  Gctl = MmioRead32 (Base + DWC3_GCTL);
  if (((Gctl & DWC3_GCTL_PRTCAPDIR_MASK) >> DWC3_GCTL_PRTCAPDIR_SHIFT) != DWC3_GCTL_PRTCAP_DEVICE) {
    return;
  }

  //
  // No new device events, then soft-disconnect and halt the device
  // controller (the host sees a disconnect, as when the bootloader exits).
  //
  MmioWrite32 (Base + DWC3_DEVTEN, 0);
  MmioAnd32 (Base + DWC3_DCTL, (UINT32) ~DWC3_DCTL_RUN_STOP);
  for (Waited = 0; Waited < DWC3_HALT_TIMEOUT_US; Waited += DWC3_HALT_POLL_US) {
    if ((MmioRead32 (Base + DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0) {
      break;
    }

    MicroSecondDelay (DWC3_HALT_POLL_US);
  }

  //
  // Detach every event buffer so that nothing is written to the previous
  // stage's memory any more, and acknowledge what is still pending.
  //
  Buffers = DWC3_GHWPARAMS1_NUM_INT (MmioRead32 (Base + DWC3_GHWPARAMS1));
  if ((Buffers == 0) || (Buffers > DWC3_MAX_EVENT_BUFFERS)) {
    Buffers = (Buffers == 0) ? 1 : DWC3_MAX_EVENT_BUFFERS;
  }

  for (Index = 0; Index < Buffers; Index++) {
    MmioWrite32 (Base + DWC3_GEVNTSIZ (Index), DWC3_GEVNTSIZ_INTMASK);
    Count = MmioRead32 (Base + DWC3_GEVNTCOUNT (Index)) & DWC3_GEVNTCOUNT_MASK;
    if (Count != 0) {
      MmioWrite32 (Base + DWC3_GEVNTCOUNT (Index), Count);
    }

    MmioWrite32 (Base + DWC3_GEVNTADRLO (Index), 0);
    MmioWrite32 (Base + DWC3_GEVNTADRHI (Index), 0);
  }
}
