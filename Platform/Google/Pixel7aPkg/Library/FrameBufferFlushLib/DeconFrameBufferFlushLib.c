/** @file
  FrameBufferFlushLib for the gs201 DECON0 display controller.

  The ABL leaves DECON0 (DSI command mode, hardware/TE trigger mode) with
  TRIG_CON.HW_TRIG_MASK_DECON set, so the panel keeps showing its internal
  frame memory and CPU writes to the framebuffer are never scanned out.

  Register names below follow the gs201 DECON CAL in the Google display
  driver (google-modules/display, samsung/cal_9845/regs-decon.h and
  decon_reg.c). Linux does, per frame (decon_reg_update_req_and_unmask()):
    SHD_REG_UP_REQ |= SHD_REG_UP_REQ_GLOBAL
    TRIG_CON: set HW_TRIG_EN, clear HW_TRIG_MASK_DECON
  and masks the trigger again once the frame is out. We do the same but
  never mask it again, so DECON fetches the framebuffer and refreshes the
  panel on every TE pulse with no software involvement; this also keeps
  working after ExitBootServices() for an OS using the GOP framebuffer.
  The same sequence (0x80000020 = GLOBAL | WIN(5)) was used successfully on
  a Pixel 7 (same SoC); it has not been verified on a Pixel 7a.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>
#include <Library/ArmGenericTimerCounterLib.h>
#include <Library/BaseLib.h>
#include <Library/FrameBufferFlushLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>

#define DECON_TRIGGER_CON          0x30         // TRIG_CON
#define DECON_HW_TRIG_EN           BIT0
#define DECON_HW_TRIG_MASK_DECON   BIT4
#define DECON_UPDATE_REQ           0x50         // SHD_REG_UP_REQ
#define DECON_UPDATE_REQ_GLOBAL    BIT31
#define DECON_UPDATE_REQ_WIN5      BIT5         // window used by the ABL splash
#define DECON_UPDATE_REQ_VALUE     (DECON_UPDATE_REQ_GLOBAL | DECON_UPDATE_REQ_WIN5)
#define DECON_UPDATE_REQ_PENDING   DECON_UPDATE_REQ_GLOBAL
#define DECON_TRIGGER_MASK_BITS    (DECON_HW_TRIG_MASK_DECON | DECON_HW_TRIG_EN)
#define DECON_TRIGGER_ENABLE_BITS  DECON_HW_TRIG_EN

//
// Fallback iteration bound when CNTFRQ is not programmed.
//
#define DECON_POLL_FALLBACK_ITERATIONS  1000000U

/**
  Request a display refresh from the framebuffer.

  @param[in]  WaitForCompletion  Wait for the controller to latch the update.

  @retval TRUE   Latched, not needed, or not waited for.
  @retval FALSE  Timed out.
**/
BOOLEAN
EFIAPI
FrameBufferFlush (
  IN BOOLEAN  WaitForCompletion
  )
{
  UINTN   Base;
  UINT32  Trigger;
  UINT64  Freq;
  UINT64  Start;
  UINT64  Timeout;
  UINT32  Iterations;

  Base = (UINTN)PcdGet64 (PcdDeconBase);
  if (Base == 0) {
    return TRUE;
  }

  MmioWrite32 (Base + DECON_UPDATE_REQ, DECON_UPDATE_REQ_VALUE);
  Trigger = MmioRead32 (Base + DECON_TRIGGER_CON);
  MmioWrite32 (
    Base + DECON_TRIGGER_CON,
    (Trigger & ~DECON_TRIGGER_MASK_BITS) | DECON_TRIGGER_ENABLE_BITS
    );

  if (!WaitForCompletion) {
    return TRUE;
  }

  Freq    = ArmGenericTimerGetTimerFreq ();
  Timeout = DivU64x32 (MultU64x32 (Freq, PcdGet32 (PcdDeconFlushTimeoutUs)), 1000000);
  Start   = ArmGenericTimerGetSystemCount ();

  for (Iterations = 0; ; Iterations++) {
    if ((MmioRead32 (Base + DECON_UPDATE_REQ) & DECON_UPDATE_REQ_PENDING) == 0) {
      return TRUE;
    }

    if (Freq != 0) {
      if ((ArmGenericTimerGetSystemCount () - Start) > Timeout) {
        return FALSE;
      }
    } else if (Iterations >= DECON_POLL_FALLBACK_ITERATIONS) {
      return FALSE;
    }
  }
}
