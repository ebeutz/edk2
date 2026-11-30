/** @file
  Pixel 7a relocatable PrePi: shared definitions.

  Copyright (c) 2011-2023, Arm Limited. All rights reserved.
  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef PIXEL7A_PREPI_H_
#define PIXEL7A_PREPI_H_

#include <PiPei.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

//
// Capacity of the parsed tables. Exceeding them is treated as fatal, since
// silently dropping a carveout could expose secure memory.
//
#define MAX_DRAM_RANGES      32
#define MAX_RESERVED_RANGES  256
#define MAX_LAYOUT_POINTS    (2 * (MAX_DRAM_RANGES + MAX_RESERVED_RANGES + 8))
#define MAX_LAYOUT_REGIONS   MAX_LAYOUT_POINTS

//
// Kinds of reserved ranges, in increasing order of precedence.
//
typedef enum {
  RsvKindReusable = 0,     // /reserved-memory child with "reusable"
  RsvKindReserved,         // /memreserve/ or /reserved-memory child (mapped)
  RsvKindNoMap,            // /reserved-memory child with "no-map"
  RsvKindMax
} RSV_KIND;

typedef struct {
  UINT64    Base;
  UINT64    End;           // exclusive
  UINT32    Kind;          // RSV_KIND for reserved ranges
  UINT32    Reserved;
} PREPI_RANGE;

//
// Classes of the final, non-overlapping region table, in increasing order of
// precedence.
//
typedef enum {
  RegionNone = 0,          // not described, not mapped
  RegionDevice,            // peripheral window, mapped Device-nGnRE
  RegionSystemMemory,      // free DRAM
  RegionReusable,          // DRAM, reusable carveout (boot services data)
  RegionReserved,          // DRAM, reserved but mapped (EfiReservedMemoryType)
  RegionNoMap,             // must never be mapped or described as memory
  RegionFirmware,          // the running FD image
  RegionFrameBuffer,       // boot framebuffer, mapped non-cacheable
  RegionClassMax
} REGION_CLASS;

#define REGION_FLAG_DRAM   BIT0   // inside a /memory range
#define REGION_FLAG_AVOID  BIT1   // DTB / initrd: not for the UEFI region

typedef struct {
  UINT64    Base;
  UINT64    End;           // exclusive
  UINT32    Class;         // REGION_CLASS
  UINT32    Flags;         // REGION_FLAG_*
} PREPI_REGION;

typedef struct {
  //
  // Inputs gathered from the DT and the boot environment.
  //
  VOID                    *Fdt;
  PREPI_RANGE             Dram[MAX_DRAM_RANGES];
  UINTN                   DramCount;
  PREPI_RANGE             Rsv[MAX_RESERVED_RANGES];
  UINTN                   RsvCount;
  UINTN                   RsvSkipped;          // malformed / dynamic entries
  PREPI_RANGE             Fd;
  PREPI_RANGE             DtbRange;
  PREPI_RANGE             Initrd;              // End == 0 if none
  PREPI_RANGE             FbRange;             // End == 0 if no framebuffer
  PREPI_RANGE             Window;              // peripheral MMIO window

  //
  // Framebuffer geometry (valid if FbRange.End != 0).
  //
  UINT64                  FbBase;
  UINT32                  FbWidth;
  UINT32                  FbHeight;
  UINT32                  FbPixelsPerScanLine;
  UINT32                  FbPixelFormat;
  UINT32                  FbSource;
  UINTN                   FbDtSkipped;         // unusable simple-framebuffer nodes
  CONST CHAR8             *FbRejected;         // why no framebuffer is used
  PREPI_RANGE             FbRejectedRange;

  //
  // Results.
  //
  PREPI_REGION            Region[MAX_LAYOUT_REGIONS];
  UINTN                   RegionCount;
  UINT64                  UefiBase;
  UINT64                  UefiSize;
} PREPI_MEMORY_LAYOUT;

extern PREPI_MEMORY_LAYOUT  gLayout;

//
// Provided by AutoGen (SEC modules run their library constructors by hand)
// and by PrePiHobLib respectively.
//
VOID
EFIAPI
ProcessLibraryConstructorList (
  VOID
  );

VOID
BuildMemoryTypeInformationHob (
  VOID
  );

/**
  Early discovery, called from assembly with a temporary stack, MMU off.

  Validates the DTB, parses DRAM, carveouts and the framebuffer, builds the
  region table and chooses the UEFI permanent memory region.

  @param[in]  Fdt        DTB address passed by the boot loader in x0.
  @param[in]  ImageBase  Runtime base address of the FD image.

  @return  Base of the UEFI region (PcdSystemMemoryUefiRegionSize bytes).
           Does not return on failure.
**/
UINTN
EFIAPI
PrePiDiscoverMemory (
  IN VOID   *Fdt,
  IN UINTN  ImageBase
  );

/**
  Print a fatal message on the debug console and halt.

  @param[in]  Message  ASCII message.
**/
VOID
EFIAPI
PrePiFatal (
  IN CONST CHAR8  *Message
  );

/**
  Print the parsed layout and the region table (DEBUG_INFO).
**/
VOID
PrePiDumpLayout (
  VOID
  );

/**
  Build the resource descriptor / memory allocation HOBs from the region
  table and enable the MMU with a translation table built from the same
  table.
**/
VOID
PrePiInitMemory (
  VOID
  );

/**
  Return a printable name of a region class.

  @param[in]  Class  REGION_CLASS value.

  @return  Static ASCII string.
**/
CONST CHAR8 *
PrePiRegionClassName (
  IN UINT32  Class
  );

#endif // PIXEL7A_PREPI_H_
