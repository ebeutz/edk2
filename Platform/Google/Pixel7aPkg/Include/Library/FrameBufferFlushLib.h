/** @file
  Make CPU writes to the boot framebuffer visible on the panel.

  The Pixel 7a panel is a DSI command-mode panel: the display controller only
  fetches the framebuffer when a frame update is triggered. The ABL leaves
  the trigger masked, so this helper re-arms it.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef FRAMEBUFFER_FLUSH_LIB_H_
#define FRAMEBUFFER_FLUSH_LIB_H_

/**
  Request a display refresh from the framebuffer.

  Safe to call with the MMU off or on. Does nothing if the platform needs no
  flush (PcdDeconBase == 0).

  @param[in]  WaitForCompletion  If TRUE, wait (bounded by
                                 PcdDeconFlushTimeoutUs) until the display
                                 controller has latched the update.

  @retval TRUE   The update was latched (or no flush is needed, or
                 WaitForCompletion is FALSE).
  @retval FALSE  Timed out waiting for the display controller.
**/
BOOLEAN
EFIAPI
FrameBufferFlush (
  IN BOOLEAN  WaitForCompletion
  );

#endif // FRAMEBUFFER_FLUSH_LIB_H_
