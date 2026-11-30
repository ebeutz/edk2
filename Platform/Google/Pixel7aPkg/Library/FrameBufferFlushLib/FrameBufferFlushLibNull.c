/** @file
  FrameBufferFlushLib for framebuffers that need no explicit flush.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>
#include <Library/FrameBufferFlushLib.h>

/**
  Request a display refresh from the framebuffer (no-op).

  @param[in]  WaitForCompletion  Ignored.

  @retval TRUE  Always.
**/
BOOLEAN
EFIAPI
FrameBufferFlush (
  IN BOOLEAN  WaitForCompletion
  )
{
  return TRUE;
}
