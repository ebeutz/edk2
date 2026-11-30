/** @file
  Pixel 7a platform DXE driver.

  Installs gEdkiiPlatformHasDeviceTreeGuid (NULL interface): FdtClientDxe
  then exposes the DTB copied by PrePi (gFdtHobGuid) to the OS as the
  EFI_DTB_TABLE_GUID configuration table.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Guid/PlatformHasDeviceTree.h>

#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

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
  EFI_STATUS  Status;

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gEdkiiPlatformHasDeviceTreeGuid,
                  EFI_NATIVE_INTERFACE,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: failed to declare DT support: %r\n", __func__, Status));
  }

  return EFI_SUCCESS;
}
