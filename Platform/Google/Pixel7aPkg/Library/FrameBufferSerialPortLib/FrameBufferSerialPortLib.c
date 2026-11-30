/** @file
  SerialPortLib instance that renders text onto a linear 32 bpp framebuffer.

  This is the default DEBUG sink on the Pixel 7a, which has no easily
  reachable UART. Design notes:

  - Works with the MMU and caches off (PrePi entry): only naturally aligned
    32/64-bit accesses are made to the framebuffer, and no HOBs or memory
    allocations are required. Until PrePi publishes the framebuffer HOB the
    geometry comes from PCDs and the cursor lives in a module global.
  - Once PrePi has produced the gPixel7aFrameBufferInfoHobGuid HOB, the
    geometry comes from that HOB and the cursor from the console state page
    it points to, so that PrePi, the DXE core and all DXE drivers append to
    the same screen instead of overwriting each other. The HOB is looked up
    on every call (it is cheap and the DXE core relocates the HOB list).
  - When the bottom is reached the screen scrolls up by a quarter of its
    height at once, which keeps the (slow, uncached) full-screen moves rare.
  - ANSI escape sequences are swallowed; '\n' implies a carriage return.
  - After drawing, FrameBufferFlushLib is called (rate limited) so that the
    command-mode panel actually shows the new content.
  - Once SimpleFbDxe has handed the screen to the GOP it sets
    PIXEL7A_FBCON_FLAG_YIELD and, if PcdFrameBufferConsoleYieldToGop is TRUE,
    output stops so that it does not garble the graphical console.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <PiDxe.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SerialIo.h>

#include <Library/ArmGenericTimerCounterLib.h>
#include <Library/BaseLib.h>
#include <Library/FrameBufferFlushLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

#include <Guid/Pixel7aFrameBuffer.h>

#include "FrameBufferSerialPortLib.h"

#define ESC_STATE_NONE  0
#define ESC_STATE_ESC   1
#define ESC_STATE_CSI   2

#define TAB_WIDTH  8

typedef struct {
  UINTN                  Base;
  UINT32                 Width;
  UINT32                 Height;
  UINT32                 PixelsPerScanLine;
  UINT32                 Scale;
  UINT32                 CellWidth;
  UINT32                 CellHeight;
  UINT32                 Columns;
  UINT32                 Rows;
  UINT32                 Fg;
  UINT32                 Bg;
  PIXEL7A_FBCON_STATE    *State;
} FBCON_CONTEXT;

//
// Cursor used before PrePi has published the console state page, and as a
// fallback if a module runs without the HOB.
//
STATIC PIXEL7A_FBCON_STATE  mLocalState;

/**
  Convert a 0x00RRGGBB colour to the in-memory pixel value.

  @param[in] Rgb     Colour as 0x00RRGGBB.
  @param[in] Format  EFI_GRAPHICS_PIXEL_FORMAT of the framebuffer.

  @return  32-bit pixel value.
**/
STATIC
UINT32
FbConColor (
  IN UINT32  Rgb,
  IN UINT32  Format
  )
{
  if (Format == PixelRedGreenBlueReserved8BitPerColor) {
    return ((Rgb & 0xFF) << 16) | (Rgb & 0xFF00) | ((Rgb >> 16) & 0xFF);
  }

  return Rgb & 0x00FFFFFF;
}

/**
  Look up the framebuffer geometry and the console state.

  @param[out] Ctx  Console context.

  @retval TRUE   The context is usable.
  @retval FALSE  There is no usable framebuffer.
**/
STATIC
BOOLEAN
FbConGetContext (
  OUT FBCON_CONTEXT  *Ctx
  )
{
  EFI_HOB_GUID_TYPE         *GuidHob;
  PIXEL7A_FRAMEBUFFER_INFO  *Info;
  PIXEL7A_FBCON_STATE       *State;
  UINT32                    Format;

  if (!FixedPcdGetBool (PcdFrameBufferEnable)) {
    return FALSE;
  }

  Info = NULL;
  if (GetHobList () != NULL) {
    GuidHob = GetFirstGuidHob (&gPixel7aFrameBufferInfoHobGuid);
    if (GuidHob != NULL) {
      Info = GET_GUID_HOB_DATA (GuidHob);
    }
  }

  State = &mLocalState;
  if (Info != NULL) {
    if (Info->Base == 0) {
      return FALSE;
    }

    Ctx->Base              = (UINTN)Info->Base;
    Ctx->Width             = Info->Width;
    Ctx->Height            = Info->Height;
    Ctx->PixelsPerScanLine = Info->PixelsPerScanLine;
    Format                 = Info->PixelFormat;

    if (Info->ConsoleState != 0) {
      State = (PIXEL7A_FBCON_STATE *)(UINTN)Info->ConsoleState;
      if (State->Signature != PIXEL7A_FBCON_STATE_SIGNATURE) {
        //
        // First use of the shared page (PrePi just created it): carry over
        // the cursor used so far so that no early output is overwritten.
        //
        State->Column        = mLocalState.Column;
        State->Row           = mLocalState.Row;
        State->EscapeState   = mLocalState.EscapeState;
        State->LastFlushTick = mLocalState.LastFlushTick;
        State->Flags         = 0;
        State->Signature     = PIXEL7A_FBCON_STATE_SIGNATURE;
      }
    }
  } else {
    Ctx->Base              = (UINTN)FixedPcdGet64 (PcdFrameBufferBase);
    Ctx->Width             = FixedPcdGet32 (PcdFrameBufferWidth);
    Ctx->Height            = FixedPcdGet32 (PcdFrameBufferHeight);
    Ctx->PixelsPerScanLine = FixedPcdGet32 (PcdFrameBufferPixelsPerScanLine);
    Format                 = FixedPcdGet32 (PcdFrameBufferPixelFormat);
  }

  if (State == &mLocalState) {
    mLocalState.Signature = PIXEL7A_FBCON_STATE_SIGNATURE;
  }

  Ctx->State = State;

  if ((Ctx->Base == 0) || ((Ctx->Base & 3) != 0) ||
      (Ctx->PixelsPerScanLine < Ctx->Width) ||
      ((Format != PixelRedGreenBlueReserved8BitPerColor) &&
       (Format != PixelBlueGreenRedReserved8BitPerColor)))
  {
    return FALSE;
  }

  Ctx->Scale = FixedPcdGet32 (PcdFrameBufferConsoleScale);
  if (Ctx->Scale == 0) {
    Ctx->Scale = 1;
  }

  Ctx->CellWidth  = FBCON_GLYPH_WIDTH * Ctx->Scale;
  Ctx->CellHeight = FBCON_GLYPH_HEIGHT * Ctx->Scale;
  Ctx->Columns    = Ctx->Width / Ctx->CellWidth;
  Ctx->Rows       = Ctx->Height / Ctx->CellHeight;
  if ((Ctx->Columns == 0) || (Ctx->Rows == 0)) {
    return FALSE;
  }

  Ctx->Fg = FbConColor (FixedPcdGet32 (PcdFrameBufferConsoleFgColor), Format);
  Ctx->Bg = FbConColor (FixedPcdGet32 (PcdFrameBufferConsoleBgColor), Format);

  //
  // Sanitize a cursor that may come from a different geometry.
  //
  if (State->Column >= Ctx->Columns) {
    State->Column = 0;
    State->Row++;
  }

  return TRUE;
}

/**
  Fill pixel rows [FirstLine, FirstLine + Lines) with the background colour.

  @param[in] Ctx        Console context.
  @param[in] FirstLine  First pixel row.
  @param[in] Lines      Number of pixel rows.
**/
STATIC
VOID
FbConClearLines (
  IN FBCON_CONTEXT  *Ctx,
  IN UINT32         FirstLine,
  IN UINT32         Lines
  )
{
  volatile UINT32  *Pixel;
  UINT32           Y;
  UINT32           X;

  for (Y = FirstLine; Y < FirstLine + Lines && Y < Ctx->Height; Y++) {
    Pixel = (volatile UINT32 *)(Ctx->Base + (UINTN)Y * Ctx->PixelsPerScanLine * 4);
    for (X = 0; X < Ctx->Width; X++) {
      Pixel[X] = Ctx->Bg;
    }
  }
}

/**
  Scroll the text area up by a number of text lines.

  @param[in] Ctx    Console context.
  @param[in] Lines  Number of text lines to scroll by (< Ctx->Rows).
**/
STATIC
VOID
FbConScroll (
  IN FBCON_CONTEXT  *Ctx,
  IN UINT32         Lines
  )
{
  UINTN            Stride;
  UINTN            Count;
  UINTN            Index;
  UINTN            Shift;
  volatile UINT64  *Dst64;
  volatile UINT64  *Src64;
  volatile UINT32  *Dst32;
  volatile UINT32  *Src32;

  Stride = (UINTN)Ctx->PixelsPerScanLine * 4;
  Shift  = (UINTN)Lines * Ctx->CellHeight;
  Count  = ((UINTN)Ctx->Rows * Ctx->CellHeight - Shift) * Stride;

  if (((Ctx->Base | Stride) & 7) == 0) {
    Dst64 = (volatile UINT64 *)Ctx->Base;
    Src64 = (volatile UINT64 *)(Ctx->Base + Shift * Stride);
    for (Index = 0; Index < Count / 8; Index++) {
      Dst64[Index] = Src64[Index];
    }
  } else {
    Dst32 = (volatile UINT32 *)Ctx->Base;
    Src32 = (volatile UINT32 *)(Ctx->Base + Shift * Stride);
    for (Index = 0; Index < Count / 4; Index++) {
      Dst32[Index] = Src32[Index];
    }
  }

  FbConClearLines (
    Ctx,
    (Ctx->Rows - Lines) * Ctx->CellHeight,
    Lines * Ctx->CellHeight
    );
}

/**
  Move the cursor to the start of the next line, scrolling if needed.

  @param[in] Ctx  Console context.
**/
STATIC
VOID
FbConNewLine (
  IN FBCON_CONTEXT  *Ctx
  )
{
  PIXEL7A_FBCON_STATE  *State;
  UINT32               Lines;

  State         = Ctx->State;
  State->Column = 0;
  State->Row++;
  if (State->Row >= Ctx->Rows) {
    Lines = Ctx->Rows / 4;
    if (Lines == 0) {
      Lines = 1;
    }

    if (State->Row - Ctx->Rows + 1 > Lines) {
      //
      // Cursor came from a taller geometry: just restart at the top.
      //
      FbConClearLines (Ctx, 0, Ctx->Rows * Ctx->CellHeight);
      State->Row = 0;
    } else {
      FbConScroll (Ctx, Lines);
      State->Row -= Lines;
    }
  }

  //
  // Clear the new line so that stale text does not show through.
  //
  FbConClearLines (Ctx, State->Row * Ctx->CellHeight, Ctx->CellHeight);
}

/**
  Draw one printable character at the cursor and advance it.

  @param[in] Ctx        Console context.
  @param[in] Character  ASCII character.
**/
STATIC
VOID
FbConPutGlyph (
  IN FBCON_CONTEXT  *Ctx,
  IN CHAR8          Character
  )
{
  CONST UINT8      *Glyph;
  volatile UINT32  *Pixel;
  UINTN            Stride;
  UINTN            Origin;
  UINT32           GlyphRow;
  UINT32           Bits;
  UINT32           Sy;
  UINT32           X;
  UINT32           Sx;
  UINT32           Color;

  if ((Character < FBCON_FIRST_CHAR) || (Character > FBCON_LAST_CHAR)) {
    Character = '?';
  }

  if (Ctx->State->Row >= Ctx->Rows) {
    FbConNewLine (Ctx);
  }

  Glyph  = mFbConFont[Character - FBCON_FIRST_CHAR];
  Stride = (UINTN)Ctx->PixelsPerScanLine * 4;
  Origin = Ctx->Base +
           (UINTN)Ctx->State->Row * Ctx->CellHeight * Stride +
           (UINTN)Ctx->State->Column * Ctx->CellWidth * 4;

  for (GlyphRow = 0; GlyphRow < FBCON_GLYPH_HEIGHT; GlyphRow++) {
    Bits = Glyph[GlyphRow];
    for (Sy = 0; Sy < Ctx->Scale; Sy++) {
      Pixel = (volatile UINT32 *)(Origin + ((UINTN)GlyphRow * Ctx->Scale + Sy) * Stride);
      for (X = 0; X < FBCON_GLYPH_WIDTH; X++) {
        Color = ((Bits & (0x80U >> X)) != 0) ? Ctx->Fg : Ctx->Bg;
        for (Sx = 0; Sx < Ctx->Scale; Sx++) {
          *Pixel++ = Color;
        }
      }
    }
  }

  Ctx->State->Column++;
  if (Ctx->State->Column >= Ctx->Columns) {
    FbConNewLine (Ctx);
  }
}

/**
  Interpret one output byte.

  @param[in] Ctx        Console context.
  @param[in] Character  Byte to output.
**/
STATIC
VOID
FbConPutChar (
  IN FBCON_CONTEXT  *Ctx,
  IN CHAR8          Character
  )
{
  PIXEL7A_FBCON_STATE  *State;

  State = Ctx->State;

  switch (State->EscapeState) {
    case ESC_STATE_ESC:
      State->EscapeState = (Character == '[') ? ESC_STATE_CSI : ESC_STATE_NONE;
      return;
    case ESC_STATE_CSI:
      if ((Character >= 0x40) && (Character <= 0x7E)) {
        State->EscapeState = ESC_STATE_NONE;
      }

      return;
    default:
      break;
  }

  switch (Character) {
    case 0x1B:
      State->EscapeState = ESC_STATE_ESC;
      break;
    case '\n':
      FbConNewLine (Ctx);
      break;
    case '\r':
      State->Column = 0;
      break;
    case '\b':
      if (State->Column > 0) {
        State->Column--;
      }

      break;
    case '\t':
      do {
        FbConPutGlyph (Ctx, ' ');
      } while ((State->Column % TAB_WIDTH) != 0 && State->Column != 0);

      break;
    case '\0':
    case '\a':
      break;
    default:
      FbConPutGlyph (Ctx, Character);
      break;
  }
}

/**
  Initialize the serial device hardware.

  Nothing to do: the framebuffer was set up by the previous boot stage.

  @retval RETURN_SUCCESS  Always.
**/
RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  return RETURN_SUCCESS;
}

/**
  Write data to the framebuffer console.

  @param[in] Buffer         Data to write.
  @param[in] NumberOfBytes  Number of bytes to write.

  @return  NumberOfBytes (the data is consumed even if it cannot be shown).
**/
UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  FBCON_CONTEXT  Ctx;
  UINTN          Index;
  UINT64         Now;
  UINT64         Interval;

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  if (!FbConGetContext (&Ctx)) {
    return NumberOfBytes;
  }

  if (FixedPcdGetBool (PcdFrameBufferConsoleYieldToGop) &&
      ((Ctx.State->Flags & PIXEL7A_FBCON_FLAG_YIELD) != 0))
  {
    return NumberOfBytes;
  }

  for (Index = 0; Index < NumberOfBytes; Index++) {
    FbConPutChar (&Ctx, (CHAR8)Buffer[Index]);
  }

  //
  // Make the display controller show the new content. The first flush arms
  // the DECON hardware (TE) trigger, after which the panel is refreshed from
  // the framebuffer on every TE pulse without further software involvement.
  // PcdFrameBufferConsoleFlushIntervalMs != 0 re-arms it periodically as a
  // fallback.
  //
  Now = ArmGenericTimerGetSystemCount ();
  if (Ctx.State->LastFlushTick == 0) {
    FrameBufferFlush (TRUE);
    Ctx.State->LastFlushTick = (Now == 0) ? 1 : Now;
  } else if (FixedPcdGet32 (PcdFrameBufferConsoleFlushIntervalMs) != 0) {
    Interval = DivU64x32 (
                 MultU64x32 (
                   ArmGenericTimerGetTimerFreq (),
                   FixedPcdGet32 (PcdFrameBufferConsoleFlushIntervalMs)
                   ),
                 1000
                 );
    if ((Now - Ctx.State->LastFlushTick) >= Interval) {
      FrameBufferFlush (TRUE);
      Ctx.State->LastFlushTick = (Now == 0) ? 1 : Now;
    }
  }

  return NumberOfBytes;
}

/**
  Read data from the serial device. Input is not supported.

  @param[out] Buffer         Unused.
  @param[in]  NumberOfBytes  Unused.

  @retval 0  Always.
**/
UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  return 0;
}

/**
  Polls the serial device for input. Input is not supported.

  @retval FALSE  Always.
**/
BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

/**
  Sets the control bits on a serial device.

  @param[in] Control  Unused.

  @retval RETURN_UNSUPPORTED  Always.
**/
RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

/**
  Retrieve the status of the control bits on a serial device.

  @param[out] Control  Always reports an empty output buffer.

  @retval RETURN_SUCCESS  Always.
**/
RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  *Control = EFI_SERIAL_OUTPUT_BUFFER_EMPTY;
  return RETURN_SUCCESS;
}

/**
  Sets the baud rate, receive FIFO depth, timeout, parity, data bits and
  stop bits. Not applicable to a framebuffer.

  @retval RETURN_UNSUPPORTED  Always.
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
  return RETURN_UNSUPPORTED;
}
