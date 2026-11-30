/** @file
  Framebuffer description handed from PrePi to DXE.

  PrePi produces one gPixel7aFrameBufferInfoHobGuid GUID HOB holding a
  PIXEL7A_FRAMEBUFFER_INFO. SimpleFbDxe uses it to publish a GOP, and every
  FrameBufferSerialPortLib instance uses it (plus the console state page it
  points to) so that PrePi, the DXE core and all DXE drivers share a single
  text cursor on the screen.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef PIXEL7A_FRAMEBUFFER_H_
#define PIXEL7A_FRAMEBUFFER_H_

#define PIXEL7A_FRAMEBUFFER_INFO_HOB_GUID \
  { 0x93b30852, 0x54bc, 0x4007, { 0xb5, 0x4a, 0xb5, 0x58, 0xca, 0x55, 0x0e, 0xfa } }

#define PIXEL7A_FBCON_STATE_SIGNATURE  SIGNATURE_32 ('F', 'B', 'C', 'S')

//
// PIXEL7A_FBCON_STATE.Flags
//
#define PIXEL7A_FBCON_FLAG_YIELD  BIT0     // GOP owns the screen: stop drawing

//
// Shared text-console state. Lives in one page allocated by PrePi (boot
// services data), so its address is stable for the whole boot services
// phase, unlike the HOB list which the DXE core relocates.
//
typedef struct {
  UINT32    Signature;           // PIXEL7A_FBCON_STATE_SIGNATURE once valid
  UINT32    Flags;
  UINT32    Column;
  UINT32    Row;
  UINT32    EscapeState;         // ANSI escape sequence swallowing
  UINT32    Reserved;
  UINT64    LastFlushTick;       // generic counter value of the last flush
} PIXEL7A_FBCON_STATE;

#define PIXEL7A_FB_SOURCE_PCD  0
#define PIXEL7A_FB_SOURCE_DT   1

typedef struct {
  UINT64    Base;                // physical address of pixel (0,0)
  UINT64    Size;                // bytes reserved for the framebuffer
  UINT32    Width;
  UINT32    Height;
  UINT32    PixelsPerScanLine;
  UINT32    PixelFormat;         // EFI_GRAPHICS_PIXEL_FORMAT (32 bpp only)
  UINT64    ConsoleState;        // PIXEL7A_FBCON_STATE *, 0 if none
  UINT32    Source;              // PIXEL7A_FB_SOURCE_*
  UINT32    Reserved;
} PIXEL7A_FRAMEBUFFER_INFO;

extern EFI_GUID  gPixel7aFrameBufferInfoHobGuid;

#endif // PIXEL7A_FRAMEBUFFER_H_
