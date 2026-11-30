/** @file
  DtPlatformDtbLoaderLib instance returning the boot loader DTB that PrePi
  published through the gFdtHobGuid HOB.

  The HOB payload is a single UINT64 holding the physical address of PrePi's
  copy of the DTB (EmbeddedPkg / ArmVirtPkg convention).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Guid/FdtHob.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/DtPlatformDtbLoaderLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>

//
// Sanity limit for the size of a DTB. The gs201 DTB handed over by ABL is
// about 0.3 MB; anything above this is treated as a corrupted header.
//
#define DTB_MAX_SIZE  SIZE_16MB

/**
  Return a pool allocated copy of the DTB image that is appropriate for
  booting the current platform via DT.

  @param[out]   Dtb                   Pointer to the DTB copy
  @param[out]   DtbSize               Size of the DTB copy

  @retval       EFI_SUCCESS           Operation completed successfully
  @retval       EFI_INVALID_PARAMETER Dtb or DtbSize is NULL
  @retval       EFI_NOT_FOUND         No suitable DTB image could be located
  @retval       EFI_OUT_OF_RESOURCES  No pool memory available

**/
EFI_STATUS
EFIAPI
DtPlatformLoadDtb (
  OUT   VOID   **Dtb,
  OUT   UINTN  *DtbSize
  )
{
  VOID    *Hob;
  UINT64  FdtAddress;
  VOID    *Fdt;
  UINTN   FdtSize;
  VOID    *Copy;

  if ((Dtb == NULL) || (DtbSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if (Hob == NULL) {
    DEBUG ((DEBUG_WARN, "%a: no FDT HOB\n", __func__));
    return EFI_NOT_FOUND;
  }

  if (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64)) {
    DEBUG ((DEBUG_ERROR, "%a: malformed FDT HOB\n", __func__));
    return EFI_NOT_FOUND;
  }

  FdtAddress = ReadUnaligned64 ((UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((FdtAddress == 0) || (FdtAddress > MAX_ADDRESS)) {
    DEBUG ((DEBUG_ERROR, "%a: invalid DTB address 0x%lx\n", __func__, FdtAddress));
    return EFI_NOT_FOUND;
  }

  Fdt = (VOID *)(UINTN)FdtAddress;
  if (FdtCheckHeader (Fdt) != 0) {
    DEBUG ((DEBUG_ERROR, "%a: no valid DTB at 0x%p\n", __func__, Fdt));
    return EFI_NOT_FOUND;
  }

  FdtSize = FdtTotalSize (Fdt);
  if ((FdtSize == 0) || (FdtSize > DTB_MAX_SIZE)) {
    DEBUG ((DEBUG_ERROR, "%a: implausible DTB size %Lu\n", __func__, (UINT64)FdtSize));
    return EFI_NOT_FOUND;
  }

  Copy = AllocateCopyPool (FdtSize, Fdt);
  if (Copy == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *Dtb     = Copy;
  *DtbSize = FdtSize;
  return EFI_SUCCESS;
}
