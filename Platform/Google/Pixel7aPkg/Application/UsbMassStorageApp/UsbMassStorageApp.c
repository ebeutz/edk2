/** @file
  Expose the UFS logical units of a Google Pixel 7a to a host PC as a USB
  mass storage device (Bulk-Only Transport, SCSI transparent command set)
  through EFI_USBFN_IO_PROTOCOL.

  Usage: UsbMassStorageApp [-ro] [-rw-all] [-lun <n>]...

    -ro       expose every LUN read-only
    -rw-all   also expose the protected (boot firmware / device data) LUNs
              read-write, and lift the per-range protection of the GPT and
              device-unique partitions on the data LUN
    -lun <n>  expose only UFS LUN <n> (repeatable)

  Any key (power = Enter, volume keys, Esc) ends the session.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>

#include "UmsInternal.h"

//
// USB IDs used when the USB function driver has none of its own: the Linux
// "File-backed Storage Gadget" IDs, which host OSes bind to their generic
// mass storage class driver.
//
#define UMS_DEFAULT_VID  0x0525
#define UMS_DEFAULT_PID  0xA4A5

#define UMS_UI_PERIOD          (250 * 10000)  // 250 ms in 100 ns units
#define UMS_UI_TICKS_PER_SEC   4
#define UMS_EXIT_GRACE_TICKS   (5 * UMS_UI_TICKS_PER_SEC)
#define UMS_UI_MAX_COLUMNS     100
#define UMS_SCRATCH_SIZE       SIZE_64KB      // GPT header + entry array

typedef struct {
  BOOLEAN    ReadOnlyAll;
  BOOLEAN    ReadWriteAll;
  BOOLEAN    LunFilter;
  BOOLEAN    LunSelected[128];
} UMS_OPTIONS;

typedef struct {
  UMS_DEVICE    Dev;
  UMS_LUN       Luns[UMS_MAX_LUNS];
  VOID          *RawBuf[4];       ///< As returned by AllocateTransferBuffer
  BOOLEAN       Started;
  UINTN         Columns;
  UINTN         Rows;
  UINT64        LastRead;
  UINT64        LastWritten;
  UINT64        ReadRate;
  UINT64        WriteRate;
} UMS_APP;

STATIC UMS_APP  mApp;

/**
  Print one status line at Row, padded to the screen width.
**/
STATIC
VOID
UiLine (
  IN UINTN        Row,
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Ascii[UMS_UI_MAX_COLUMNS + 1];
  CHAR16   Line[UMS_UI_MAX_COLUMNS + 1];
  VA_LIST  Marker;
  UINTN    Width;
  UINTN    Index;

  if (Row >= mApp.Rows) {
    return;
  }

  Width = MIN (mApp.Columns - 1, UMS_UI_MAX_COLUMNS);

  VA_START (Marker, Format);
  AsciiVSPrint (Ascii, sizeof (Ascii), Format, Marker);
  VA_END (Marker);

  for (Index = 0; (Index < Width) && (Ascii[Index] != '\0'); Index++) {
    Line[Index] = (CHAR16)Ascii[Index];
  }

  for ( ; Index < Width; Index++) {
    Line[Index] = L' ';
  }

  Line[Index] = L'\0';
  gST->ConOut->SetCursorPosition (gST->ConOut, 0, Row);
  gST->ConOut->OutputString (gST->ConOut, Line);
}

/**
  Human-readable size ("238.2 GiB").
**/
STATIC
VOID
FormatSize (
  IN  UINT64  Bytes,
  OUT CHAR8   *Buffer,
  IN  UINTN   BufferSize
  )
{
  STATIC CONST CHAR8  *Units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
  UINTN               Unit;
  UINT64              Scaled;

  Unit   = 0;
  Scaled = MultU64x32 (Bytes, 10);
  while ((Scaled >= 10240) && (Unit + 1 < ARRAY_SIZE (Units))) {
    Scaled = RShiftU64 (Scaled, 10);
    Unit++;
  }

  AsciiSPrint (
    Buffer,
    BufferSize,
    "%lu.%lu %a",
    DivU64x32 (Scaled, 10),
    ModU64x32 (Scaled, 10),
    Units[Unit]
    );
}

STATIC
CONST CHAR8 *
SpeedName (
  IN EFI_USB_BUS_SPEED  Speed
  )
{
  switch (Speed) {
    case UsbBusSpeedLow:   return "low speed";
    case UsbBusSpeedFull:  return "full speed";
    case UsbBusSpeedHigh:  return "high speed";
    case UsbBusSpeedSuper: return "super speed";
    default:               return "speed unknown";
  }
}

STATIC
CONST CHAR8 *
ClassName (
  IN UMS_LUN_CLASS  Class
  )
{
  switch (Class) {
    case UmsLunClassData:       return "data";
    case UmsLunClassBoot:       return "boot firmware";
    case UmsLunClassDeviceData: return "device data";
    default:                    return "unknown";
  }
}

STATIC
VOID
UiDraw (
  IN BOOLEAN  Exiting
  )
{
  UMS_DEVICE  *Dev;
  UMS_LUN     *Lun;
  UINTN       Index;
  UINTN       Row;
  UINT64      Read;
  UINT64      Written;
  CHAR8       Size[24];
  CHAR8       Total1[24];
  CHAR8       Total2[24];
  CHAR8       Rate1[24];
  CHAR8       Rate2[24];

  Dev = &mApp.Dev;
  Row = 0;

  UiLine (Row++, "Pixel 7a USB mass storage (UFS)");
  UiLine (
    Row++,
    "USB: %a, %a%a, %u bus resets, %u BOT resets",
    Dev->Attached ? "connected" : "waiting for host",
    SpeedName (Dev->Speed),
    Dev->Suspended ? ", suspended" : "",
    Dev->BusResets,
    Dev->BotResets
    );
  UiLine (Row++, "");
  UiLine (Row++, "BOT UFS  Size          Mode  Kind           Partitions");

  Read    = 0;
  Written = 0;
  for (Index = 0; Index < Dev->LunCount; Index++) {
    Lun = &Dev->Luns[Index];
    FormatSize (MultU64x32 (Lun->BlockIo->Media->LastBlock + 1, Lun->BlockIo->Media->BlockSize), Size, sizeof (Size));
    UiLine (
      Row++,
      " %-2u %-3u %-13a %-5a %-14a %a%a",
      Index,
      Lun->UfsLun,
      Size,
      Lun->ReadOnly ? "RO" : "RW",
      ClassName (Lun->Class),
      Lun->Ejected ? "[ejected] " : "",
      Lun->Summary
      );
    if (!Lun->ReadOnly && (Lun->ProtectedCount != 0)) {
      UiLine (Row++, "                partial RO: %a", Lun->ProtectedNames);
    }

    Read    += Lun->BytesRead;
    Written += Lun->BytesWritten;
  }

  UiLine (Row++, "");
  FormatSize (Read, Total1, sizeof (Total1));
  FormatSize (mApp.ReadRate, Rate1, sizeof (Rate1));
  FormatSize (Written, Total2, sizeof (Total2));
  FormatSize (mApp.WriteRate, Rate2, sizeof (Rate2));
  UiLine (Row++, "Read    %-14a %a/s", Total1, Rate1);
  UiLine (Row++, "Written %-14a %a/s", Total2, Rate2);
  UiLine (
    Row++,
    "Commands %lu, last %a (LUN %u), USB errors %u",
    Dev->Commands,
    (Dev->Commands != 0) ? UmsScsiOpName (Dev->LastOpcode) : "-",
    Dev->Lun,
    Dev->Errors
    );
  UiLine (Row++, "");
  if (Exiting) {
    UiLine (Row++, "Exiting: finishing the current command...");
  } else {
    UiLine (Row++, "Eject/unmount on the PC first, then press any key to exit.");
  }
}

/**
  Update transfer rates; called every UI tick.
**/
STATIC
VOID
UiTick (
  VOID
  )
{
  UINTN   Index;
  UINT64  Read;
  UINT64  Written;

  Read    = 0;
  Written = 0;
  for (Index = 0; Index < mApp.Dev.LunCount; Index++) {
    Read    += mApp.Dev.Luns[Index].BytesRead;
    Written += mApp.Dev.Luns[Index].BytesWritten;
  }

  mApp.ReadRate    = (Read - mApp.LastRead) * UMS_UI_TICKS_PER_SEC;
  mApp.WriteRate   = (Written - mApp.LastWritten) * UMS_UI_TICKS_PER_SEC;
  mApp.LastRead    = Read;
  mApp.LastWritten = Written;
}

STATIC
VOID
PrintUsage (
  VOID
  )
{
  Print (L"Usage: UsbMassStorageApp [-ro] [-rw-all] [-lun <n>]...\n");
  Print (L"  -ro       expose every LUN read-only\n");
  Print (L"  -rw-all   make everything writable, incl. boot LUNs, GPT, efs, persist (DANGEROUS)\n");
  Print (L"  -lun <n>  expose only UFS LUN <n> (repeatable)\n");
}

/**
  Parse the load options (the Shell passes the whole command line, a boot
  option its optional data, which may be binary and is then ignored).
**/
STATIC
EFI_STATUS
ParseOptions (
  IN  EFI_HANDLE   ImageHandle,
  OUT UMS_OPTIONS  *Options
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  CHAR16                     *Line;
  UINTN                      Length;
  UINTN                      Index;
  CHAR16                     *Token;
  CHAR16                     *Next;
  BOOLEAN                    First;
  BOOLEAN                    ExpectLun;
  UINTN                      Value;
  CHAR16                     *Digit;

  ZeroMem (Options, sizeof (*Options));

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status) || (LoadedImage->LoadOptions == NULL) || (LoadedImage->LoadOptionsSize < sizeof (CHAR16))) {
    return EFI_SUCCESS;
  }

  Length = LoadedImage->LoadOptionsSize / sizeof (CHAR16);
  Line   = AllocateZeroPool ((Length + 1) * sizeof (CHAR16));
  if (Line == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (Line, LoadedImage->LoadOptions, Length * sizeof (CHAR16));
  for (Index = 0; Index < Length && Line[Index] != L'\0'; Index++) {
    if ((Line[Index] == L'\t') || (Line[Index] == L'\r') || (Line[Index] == L'\n')) {
      Line[Index] = L' ';
    } else if ((Line[Index] < 0x20) || (Line[Index] > 0x7E)) {
      //
      // Not a command line (binary boot option data): ignore it.
      //
      FreePool (Line);
      return EFI_SUCCESS;
    }
  }

  Status    = EFI_SUCCESS;
  First     = TRUE;
  ExpectLun = FALSE;
  Token     = Line;
  while (*Token != L'\0') {
    while (*Token == L' ') {
      Token++;
    }

    if (*Token == L'\0') {
      break;
    }

    for (Next = Token; (*Next != L'\0') && (*Next != L' '); Next++) {
    }

    if (*Next != L'\0') {
      *Next++ = L'\0';
    }

    if (ExpectLun) {
      ExpectLun = FALSE;
      Value     = 0;
      for (Digit = Token; *Digit != L'\0'; Digit++) {
        if ((*Digit < L'0') || (*Digit > L'9') || (Value > 127)) {
          break;
        }

        Value = Value * 10 + (*Digit - L'0');
      }

      if ((*Digit != L'\0') || (Digit == Token) || (Value > 127)) {
        Print (L"Invalid LUN number '%s'\n", Token);
        Status = EFI_INVALID_PARAMETER;
        break;
      }

      Options->LunFilter          = TRUE;
      Options->LunSelected[Value] = TRUE;
    } else if (StrCmp (Token, L"-ro") == 0) {
      Options->ReadOnlyAll = TRUE;
    } else if (StrCmp (Token, L"-rw-all") == 0) {
      Options->ReadWriteAll = TRUE;
    } else if (StrCmp (Token, L"-lun") == 0) {
      ExpectLun = TRUE;
    } else if ((StrCmp (Token, L"-h") == 0) || (StrCmp (Token, L"-?") == 0) || (StrCmp (Token, L"--help") == 0)) {
      Status = EFI_ABORTED;
      break;
    } else if (!(First && (Token[0] != L'-'))) {
      //
      // The first token is the program name when started from the Shell.
      //
      Print (L"Unknown option '%s'\n", Token);
      Status = EFI_INVALID_PARAMETER;
      break;
    }

    First = FALSE;
    Token = Next;
  }

  if (!EFI_ERROR (Status) && ExpectLun) {
    Print (L"-lun needs a LUN number\n");
    Status = EFI_INVALID_PARAMETER;
  }

  FreePool (Line);
  return Status;
}

/**
  Connect every controller, so the UFS stack has produced its LUNs even
  when the application was started straight from the boot menu.
**/
STATIC
VOID
ConnectAll (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;

  Status = gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
  }

  FreePool (Handles);
}

/**
  If DevicePath is a whole UFS logical unit (not a well-known LUN), return
  its LUN number.
**/
STATIC
BOOLEAN
GetUfsLun (
  IN  EFI_DEVICE_PATH_PROTOCOL  *DevicePath,
  OUT UINT8                     *UfsLun
  )
{
  UFS_DEVICE_PATH  *Ufs;

  Ufs = NULL;
  while (!IsDevicePathEnd (DevicePath)) {
    if ((DevicePathType (DevicePath) == MESSAGING_DEVICE_PATH) &&
        (DevicePathSubType (DevicePath) == MSG_UFS_DP) &&
        (DevicePathNodeLength (DevicePath) >= sizeof (UFS_DEVICE_PATH)))
    {
      Ufs = (UFS_DEVICE_PATH *)DevicePath;
    } else if (Ufs != NULL) {
      //
      // Something below the UFS node (e.g. a partition): not the LUN itself.
      //
      return FALSE;
    }

    DevicePath = NextDevicePathNode (DevicePath);
  }

  if ((Ufs == NULL) || ((Ufs->Lun & BIT7) != 0)) {
    //
    // Well-known LUNs (REPORT LUNS, UFS DEVICE, BOOT, RPMB) have bit 7 set.
    // The BOOT W-LUN aliases the active boot LU: never expose it.
    //
    return FALSE;
  }

  *UfsLun = Ufs->Lun;
  return TRUE;
}

/**
  Find the UFS LUNs, take them from the UEFI drivers, classify them and
  fill mApp.Luns.
**/
STATIC
EFI_STATUS
SetupLuns (
  IN EFI_HANDLE         ImageHandle,
  IN CONST UMS_OPTIONS  *Options
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count;
  UINTN                  Index;
  UINTN                  Other;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINT8                  UfsLun;
  UMS_LUN                Swap;
  UMS_LUN                *Lun;
  VOID                   *Scratch;

  ConnectAll ();

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return EFI_NOT_FOUND;
  }

  Scratch = AllocateAlignedPages (EFI_SIZE_TO_PAGES (UMS_SCRATCH_SIZE), UMS_BUFFER_ALIGN);
  if (Scratch == NULL) {
    FreePool (Handles);
    return EFI_OUT_OF_RESOURCES;
  }

  mApp.Dev.LunCount = 0;
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status) || BlockIo->Media->LogicalPartition || !BlockIo->Media->MediaPresent) {
      continue;
    }

    if (!GetUfsLun (DevicePathFromHandle (Handles[Index]), &UfsLun)) {
      continue;
    }

    if (Options->LunFilter && !Options->LunSelected[UfsLun]) {
      continue;
    }

    if ((BlockIo->Media->BlockSize == 0) || ((UMS_MAX_DATA_BUFFER % BlockIo->Media->BlockSize) != 0) ||
        (BlockIo->Media->IoAlign > UMS_BUFFER_ALIGN))
    {
      Print (L"UFS LUN %u: unsupported block size/alignment, skipped\n", UfsLun);
      continue;
    }

    if (mApp.Dev.LunCount == UMS_MAX_LUNS) {
      Print (L"More than %u UFS LUNs, ignoring LUN %u\n", UMS_MAX_LUNS, UfsLun);
      continue;
    }

    Lun          = &mApp.Luns[mApp.Dev.LunCount++];
    Lun->Handle  = Handles[Index];
    Lun->BlockIo = BlockIo;
    Lun->UfsLun  = UfsLun;
  }

  FreePool (Handles);

  if (mApp.Dev.LunCount == 0) {
    FreeAlignedPages (Scratch, EFI_SIZE_TO_PAGES (UMS_SCRATCH_SIZE));
    return EFI_NOT_FOUND;
  }

  //
  // Order by UFS LUN number.
  //
  for (Index = 0; Index < mApp.Dev.LunCount; Index++) {
    for (Other = Index + 1; Other < mApp.Dev.LunCount; Other++) {
      if (mApp.Luns[Other].UfsLun < mApp.Luns[Index].UfsLun) {
        Swap                = mApp.Luns[Index];
        mApp.Luns[Index]    = mApp.Luns[Other];
        mApp.Luns[Other]    = Swap;
      }
    }
  }

  for (Index = 0; Index < mApp.Dev.LunCount; Index++) {
    Lun = &mApp.Luns[Index];

    //
    // Detach DiskIo/PartitionDxe/file systems so UEFI keeps no stale cache
    // of what the host changes, and keep them off while the LUN is
    // exported: exclusive open (UEFI spec EFI_OPEN_PROTOCOL_EXCLUSIVE).
    //
    gBS->DisconnectController (Lun->Handle, NULL, NULL);
    Status = gBS->OpenProtocol (
                    Lun->Handle,
                    &gEfiBlockIoProtocolGuid,
                    (VOID **)&BlockIo,
                    ImageHandle,
                    NULL,
                    EFI_OPEN_PROTOCOL_EXCLUSIVE
                    );
    Lun->Exclusive = (BOOLEAN)!EFI_ERROR (Status);
    if (Lun->Exclusive) {
      Lun->BlockIo = BlockIo;
    }

    UmsClassifyLun (Lun->BlockIo, Scratch, UMS_SCRATCH_SIZE, Lun);

    if (Options->ReadOnlyAll || Lun->BlockIo->Media->ReadOnly) {
      Lun->ReadOnly = TRUE;
    } else if (Options->ReadWriteAll) {
      Lun->ReadOnly       = FALSE;
      Lun->ProtectedCount = 0;          // no partial protection either
    } else {
      Lun->ReadOnly = UmsLunClassIsProtected (Lun->Class);
    }

    if (!Lun->Exclusive && !Lun->ReadOnly) {
      //
      // A UEFI file system still has it open: writing behind its back
      // could corrupt it when it flushes later.
      //
      Print (L"UFS LUN %u: in use by UEFI (%r), exposing it read-only\n", Lun->UfsLun, Status);
      Lun->ReadOnly = TRUE;
    }
  }

  FreeAlignedPages (Scratch, EFI_SIZE_TO_PAGES (UMS_SCRATCH_SIZE));
  return EFI_SUCCESS;
}

STATIC
VOID
ReleaseLuns (
  IN EFI_HANDLE  ImageHandle
  )
{
  UINTN    Index;
  UMS_LUN  *Lun;

  for (Index = 0; Index < mApp.Dev.LunCount; Index++) {
    Lun = &mApp.Luns[Index];
    if (!Lun->ReadOnly) {
      Lun->BlockIo->FlushBlocks (Lun->BlockIo);
    }

    if (Lun->Exclusive) {
      gBS->CloseProtocol (Lun->Handle, &gEfiBlockIoProtocolGuid, ImageHandle, NULL);
      Lun->Exclusive = FALSE;
    }

    //
    // Re-bind DiskIo/PartitionDxe/file systems: they re-read the GPT and
    // file systems as the host left them.
    //
    gBS->ConnectController (Lun->Handle, NULL, NULL, TRUE);
  }
}

/**
  Allocate a transfer buffer of Size bytes aligned to UMS_BUFFER_ALIGN.
**/
STATIC
UINT8 *
AllocateAligned (
  IN EFI_USBFN_IO_PROTOCOL  *UsbFn,
  IN UINTN                  Size,
  IN UINTN                  Slot
  )
{
  EFI_STATUS  Status;
  VOID        *Raw;

  Status = UsbFn->AllocateTransferBuffer (UsbFn, Size + UMS_BUFFER_ALIGN, &Raw);
  if (EFI_ERROR (Status) || (Raw == NULL)) {
    return NULL;
  }

  mApp.RawBuf[Slot] = Raw;
  return (UINT8 *)ALIGN_POINTER (Raw, UMS_BUFFER_ALIGN);
}

STATIC
VOID
FreeBuffers (
  IN EFI_USBFN_IO_PROTOCOL  *UsbFn
  )
{
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (mApp.RawBuf); Index++) {
    if (mApp.RawBuf[Index] != NULL) {
      UsbFn->FreeTransferBuffer (UsbFn, mApp.RawBuf[Index]);
      mApp.RawBuf[Index] = NULL;
    }
  }
}

STATIC
EFI_STATUS
AllocateBuffers (
  IN EFI_USBFN_IO_PROTOCOL  *UsbFn
  )
{
  EFI_STATUS  Status;
  UINTN       MaxTransfer;
  UINTN       Size;

  Status = UsbFn->GetMaxTransferSize (UsbFn, &MaxTransfer);
  if (EFI_ERROR (Status) || (MaxTransfer == 0)) {
    MaxTransfer = SIZE_64KB;
  }

  Size = MIN (MaxTransfer, UMS_MAX_DATA_BUFFER);
  Size = Size & ~((UINTN)SIZE_4KB - 1);       // multiple of 512 and 4096
  if (Size < SIZE_4KB) {
    Print (L"USB function max transfer size %u is too small\n", MaxTransfer);
    return EFI_UNSUPPORTED;
  }

  mApp.Dev.DataBufSize = Size;
  mApp.Dev.DataBuf[0]  = AllocateAligned (UsbFn, Size, 0);
  mApp.Dev.DataBuf[1]  = AllocateAligned (UsbFn, Size, 1);
  mApp.Dev.CmdBuf      = AllocateAligned (UsbFn, UMS_CMD_BUFFER_SIZE, 2);
  mApp.Dev.Ep0Buf      = AllocateAligned (UsbFn, UMS_EP0_BUFFER_SIZE, 3);
  if ((mApp.Dev.DataBuf[0] == NULL) || (mApp.Dev.DataBuf[1] == NULL) ||
      (mApp.Dev.CmdBuf == NULL) || (mApp.Dev.Ep0Buf == NULL))
  {
    FreeBuffers (UsbFn);
    return EFI_OUT_OF_RESOURCES;
  }

  return EFI_SUCCESS;
}

/**
  Main loop: poll the USB function, refresh the screen, watch for a key.
**/
STATIC
VOID
RunSession (
  IN EFI_EVENT  Timer
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        Exiting;
  UINTN          Grace;

  Exiting = FALSE;
  Grace   = 0;
  UiDraw (FALSE);

  for ( ; ; ) {
    UmsPoll (&mApp.Dev);

    if (gBS->CheckEvent (Timer) != EFI_SUCCESS) {
      continue;
    }

    UiTick ();
    if (!Exiting && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      Exiting = TRUE;
    }

    if (Exiting) {
      //
      // Leave between commands, or after a grace period if the host is
      // in the middle of one (it then times out and resets).
      //
      if (UmsIsIdle (&mApp.Dev) || (++Grace > UMS_EXIT_GRACE_TICKS)) {
        break;
      }
    }

    UiDraw (Exiting);
  }
}

EFI_STATUS
EFIAPI
UsbMassStorageAppEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS             Status;
  UMS_OPTIONS            Options;
  EFI_USBFN_IO_PROTOCOL  *UsbFn;
  UINT16                 Vid;
  UINT16                 Pid;
  BOOLEAN                Zlt;
  EFI_EVENT              Timer;
  UINTN                  Index;

  ZeroMem (&mApp, sizeof (mApp));

  Status = ParseOptions (ImageHandle, &Options);
  if (EFI_ERROR (Status)) {
    PrintUsage ();
    return (Status == EFI_ABORTED) ? EFI_SUCCESS : Status;
  }

  Status = gBS->LocateProtocol (&gEfiUsbFunctionIoProtocolGuid, NULL, (VOID **)&UsbFn);
  if (EFI_ERROR (Status)) {
    Print (L"No USB function controller (EFI_USBFN_IO_PROTOCOL): %r\n", Status);
    return Status;
  }

  mApp.Dev.UsbFn           = UsbFn;
  mApp.Dev.Luns            = mApp.Luns;
  mApp.Dev.Ep0ZlpForNoData = TRUE;

  Status = SetupLuns (ImageHandle, &Options);
  if (EFI_ERROR (Status)) {
    Print (L"No UFS logical units found%s: %r\n", Options.LunFilter ? L" (check -lun)" : L"", Status);
    ReleaseLuns (ImageHandle);
    return EFI_NOT_FOUND;
  }

  //
  // No automatic zero-length packets on bulk IN: BOT ends short data
  // stages with a halt, not a ZLP. Only allowed before StartController.
  //
  Zlt = FALSE;
  UsbFn->SetEndpointPolicy (
           UsbFn,
           UMS_BULK_EP,
           EfiUsbEndpointDirectionDeviceTx,
           EfiUsbPolicyZeroLengthTermination,
           sizeof (Zlt),
           &Zlt
           );

  Status = UsbFn->StartController (UsbFn);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    Print (L"StartController: %r\n", Status);
    goto Cleanup;
  }

  mApp.Started = TRUE;

  Status = AllocateBuffers (UsbFn);
  if (EFI_ERROR (Status)) {
    Print (L"Cannot allocate USB transfer buffers: %r\n", Status);
    goto Cleanup;
  }

  if (EFI_ERROR (UsbFn->GetVendorIdProductId (UsbFn, &Vid, &Pid)) || (Vid == 0)) {
    Vid = UMS_DEFAULT_VID;
    Pid = UMS_DEFAULT_PID;
  }

  Status = UmsConfigure (&mApp.Dev, Vid, Pid);
  if (EFI_ERROR (Status)) {
    Print (L"ConfigureEnableEndpoints: %r\n", Status);
    goto Cleanup;
  }

  //
  // A boot option runs under the 5-minute BDS watchdog.
  //
  gBS->SetWatchdogTimer (0, 0, 0, NULL);

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  gBS->SetTimer (Timer, TimerPeriodic, UMS_UI_PERIOD);

  if (EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut, gST->ConOut->Mode->Mode, &mApp.Columns, &mApp.Rows))) {
    mApp.Columns = 80;
    mApp.Rows    = 25;
  }

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  gST->ConOut->ClearScreen (gST->ConOut);

  RunSession (Timer);

  gBS->CloseEvent (Timer);
  gST->ConOut->ClearScreen (gST->ConOut);
  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
  Status = EFI_SUCCESS;

Cleanup:
  UmsAbortAll (&mApp.Dev);
  if (mApp.Started) {
    UsbFn->StopController (UsbFn);
  }

  FreeBuffers (UsbFn);
  ReleaseLuns (ImageHandle);

  for (Index = 0; Index < mApp.Dev.LunCount; Index++) {
    Print (
      L"UFS LUN %u: %lu bytes read, %lu bytes written\n",
      mApp.Luns[Index].UfsLun,
      mApp.Luns[Index].BytesRead,
      mApp.Luns[Index].BytesWritten
      );
  }

  return Status;
}
