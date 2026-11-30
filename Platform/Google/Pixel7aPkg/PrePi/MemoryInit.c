/** @file
  Pixel 7a PrePi: memory HOBs and MMU from the region table.

  Both the resource descriptor HOBs (what the DXE core will treat as memory)
  and the translation table (what the CPU may touch) are generated from the
  same gLayout.Region table built by MemoryLayout.c:

    Class          HOBs                                        MMU
    -------------  ------------------------------------------  ------------
    SystemMemory   SYSTEM_MEMORY (tested)                      WB
    Reusable       SYSTEM_MEMORY + alloc EfiBootServicesData   WB
    Firmware (FD)  SYSTEM_MEMORY + alloc EfiBootServicesData   WB
    Reserved       MEMORY_RESERVED (WB capable)                WB
    FrameBuffer    MEMORY_RESERVED (in DRAM) or MMIO; UC|WC    Normal-NC
    NoMap          none (hole: never described, never mapped)  not mapped
    Device         none                                        Device

  No-map carveouts are deliberately not described at all: describing them as
  reserved memory would make the DXE core apply NX permissions to them
  through the CPU arch protocol, and ArmMmuLib creates a (device) mapping
  when permissions are set on an unmapped range.

  Copyright (c) 2011-2014, ARM Limited. All rights reserved.
  Copyright (c) 2014, Linaro Limited. All rights reserved.
  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "PrePi.h"

#include <Library/ArmMmuLib.h>
#include <Library/PrePiLib.h>

#define SYSTEM_MEMORY_ATTRIBUTES  (                   \
          EFI_RESOURCE_ATTRIBUTE_PRESENT |            \
          EFI_RESOURCE_ATTRIBUTE_INITIALIZED |        \
          EFI_RESOURCE_ATTRIBUTE_TESTED |             \
          EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE |        \
          EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE |  \
          EFI_RESOURCE_ATTRIBUTE_WRITE_THROUGH_CACHEABLE | \
          EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE \
          )

#define RESERVED_MEMORY_ATTRIBUTES  (                 \
          EFI_RESOURCE_ATTRIBUTE_PRESENT |            \
          EFI_RESOURCE_ATTRIBUTE_INITIALIZED |        \
          EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE |        \
          EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE |  \
          EFI_RESOURCE_ATTRIBUTE_WRITE_THROUGH_CACHEABLE | \
          EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE \
          )

#define FRAMEBUFFER_ATTRIBUTES  (                     \
          EFI_RESOURCE_ATTRIBUTE_PRESENT |            \
          EFI_RESOURCE_ATTRIBUTE_INITIALIZED |        \
          EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE |        \
          EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE    \
          )

STATIC CONST CHAR8  *mRegionClassNames[RegionClassMax] = {
  "none",
  "device",
  "system-memory",
  "reusable",
  "reserved",
  "no-map",
  "firmware",
  "framebuffer"
};

STATIC CONST CHAR8  *mRsvKindNames[RsvKindMax] = {
  "reusable",
  "reserved",
  "no-map"
};

/**
  Return a printable name of a region class.

  @param[in]  Class  REGION_CLASS value.

  @return  Static ASCII string.
**/
CONST CHAR8 *
PrePiRegionClassName (
  IN UINT32  Class
  )
{
  if (Class >= RegionClassMax) {
    return "?";
  }

  return mRegionClassNames[Class];
}

/**
  Print the parsed layout and the region table (DEBUG_INFO).
**/
VOID
PrePiDumpLayout (
  VOID
  )
{
  UINTN               Index;
  CONST PREPI_REGION  *Region;

  DEBUG ((DEBUG_INFO, "DTB    0x%010lx-0x%010lx\n", gLayout.DtbRange.Base, gLayout.DtbRange.End));
  DEBUG ((DEBUG_INFO, "FD     0x%010lx-0x%010lx\n", gLayout.Fd.Base, gLayout.Fd.End));
  if (gLayout.Initrd.End != 0) {
    DEBUG ((DEBUG_INFO, "initrd 0x%010lx-0x%010lx\n", gLayout.Initrd.Base, gLayout.Initrd.End));
  }

  for (Index = 0; Index < gLayout.DramCount; Index++) {
    DEBUG ((
      DEBUG_INFO,
      "DRAM   0x%010lx-0x%010lx (%Ld MB)\n",
      gLayout.Dram[Index].Base,
      gLayout.Dram[Index].End,
      RShiftU64 (gLayout.Dram[Index].End - gLayout.Dram[Index].Base, 20)
      ));
  }

  for (Index = 0; Index < gLayout.RsvCount; Index++) {
    DEBUG ((
      DEBUG_INFO,
      "RSV    0x%010lx-0x%010lx %a\n",
      gLayout.Rsv[Index].Base,
      gLayout.Rsv[Index].End,
      mRsvKindNames[gLayout.Rsv[Index].Kind]
      ));
  }

  if (gLayout.RsvSkipped != 0) {
    DEBUG ((
      DEBUG_WARN,
      "RSV    %u reserved-memory entries without (usable) reg skipped\n",
      gLayout.RsvSkipped
      ));
  }

  if (gLayout.FbRange.End != 0) {
    DEBUG ((
      DEBUG_INFO,
      "FB     0x%010lx-0x%010lx %ux%u ppsl %u fmt %u (%a)\n",
      gLayout.FbRange.Base,
      gLayout.FbRange.End,
      gLayout.FbWidth,
      gLayout.FbHeight,
      gLayout.FbPixelsPerScanLine,
      gLayout.FbPixelFormat,
      gLayout.FbSource ? "DT" : "PCD"
      ));
  } else {
    DEBUG ((DEBUG_INFO, "FB     none\n"));
  }

  if (gLayout.FbRejected != NULL) {
    DEBUG ((
      DEBUG_WARN,
      "FB     0x%010lx-0x%010lx NOT USED: %a\n",
      gLayout.FbRejectedRange.Base,
      gLayout.FbRejectedRange.End,
      gLayout.FbRejected
      ));
  }

  if (gLayout.FbDtSkipped != 0) {
    DEBUG ((DEBUG_WARN, "FB     %u unusable simple-framebuffer node(s) skipped\n", gLayout.FbDtSkipped));
  }

  DEBUG ((DEBUG_INFO, "Memory regions:\n"));
  for (Index = 0; Index < gLayout.RegionCount; Index++) {
    Region = &gLayout.Region[Index];
    DEBUG ((
      DEBUG_INFO,
      "  0x%010lx-0x%010lx %-13a%a%a\n",
      Region->Base,
      Region->End,
      PrePiRegionClassName (Region->Class),
      (Region->Flags & REGION_FLAG_DRAM) ? " dram" : "",
      (Region->Flags & REGION_FLAG_AVOID) ? " avoid" : ""
      ));
  }

  DEBUG ((
    DEBUG_INFO,
    "UEFI   0x%010lx-0x%010lx (permanent memory, stacks, HOBs)\n",
    gLayout.UefiBase,
    gLayout.UefiBase + gLayout.UefiSize
    ));
}

/**
  Build the resource descriptor / memory allocation HOBs from the region
  table and enable the MMU with a translation table built from the same
  table.
**/
VOID
PrePiInitMemory (
  VOID
  )
{
  UINTN                         Index;
  UINTN                         Count;
  UINT64                        Length;
  CONST PREPI_REGION            *Region;
  ARM_MEMORY_REGION_DESCRIPTOR  *Table;
  EFI_STATUS                    Status;

  //
  // Resource descriptors and allocations.
  //
  for (Index = 0; Index < gLayout.RegionCount; Index++) {
    Region = &gLayout.Region[Index];
    Length = Region->End - Region->Base;

    switch (Region->Class) {
      case RegionSystemMemory:
        BuildResourceDescriptorHob (
          EFI_RESOURCE_SYSTEM_MEMORY,
          SYSTEM_MEMORY_ATTRIBUTES,
          Region->Base,
          Length
          );
        break;

      case RegionReusable:
      case RegionFirmware:
        BuildResourceDescriptorHob (
          EFI_RESOURCE_SYSTEM_MEMORY,
          SYSTEM_MEMORY_ATTRIBUTES,
          Region->Base,
          Length
          );
        BuildMemoryAllocationHob (Region->Base, Length, EfiBootServicesData);
        break;

      case RegionReserved:
        BuildResourceDescriptorHob (
          EFI_RESOURCE_MEMORY_RESERVED,
          RESERVED_MEMORY_ATTRIBUTES,
          Region->Base,
          Length
          );
        break;

      case RegionFrameBuffer:
        BuildResourceDescriptorHob (
          ((Region->Flags & REGION_FLAG_DRAM) != 0) ?
          EFI_RESOURCE_MEMORY_RESERVED : EFI_RESOURCE_MEMORY_MAPPED_IO,
          FRAMEBUFFER_ATTRIBUTES,
          Region->Base,
          Length
          );
        break;

      default:
        break;
    }
  }

  //
  // Translation table.
  //
  Table = AllocatePool (sizeof (ARM_MEMORY_REGION_DESCRIPTOR) * (gLayout.RegionCount + 1));
  if (Table == NULL) {
    PrePiFatal ("PrePi: out of memory for the MMU table\n");
  }

  Count = 0;
  for (Index = 0; Index < gLayout.RegionCount; Index++) {
    Region = &gLayout.Region[Index];
    switch (Region->Class) {
      case RegionSystemMemory:
      case RegionReusable:
      case RegionFirmware:
      case RegionReserved:
        Table[Count].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
        break;
      case RegionFrameBuffer:
        Table[Count].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED;
        break;
      case RegionDevice:
        Table[Count].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
        break;
      default:
        continue;
    }

    Table[Count].PhysicalBase = Region->Base;
    Table[Count].VirtualBase  = Region->Base;
    Table[Count].Length       = Region->End - Region->Base;
    Count++;
  }

  ZeroMem (&Table[Count], sizeof (Table[Count]));

  Status = ArmConfigureMmu (Table, NULL, NULL);
  if (EFI_ERROR (Status)) {
    PrePiFatal ("PrePi: failed to enable the MMU\n");
  }

  DEBUG ((DEBUG_INFO, "MMU enabled with %u mapped regions\n", Count));
}
