/** @file
  Internal definitions of FrameBufferSerialPortLib.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef FRAMEBUFFER_SERIAL_PORT_LIB_H_
#define FRAMEBUFFER_SERIAL_PORT_LIB_H_

#include <Base.h>

#define FBCON_GLYPH_WIDTH   8
#define FBCON_GLYPH_HEIGHT  19
#define FBCON_FIRST_CHAR    0x20
#define FBCON_LAST_CHAR     0x7E
#define FBCON_GLYPH_COUNT   (FBCON_LAST_CHAR - FBCON_FIRST_CHAR + 1)

extern CONST UINT8  mFbConFont[FBCON_GLYPH_COUNT][FBCON_GLYPH_HEIGHT];

#endif // FRAMEBUFFER_SERIAL_PORT_LIB_H_
