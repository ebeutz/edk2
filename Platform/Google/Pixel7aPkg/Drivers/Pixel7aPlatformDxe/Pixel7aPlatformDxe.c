/** @file
  Google Pixel 7a platform glue.

  1. Publishes EFI_RT_PROPERTIES_TABLE so the OS knows which runtime services
     work after ExitBootServices (the PMIC RTC cannot be set at runtime,
     there are no wakeup timers and no capsule support).

  2. Makes UEFI variables persistent. The phone has no firmware-owned
     non-volatile store that UEFI can write (the bootloader owns the UFS
     boot LUNs and there is no SPI NOR), so variables are kept in memory
     (PcdEmuVariableNvModeEnable) and mirrored to a "\NvVars" file on a FAT
     file system using OvmfPkg's NvVarsFileLib:
       - the first file system that already holds \NvVars is loaded and
         becomes the backing store;
       - otherwise, when a boot option is about to start (ReadyToBoot), the
         first file system with an \EFI directory is chosen, internal
         (non-removable) media first, and a new \NvVars is written there;
       - every successful SetVariable() during boot services schedules a
         (debounced) rewrite of the file.
     Variables loaded this way are visible to the boot manager for boot
     option processing, but not to drivers that read their settings before
     the file system appears (e.g. the DT/ACPI choice of DtPlatformDxe).
     Changes made by an OS at runtime are not persisted.

  3. In USB device mode builds (PcdUsbMassStorageBootOption), registers a
     boot manager entry for UsbMassStorageApp, flagged as an application so
     that BDS never boots it automatically.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Guid/RtPropertiesTable.h>
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/NvVarsFileLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

//
// Debounce for rewriting \NvVars after a variable change, in 100 ns units.
//
#define NV_VARS_SAVE_DELAY  (500 * 10 * 1000)

STATIC EFI_SET_VARIABLE  mOriginalSetVariable;
STATIC EFI_EVENT         mSaveTimer;

STATIC VOID              *mFsRegistration;
STATIC BOOLEAN           mNvVarsConnected;
STATIC BOOLEAN           mSetVariableHooked;

//
// Runtime services that keep working after ExitBootServices.
//
STATIC EFI_RT_PROPERTIES_TABLE  mRtProperties = {
  EFI_RT_PROPERTIES_TABLE_VERSION,
  sizeof (EFI_RT_PROPERTIES_TABLE),
  EFI_RT_SUPPORTED_GET_TIME |
  EFI_RT_SUPPORTED_GET_VARIABLE |
  EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME |
  EFI_RT_SUPPORTED_SET_VARIABLE |
  EFI_RT_SUPPORTED_QUERY_VARIABLE_INFO |
  EFI_RT_SUPPORTED_SET_VIRTUAL_ADDRESS_MAP |
  EFI_RT_SUPPORTED_CONVERT_POINTER |
  EFI_RT_SUPPORTED_GET_NEXT_HIGH_MONOTONIC_COUNT |
  EFI_RT_SUPPORTED_RESET_SYSTEM
};

/**
  Install EFI_RT_PROPERTIES_TABLE.
**/
STATIC
VOID
InstallRtPropertiesTable (
  VOID
  )
{
  EFI_RT_PROPERTIES_TABLE  *Table;
  EFI_STATUS               Status;

  //
  // Configuration tables must live in memory the OS keeps.
  //
  Table = AllocateRuntimeCopyPool (sizeof (mRtProperties), &mRtProperties);
  if (Table == NULL) {
    DEBUG ((DEBUG_ERROR, "%a: out of memory\n", __func__));
    return;
  }

  Status = gBS->InstallConfigurationTable (&gEfiRtPropertiesTableGuid, Table);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: %r\n", __func__, Status));
    FreePool (Table);
  }
}

/**
  Point gRT->SetVariable at Function and fix up the table CRC.

  @param[in]  Function  New SetVariable implementation.
**/
STATIC
VOID
SetRuntimeSetVariable (
  IN EFI_SET_VARIABLE  Function
  )
{
  EFI_TPL  OldTpl;

  OldTpl             = gBS->RaiseTPL (TPL_HIGH_LEVEL);
  gRT->SetVariable   = Function;
  gRT->Hdr.CRC32     = 0;
  gBS->CalculateCrc32 ((UINT8 *)&gRT->Hdr, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
  gBS->RestoreTPL (OldTpl);
}

/**
  SetVariable() wrapper active during boot services: forwards the call and,
  on success, schedules a rewrite of \NvVars.
**/
STATIC
EFI_STATUS
EFIAPI
PlatformSetVariable (
  IN  CHAR16    *VariableName,
  IN  EFI_GUID  *VendorGuid,
  IN  UINT32    Attributes,
  IN  UINTN     DataSize,
  IN  VOID      *Data
  )
{
  EFI_STATUS  Status;

  Status = mOriginalSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
  if (!EFI_ERROR (Status) && mNvVarsConnected) {
    //
    // Deletions pass Attributes == 0, so don't filter on the NV bit;
    // NvVarsFileLib only serializes non-volatile variables anyway.
    //
    gBS->SetTimer (mSaveTimer, TimerRelative, NV_VARS_SAVE_DELAY);
  }

  return Status;
}

/**
  Timer callback: rewrite \NvVars.
**/
STATIC
VOID
EFIAPI
OnSaveTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  Status = UpdateNvVarsOnFileSystem ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: saving \\NvVars failed: %r\n", __func__, Status));
  }
}

/**
  Check whether the root of a file system contains Name.

  @param[in]  Fs    File system.
  @param[in]  Name  File or directory name in the root.

  @retval TRUE  Name exists.
**/
STATIC
BOOLEAN
RootHasEntry (
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs,
  IN CHAR16                           *Name
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_FILE_PROTOCOL  *File;
  EFI_STATUS         Status;

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Status = Root->Open (Root, &File, Name, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    File->Close (File);
  }

  Root->Close (Root);
  return (BOOLEAN) !EFI_ERROR (Status);
}

/**
  Make the file system on Handle the variable backing store.

  @param[in]  Handle  Handle carrying EFI_SIMPLE_FILE_SYSTEM_PROTOCOL.

  @retval EFI_SUCCESS  Variables were loaded (if present) and saved there.
**/
STATIC
EFI_STATUS
ConnectNvVars (
  IN EFI_HANDLE  Handle
  )
{
  EFI_STATUS  Status;

  Status = ConnectNvVarsToFileSystem (Handle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: %p: %r\n", __func__, Handle, Status));
    return Status;
  }

  //
  // From now on OnFileSystem() ignores new file systems.
  //
  mNvVarsConnected = TRUE;
  DEBUG ((DEBUG_INFO, "%a: UEFI variables are persisted to \\NvVars on %p\n", __func__, Handle));
  return EFI_SUCCESS;
}

/**
  New file system: adopt it at once if it already has \NvVars.
**/
STATIC
VOID
EFIAPI
OnFileSystem (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                       Handle;
  UINTN                            Size;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_STATUS                       Status;

  while (!mNvVarsConnected) {
    Size   = sizeof (Handle);
    Status = gBS->LocateHandle (ByRegisterNotify, NULL, mFsRegistration, &Size, &Handle);
    if (EFI_ERROR (Status)) {
      return;
    }

    Status = gBS->HandleProtocol (Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (!EFI_ERROR (Status) && RootHasEntry (Fs, L"NvVars")) {
      ConnectNvVars (Handle);
    }
  }
}

/**
  ReadyToBoot: if no \NvVars was found, start one on the best file system
  that looks like an ESP; otherwise flush pending changes.
**/
STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  UINTN                            Pass;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_BLOCK_IO_PROTOCOL            *BlockIo;
  BOOLEAN                          Removable;
  EFI_STATUS                       Status;

  if (mNvVarsConnected) {
    gBS->SetTimer (mSaveTimer, TimerCancel, 0);
    OnSaveTimer (NULL, NULL);
    return;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "%a: no file system, UEFI variables are not persisted\n", __func__));
    return;
  }

  //
  // Pass 0: internal media, pass 1: removable media.
  //
  for (Pass = 0; Pass < 2 && !mNvVarsConnected; Pass++) {
    for (Index = 0; Index < Count && !mNvVarsConnected; Index++) {
      Removable = TRUE;
      Status    = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
      if (!EFI_ERROR (Status)) {
        Removable = BlockIo->Media->RemovableMedia;
      }

      if (Removable != (Pass == 1)) {
        continue;
      }

      Status = gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
      if (EFI_ERROR (Status) || !RootHasEntry (Fs, L"EFI")) {
        continue;
      }

      ConnectNvVars (Handles[Index]);
    }
  }

  FreePool (Handles);
  if (!mNvVarsConnected) {
    DEBUG ((DEBUG_INFO, "%a: no FAT volume with \\EFI, UEFI variables are not persisted\n", __func__));
  }
}

/**
  ExitBootServices: file I/O is no longer possible; restore the original
  SetVariable() so runtime callers never reach boot-services code.
**/
STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mSetVariableHooked) {
    SetRuntimeSetVariable (mOriginalSetVariable);
    mSetVariableHooked = FALSE;
  }

  gBS->SetTimer (mSaveTimer, TimerCancel, 0);
}

/**
  Set up \NvVars persistence.
**/
STATIC
VOID
InitNvVarsPersistence (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Event;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnSaveTimer, NULL, &mSaveTimer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: %r\n", __func__, Status));
    return;
  }

  EfiCreateProtocolNotifyEvent (
                           &gEfiSimpleFileSystemProtocolGuid,
                           TPL_CALLBACK,
                           OnFileSystem,
                           NULL,
                           &mFsRegistration
                           );

  EfiCreateEventReadyToBootEx (TPL_CALLBACK, OnReadyToBoot, NULL, &Event);
  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         OnExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &Event
         );

  mOriginalSetVariable = gRT->SetVariable;
  SetRuntimeSetVariable (PlatformSetVariable);
  mSetVariableHooked = TRUE;
}

//
// FILE_GUID of Application/UsbMassStorageApp/UsbMassStorageApp.inf.
//
STATIC CONST EFI_GUID  mUsbMassStorageAppFile = {
  0xbfaa6f08, 0xb98d, 0x429c, { 0xbc, 0x8e, 0xd8, 0xfc, 0x14, 0x1a, 0x4f, 0x15 }
};

/**
  Add a boot manager entry for UsbMassStorageApp (in the same FV as this
  driver) unless an identical one exists.

  @param[in]  ImageHandle  This driver's image handle.
**/
STATIC
VOID
RegisterUsbMassStorageBootOption (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_LOADED_IMAGE_PROTOCOL          *LoadedImage;
  EFI_DEVICE_PATH_PROTOCOL           *DevicePath;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  FileNode;
  EFI_BOOT_MANAGER_LOAD_OPTION       Option;
  EFI_BOOT_MANAGER_LOAD_OPTION       *Options;
  UINTN                              Count;
  EFI_STATUS                         Status;

  if (!FixedPcdGetBool (PcdUsbMassStorageBootOption)) {
    return;
  }

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status)) {
    return;
  }

  EfiInitializeFwVolDevicepathNode (&FileNode, &mUsbMassStorageAppFile);
  DevicePath = AppendDevicePathNode (
                 DevicePathFromHandle (LoadedImage->DeviceHandle),
                 (EFI_DEVICE_PATH_PROTOCOL *)&FileNode
                 );
  if (DevicePath == NULL) {
    return;
  }

  Status = EfiBootManagerInitializeLoadOption (
             &Option,
             LoadOptionNumberUnassigned,
             LoadOptionTypeBoot,
             LOAD_OPTION_ACTIVE | LOAD_OPTION_CATEGORY_APP,
             L"USB Mass Storage (share UFS with a PC)",
             DevicePath,
             NULL,
             0
             );
  FreePool (DevicePath);
  if (EFI_ERROR (Status)) {
    return;
  }

  Options = EfiBootManagerGetLoadOptions (&Count, LoadOptionTypeBoot);
  if (EfiBootManagerFindLoadOption (&Option, Options, Count) < 0) {
    Status = EfiBootManagerAddLoadOptionVariable (&Option, MAX_UINTN);
    DEBUG ((DEBUG_INFO, "%a: registered USB mass storage boot entry: %r\n", __func__, Status));
  }

  EfiBootManagerFreeLoadOptions (Options, Count);
  EfiBootManagerFreeLoadOption (&Option);
}

/**
  Entry point.

  @param[in]  ImageHandle  Image handle.
  @param[in]  SystemTable  System table.

  @retval EFI_SUCCESS  Always (errors are logged).
**/
EFI_STATUS
EFIAPI
Pixel7aPlatformDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  InstallRtPropertiesTable ();
  InitNvVarsPersistence ();
  RegisterUsbMassStorageBootOption (ImageHandle);
  return EFI_SUCCESS;
}
