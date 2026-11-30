/** @file
  Graphics Output Protocol for the framebuffer left initialized by the boot
  loader.

  The framebuffer geometry comes from the gPixel7aFrameBufferInfoHobGuid HOB
  produced by PrePi (which prefers a DT simple-framebuffer node and falls
  back to PCDs), or from the PCDs directly if the HOB is missing.

  Modes:
    0  native resolution, linear framebuffer (what an OS should use);
    1  (only if PcdFrameBufferGopVirtualWidth != 0) a lower resolution with
       the same aspect ratio (default 720x1600 on the 1080x2400 panel),
       PixelBltOnly. Blt() draws into a shadow buffer which is scaled up to
       the screen (nearest neighbour). The driver points
       PcdVideo*Resolution at this mode so that GraphicsConsole (8x19 font)
       stays readable on a 6.1" panel while still offering at least 80
       columns. An OS loader that needs a linear framebuffer selects mode 0
       (Linux: video=efifb:auto).

  The Pixel 7a panel is a DSI command-mode panel: FrameBufferFlushLib arms
  the display controller's TE-driven refresh at start, after Blt() and at
  ExitBootServices().

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <Guid/Pixel7aFrameBuffer.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/FrameBufferFlushLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define MODE_NATIVE  0
#define MODE_SCALED  1

#pragma pack (1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} SIMPLE_FB_DEVICE_PATH;
#pragma pack ()

STATIC SIMPLE_FB_DEVICE_PATH  mDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8)
      }
    },
    { 0 }   // filled in from gPixel7aSimpleFbDevicePathGuid
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    {
      sizeof (EFI_DEVICE_PATH_PROTOCOL),
      0
    }
  }
};

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL          mGop;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE     mGopMode;
STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  mModeInfo[2];
STATIC FRAME_BUFFER_CONFIGURE                *mBltConfigure;
STATIC FRAME_BUFFER_CONFIGURE                *mShadowConfigure;
STATIC UINT32                                *mShadow;
STATIC UINT64                                mFbBase;
STATIC UINT64                                mFbSize;
STATIC PIXEL7A_FBCON_STATE                   *mConsoleState;
STATIC EFI_EVENT                             mRefreshEvent;
STATIC EFI_EVENT                             mExitBootServicesEvent;

/**
  Return information about a video mode.

  @param[in]  This          The GOP instance.
  @param[in]  ModeNumber    Mode number to query.
  @param[out] SizeOfInfo    Size of the returned information.
  @param[out] Info          Returned (pool allocated) information.

  @retval EFI_SUCCESS            Information returned.
  @retval EFI_INVALID_PARAMETER  Bad parameter or mode number.
  @retval EFI_OUT_OF_RESOURCES   Allocation failure.
**/
STATIC
EFI_STATUS
EFIAPI
SimpleFbQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  if ((This == NULL) || (SizeOfInfo == NULL) || (Info == NULL) ||
      (ModeNumber >= mGopMode.MaxMode))
  {
    return EFI_INVALID_PARAMETER;
  }

  *Info = AllocateCopyPool (sizeof (mModeInfo[ModeNumber]), &mModeInfo[ModeNumber]);
  if (*Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *SizeOfInfo = sizeof (mModeInfo[ModeNumber]);
  return EFI_SUCCESS;
}

/**
  The screen is being drawn on by a GOP client: tell the framebuffer debug
  console (FrameBufferSerialPortLib) to stop drawing over it.
**/
STATIC
VOID
TakeOverScreen (
  VOID
  )
{
  if (mConsoleState != NULL) {
    mConsoleState->Flags |= PIXEL7A_FBCON_FLAG_YIELD;
  }
}

/**
  Copy a rectangle of the shadow buffer (scaled mode coordinates) to the
  screen, scaling it up with nearest neighbour sampling.

  @param[in]  X       Left column (scaled mode).
  @param[in]  Y       Top row (scaled mode).
  @param[in]  Width   Width (scaled mode).
  @param[in]  Height  Height (scaled mode).
**/
STATIC
VOID
UpdateScreenFromShadow (
  IN UINTN  X,
  IN UINTN  Y,
  IN UINTN  Width,
  IN UINTN  Height
  )
{
  UINTN            Row;
  UINTN            Col;
  UINTN            NativeY;
  UINTN            NativeYEnd;
  UINTN            NativeX;
  UINTN            NativeXEnd;
  UINT32           Pixel;
  CONST UINT32     *Src;
  volatile UINT32  *Dst;
  UINTN            VW;
  UINTN            VH;
  UINTN            W;
  UINTN            H;
  UINTN            Ppsl;

  VW   = mModeInfo[MODE_SCALED].HorizontalResolution;
  VH   = mModeInfo[MODE_SCALED].VerticalResolution;
  W    = mModeInfo[MODE_NATIVE].HorizontalResolution;
  H    = mModeInfo[MODE_NATIVE].VerticalResolution;
  Ppsl = mModeInfo[MODE_NATIVE].PixelsPerScanLine;

  if ((X >= VW) || (Y >= VH)) {
    return;
  }

  Width  = MIN (Width, VW - X);
  Height = MIN (Height, VH - Y);

  for (Row = Y; Row < Y + Height; Row++) {
    Src        = mShadow + Row * VW;
    NativeYEnd = (Row + 1) * H / VH;
    for (NativeY = Row * H / VH; NativeY < NativeYEnd; NativeY++) {
      Dst = (volatile UINT32 *)(UINTN)mFbBase + NativeY * Ppsl;
      for (Col = X; Col < X + Width; Col++) {
        Pixel      = Src[Col];
        NativeXEnd = (Col + 1) * W / VW;
        for (NativeX = Col * W / VW; NativeX < NativeXEnd; NativeX++) {
          Dst[NativeX] = Pixel;
        }
      }
    }
  }
}

/**
  Blt a rectangle of pixels on the screen.

  @return  See EFI_GRAPHICS_OUTPUT_PROTOCOL.Blt().
**/
STATIC
EFI_STATUS
EFIAPI
SimpleFbBlt (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN  EFI_GRAPHICS_OUTPUT_BLT_PIXEL      *BltBuffer  OPTIONAL,
  IN  EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN  UINTN                              SourceX,
  IN  UINTN                              SourceY,
  IN  UINTN                              DestinationX,
  IN  UINTN                              DestinationY,
  IN  UINTN                              Width,
  IN  UINTN                              Height,
  IN  UINTN                              Delta         OPTIONAL
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Scaled;

  Scaled = (BOOLEAN)(mGopMode.Mode == MODE_SCALED);
  Status = FrameBufferBlt (
             Scaled ? mShadowConfigure : mBltConfigure,
             BltBuffer,
             BltOperation,
             SourceX,
             SourceY,
             DestinationX,
             DestinationY,
             Width,
             Height,
             Delta
             );
  if (EFI_ERROR (Status) || (BltOperation == EfiBltVideoToBltBuffer)) {
    return Status;
  }

  //
  // GraphicsConsole does not call SetMode() when the current mode already
  // is the one it wants, so the first drawing Blt() is the hand-over point.
  //
  TakeOverScreen ();

  if (Scaled) {
    UpdateScreenFromShadow (DestinationX, DestinationY, Width, Height);
  }

  FrameBufferFlush (FALSE);
  return EFI_SUCCESS;
}

/**
  Set a video mode and clear the screen.

  @param[in]  This        The GOP instance.
  @param[in]  ModeNumber  Mode number.

  @retval EFI_SUCCESS      Mode set.
  @retval EFI_UNSUPPORTED  Bad mode number.
**/
STATIC
EFI_STATUS
EFIAPI
SimpleFbSetMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN  UINT32                        ModeNumber
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Black;

  if (ModeNumber >= mGopMode.MaxMode) {
    return EFI_UNSUPPORTED;
  }

  mGopMode.Mode = ModeNumber;
  mGopMode.Info = &mModeInfo[ModeNumber];
  if (ModeNumber == MODE_NATIVE) {
    mGopMode.FrameBufferBase = mFbBase;
    mGopMode.FrameBufferSize = (UINTN)mFbSize;
  } else {
    //
    // Not valid for PixelBltOnly modes.
    //
    mGopMode.FrameBufferBase = 0;
    mGopMode.FrameBufferSize = 0;
  }

  ZeroMem (&Black, sizeof (Black));
  if (ModeNumber == MODE_SCALED) {
    FrameBufferBlt (mShadowConfigure, &Black, EfiBltVideoFill, 0, 0, 0, 0,
      mModeInfo[MODE_SCALED].HorizontalResolution, mModeInfo[MODE_SCALED].VerticalResolution, 0);
  }

  FrameBufferBlt (mBltConfigure, &Black, EfiBltVideoFill, 0, 0, 0, 0,
    mModeInfo[MODE_NATIVE].HorizontalResolution, mModeInfo[MODE_NATIVE].VerticalResolution, 0);
  TakeOverScreen ();
  FrameBufferFlush (FALSE);
  return EFI_SUCCESS;
}

/**
  Periodic display refresh (optional fallback).

  @param[in]  Event    The timer event.
  @param[in]  Context  Unused.
**/
STATIC
VOID
EFIAPI
SimpleFbRefresh (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FrameBufferFlush (FALSE);
}

/**
  At ExitBootServices(): stop the optional periodic refresh and make sure
  the DECON hardware (TE) trigger is armed, so that an OS driving the GOP
  framebuffer directly (efifb, simplefb) keeps getting its writes onto the
  command-mode panel without any further firmware involvement.

  @param[in]  Event    The event.
  @param[in]  Context  Unused.
**/
STATIC
VOID
EFIAPI
SimpleFbExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mRefreshEvent != NULL) {
    gBS->SetTimer (mRefreshEvent, TimerCancel, 0);
  }

  FrameBufferFlush (FALSE);
}

/**
  Create a FrameBufferBltLib configuration.

  @param[in]  Buffer  Frame buffer.
  @param[in]  Info    Mode information (32 bpp RGB/BGR).

  @return  Configuration, or NULL.
**/
STATIC
FRAME_BUFFER_CONFIGURE *
CreateBltConfigure (
  IN VOID                                  *Buffer,
  IN EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info
  )
{
  RETURN_STATUS           Status;
  UINTN                   Size;
  FRAME_BUFFER_CONFIGURE  *Configure;

  Size   = 0;
  Status = FrameBufferBltConfigure (Buffer, Info, NULL, &Size);
  if (Status != RETURN_BUFFER_TOO_SMALL) {
    return NULL;
  }

  Configure = AllocatePool (Size);
  if (Configure == NULL) {
    return NULL;
  }

  Status = FrameBufferBltConfigure (Buffer, Info, Configure, &Size);
  if (RETURN_ERROR (Status)) {
    FreePool (Configure);
    return NULL;
  }

  return Configure;
}

/**
  Entry point.

  @param[in]  ImageHandle  Image handle.
  @param[in]  SystemTable  System table.

  @retval EFI_SUCCESS      GOP installed.
  @retval EFI_UNSUPPORTED  No usable framebuffer.
  @retval Others           Failure.
**/
EFI_STATUS
EFIAPI
SimpleFbDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                            Status;
  EFI_HOB_GUID_TYPE                     *GuidHob;
  PIXEL7A_FRAMEBUFFER_INFO              *Info;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Native;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Scaled;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  ShadowInfo;
  EFI_HANDLE                            Handle;
  UINT32                                RefreshHz;

  if (!FixedPcdGetBool (PcdFrameBufferEnable)) {
    return EFI_UNSUPPORTED;
  }

  Native = &mModeInfo[MODE_NATIVE];
  Scaled = &mModeInfo[MODE_SCALED];
  ZeroMem (mModeInfo, sizeof (mModeInfo));

  GuidHob = GetFirstGuidHob (&gPixel7aFrameBufferInfoHobGuid);
  if (GuidHob != NULL) {
    Info = GET_GUID_HOB_DATA (GuidHob);
    if (Info->Base == 0) {
      DEBUG ((DEBUG_WARN, "%a: PrePi found no usable framebuffer\n", __func__));
      return EFI_UNSUPPORTED;
    }

    mFbBase                      = Info->Base;
    mFbSize                      = Info->Size;
    Native->HorizontalResolution = Info->Width;
    Native->VerticalResolution   = Info->Height;
    Native->PixelsPerScanLine    = Info->PixelsPerScanLine;
    Native->PixelFormat          = (EFI_GRAPHICS_PIXEL_FORMAT)Info->PixelFormat;
    mConsoleState                = (PIXEL7A_FBCON_STATE *)(UINTN)Info->ConsoleState;
  } else {
    mFbBase                      = FixedPcdGet64 (PcdFrameBufferBase);
    Native->HorizontalResolution = FixedPcdGet32 (PcdFrameBufferWidth);
    Native->VerticalResolution   = FixedPcdGet32 (PcdFrameBufferHeight);
    Native->PixelsPerScanLine    = FixedPcdGet32 (PcdFrameBufferPixelsPerScanLine);
    Native->PixelFormat          = (EFI_GRAPHICS_PIXEL_FORMAT)FixedPcdGet32 (PcdFrameBufferPixelFormat);
    mFbSize                      = (UINT64)Native->PixelsPerScanLine * 4 * Native->VerticalResolution;
  }

  if ((mFbBase == 0) ||
      ((Native->PixelFormat != PixelRedGreenBlueReserved8BitPerColor) &&
       (Native->PixelFormat != PixelBlueGreenRedReserved8BitPerColor)))
  {
    return EFI_UNSUPPORTED;
  }

  mBltConfigure = CreateBltConfigure ((VOID *)(UINTN)mFbBase, Native);
  if (mBltConfigure == NULL) {
    return EFI_UNSUPPORTED;
  }

  mGopMode.MaxMode = 1;

  //
  // Optional scaled, Blt-only mode for a readable firmware console.
  //
  CopyMem (&ShadowInfo, Native, sizeof (ShadowInfo));
  ShadowInfo.HorizontalResolution = FixedPcdGet32 (PcdFrameBufferGopVirtualWidth);
  if ((ShadowInfo.HorizontalResolution != 0) &&
      (ShadowInfo.HorizontalResolution < Native->HorizontalResolution))
  {
    ShadowInfo.VerticalResolution = (UINT32)((UINT64)Native->VerticalResolution *
                                             ShadowInfo.HorizontalResolution /
                                             Native->HorizontalResolution);
    ShadowInfo.PixelsPerScanLine = ShadowInfo.HorizontalResolution;

    mShadow = AllocateZeroPool (
                (UINTN)ShadowInfo.PixelsPerScanLine * ShadowInfo.VerticalResolution * sizeof (UINT32)
                );
    if (mShadow != NULL) {
      mShadowConfigure = CreateBltConfigure (mShadow, &ShadowInfo);
    }

    if (mShadowConfigure != NULL) {
      CopyMem (Scaled, &ShadowInfo, sizeof (*Scaled));
      Scaled->PixelFormat = PixelBltOnly;
      mGopMode.MaxMode    = 2;

      //
      // Make GraphicsConsole and the setup browser pick the scaled mode.
      //
      PcdSet32S (PcdVideoHorizontalResolution, Scaled->HorizontalResolution);
      PcdSet32S (PcdVideoVerticalResolution, Scaled->VerticalResolution);
      PcdSet32S (PcdSetupVideoHorizontalResolution, Scaled->HorizontalResolution);
      PcdSet32S (PcdSetupVideoVerticalResolution, Scaled->VerticalResolution);
    } else if (mShadow != NULL) {
      FreePool (mShadow);
      mShadow = NULL;
    }
  }

  mGopMode.Mode            = MODE_NATIVE;
  mGopMode.Info            = Native;
  mGopMode.SizeOfInfo      = sizeof (*Native);
  mGopMode.FrameBufferBase = mFbBase;
  mGopMode.FrameBufferSize = (UINTN)mFbSize;

  mGop.QueryMode = SimpleFbQueryMode;
  mGop.SetMode   = SimpleFbSetMode;
  mGop.Blt       = SimpleFbBlt;
  mGop.Mode      = &mGopMode;

  CopyGuid (&mDevicePath.Vendor.Guid, &gPixel7aSimpleFbDevicePathGuid);

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mGop,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Arm the display controller's TE-driven refresh now; with it armed, the
  // panel follows the framebuffer by itself.
  //
  if (!FrameBufferFlush (TRUE)) {
    DEBUG ((DEBUG_WARN, "%a: display controller did not latch the update\n", __func__));
  }

  RefreshHz = FixedPcdGet32 (PcdFrameBufferRefreshHz);
  if (RefreshHz != 0) {
    Status = gBS->CreateEvent (
                    EVT_TIMER | EVT_NOTIFY_SIGNAL,
                    TPL_CALLBACK,
                    SimpleFbRefresh,
                    NULL,
                    &mRefreshEvent
                    );
    if (!EFI_ERROR (Status)) {
      gBS->SetTimer (mRefreshEvent, TimerPeriodic, 10000000 / RefreshHz);
    }
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         SimpleFbExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBootServicesEvent
         );

  DEBUG ((
    DEBUG_INFO,
    "%a: GOP %ux%u (ppsl %u, format %u) at 0x%lx, %u mode(s)\n",
    __func__,
    Native->HorizontalResolution,
    Native->VerticalResolution,
    Native->PixelsPerScanLine,
    Native->PixelFormat,
    mFbBase,
    mGopMode.MaxMode
    ));

  return EFI_SUCCESS;
}
