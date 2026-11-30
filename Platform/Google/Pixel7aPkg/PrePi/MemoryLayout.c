/** @file
  Pixel 7a PrePi: physical memory layout discovery.

  Runs with the MMU and D-cache off, on a temporary stack, before any HOB
  exists, so it must not print or allocate. Everything it learns is kept in
  gLayout and printed later by PrePiDumpLayout().

  Inputs:
    - every /memory node (device_type = "memory") and every reg tuple in it,
      honouring the root #address-cells / #size-cells;
    - the /memreserve/ block;
    - every /reserved-memory child with a reg property, honouring the
      node's own #address-cells / #size-cells and "ranges";
    - the running FD image, the DTB and the initrd (/chosen);
    - the boot framebuffer (DT simple-framebuffer node, or PCDs);
    - the peripheral MMIO window (PCDs).

  These are folded into one table of non-overlapping regions, each with a
  single class, using the precedence
    FrameBuffer > Firmware > NoMap > Reserved > Reusable > SystemMemory
                > Device > None
  The HOBs and the MMU map are both derived from this table (MemoryInit.c),
  so they cannot disagree.

  Conservative rules:
    - DRAM ranges are shrunk to page boundaries, carveouts are grown to page
      boundaries.
    - Reserved-memory entries are honoured even when "status" says disabled.
    - A no-map entry that cannot be parsed, or running out of table space,
      is fatal: mapping memory that hides a secure carveout would fault.
    - Other malformed entries are counted and skipped.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "PrePi.h"

#include <Library/CacheMaintenanceLib.h>
#include <Library/Dwc3QuiesceLib.h>
#include <Library/ExynosWdtLib.h>
#include <Library/FdtLib.h>
#include <Protocol/GraphicsOutput.h>

//
// Highest physical address we are prepared to describe (52-bit PA).
//
#define PREPI_MAX_PHYS_ADDRESS  BIT52

PREPI_MEMORY_LAYOUT  gLayout;

STATIC UINT64  mPoints[MAX_LAYOUT_POINTS];

/**
  Read a 1 or 2 cell big-endian value.

  @param[in]  Cells  Pointer to the cells (4-byte aligned in a valid FDT).
  @param[in]  Count  Number of cells (0, 1 or 2).
  @param[out] Value  Decoded value.

  @retval TRUE   Decoded.
  @retval FALSE  Unsupported cell count.
**/
STATIC
BOOLEAN
ReadCells (
  IN  CONST UINT32  *Cells,
  IN  INT32         Count,
  OUT UINT64        *Value
  )
{
  INT32  Index;

  if ((Count < 0) || (Count > 2)) {
    return FALSE;
  }

  *Value = 0;
  for (Index = 0; Index < Count; Index++) {
    *Value = LShiftU64 (*Value, 32) | Fdt32ToCpu (Cells[Index]);
  }

  return TRUE;
}

/**
  Append a range to a table.

  @param[in]      Base      Base address.
  @param[in]      Size      Size in bytes (0 = ignore).
  @param[in]      Kind      Kind stored with the range.
  @param[in]      Grow      TRUE: round outwards to pages (carveouts);
                            FALSE: round inwards (usable memory).
  @param[in,out]  Table     Range table.
  @param[in,out]  Count     Number of entries in the table.
  @param[in]      Capacity  Capacity of the table.

  @retval TRUE   Added (or nothing to add).
  @retval FALSE  Table full.
**/
STATIC
BOOLEAN
AddRange (
  IN     UINT64       Base,
  IN     UINT64       Size,
  IN     UINT32       Kind,
  IN     BOOLEAN      Grow,
  IN OUT PREPI_RANGE  *Table,
  IN OUT UINTN        *Count,
  IN     UINTN        Capacity
  )
{
  UINT64  End;

  if ((Size == 0) || (Base >= PREPI_MAX_PHYS_ADDRESS)) {
    return TRUE;
  }

  End = Base + Size;
  if ((End < Base) || (End > PREPI_MAX_PHYS_ADDRESS)) {
    End = PREPI_MAX_PHYS_ADDRESS;
  }

  if (Grow) {
    Base = Base & ~(UINT64)EFI_PAGE_MASK;
    End  = ALIGN_VALUE (End, EFI_PAGE_SIZE);
  } else {
    Base = ALIGN_VALUE (Base, EFI_PAGE_SIZE);
    End  = End & ~(UINT64)EFI_PAGE_MASK;
  }

  if (End <= Base) {
    return TRUE;
  }

  if (*Count >= Capacity) {
    return FALSE;
  }

  Table[*Count].Base     = Base;
  Table[*Count].End      = End;
  Table[*Count].Kind     = Kind;
  Table[*Count].Reserved = 0;
  (*Count)++;
  return TRUE;
}

/**
  Set a fixed range (FD, DTB, ...), rounding outwards to pages.

  @param[out] Range  Range to set.
  @param[in]  Base   Base address.
  @param[in]  Size   Size in bytes.
**/
STATIC
VOID
SetRange (
  OUT PREPI_RANGE  *Range,
  IN  UINT64       Base,
  IN  UINT64       Size
  )
{
  UINTN  Count;

  Count = 0;
  ZeroMem (Range, sizeof (*Range));
  AddRange (Base, Size, 0, TRUE, Range, &Count, 1);
}

/**
  Check whether a node is disabled.

  @param[in] Fdt   Device tree.
  @param[in] Node  Node offset.

  @retval TRUE  The node has status = "disabled" (or "fail...").
**/
STATIC
BOOLEAN
IsNodeDisabled (
  IN CONST VOID  *Fdt,
  IN INT32       Node
  )
{
  CONST CHAR8  *Status;
  INT32        Len;

  Status = FdtGetProp (Fdt, Node, "status", &Len);
  if ((Status == NULL) || (Len <= 0)) {
    return FALSE;
  }

  return (AsciiStrnCmp (Status, "okay", Len) != 0) &&
         (AsciiStrnCmp (Status, "ok", Len) != 0);
}

/**
  Parse all /memory nodes.

  @param[in] Fdt  Device tree.
**/
STATIC
VOID
ParseMemoryNodes (
  IN CONST VOID  *Fdt
  )
{
  INT32         Node;
  INT32         AddressCells;
  INT32         SizeCells;
  INT32         Len;
  INT32         TupleCells;
  INT32         Offset;
  CONST UINT32  *Reg;
  CONST CHAR8   *Type;
  CONST CHAR8   *Name;
  UINT64        Base;
  UINT64        Size;

  AddressCells = FdtAddressCells (Fdt, 0);
  SizeCells    = FdtSizeCells (Fdt, 0);
  if ((AddressCells < 1) || (AddressCells > 2) || (SizeCells < 1) || (SizeCells > 2)) {
    PrePiFatal ("PrePi: unsupported root #address-cells/#size-cells\n");
  }

  TupleCells = AddressCells + SizeCells;

  FdtForEachSubnode (Node, Fdt, 0) {
    Type = FdtGetProp (Fdt, Node, "device_type", &Len);
    if (Type != NULL) {
      if ((Len < 7) || (AsciiStrnCmp (Type, "memory", 7) != 0)) {
        continue;
      }
    } else {
      //
      // Tolerate a missing device_type on a node called memory@...
      //
      Name = FdtGetName (Fdt, Node, &Len);
      if ((Name == NULL) || (Len < 6) || (AsciiStrnCmp (Name, "memory", 6) != 0) ||
          ((Len > 6) && (Name[6] != '@')))
      {
        continue;
      }
    }

    if (IsNodeDisabled (Fdt, Node)) {
      continue;
    }

    Reg = FdtGetProp (Fdt, Node, "reg", &Len);
    if ((Reg == NULL) || (Len <= 0)) {
      continue;
    }

    for (Offset = 0;
         (Offset + TupleCells) * (INT32)sizeof (UINT32) <= Len;
         Offset += TupleCells)
    {
      ReadCells (Reg + Offset, AddressCells, &Base);
      ReadCells (Reg + Offset + AddressCells, SizeCells, &Size);
      if (!AddRange (
             Base,
             Size,
             0,
             FALSE,
             gLayout.Dram,
             &gLayout.DramCount,
             MAX_DRAM_RANGES
             ))
      {
        PrePiFatal ("PrePi: too many DRAM ranges\n");
      }
    }
  }
}

/**
  Record one carveout.

  @param[in] Base  Base address.
  @param[in] Size  Size.
  @param[in] Kind  RSV_KIND.
**/
STATIC
VOID
AddCarveout (
  IN UINT64  Base,
  IN UINT64  Size,
  IN UINT32  Kind
  )
{
  if (!AddRange (
         Base,
         Size,
         Kind,
         TRUE,
         gLayout.Rsv,
         &gLayout.RsvCount,
         MAX_RESERVED_RANGES
         ))
  {
    PrePiFatal ("PrePi: too many reserved memory ranges\n");
  }
}

/**
  Parse the /memreserve/ block.

  @param[in] Fdt  Device tree.
**/
STATIC
VOID
ParseMemReserve (
  IN CONST VOID  *Fdt
  )
{
  INTN    Count;
  INTN    Index;
  UINT64  Base;
  UINT64  Size;

  Count = FdtGetNumberOfReserveMapEntries (Fdt);
  for (Index = 0; Index < Count; Index++) {
    if (FdtGetReserveMapEntry (Fdt, Index, &Base, &Size) == 0) {
      AddCarveout (Base, Size, RsvKindReserved);
    }
  }
}

/**
  Translate a /reserved-memory child address through the parent's "ranges".

  @param[in]  Ranges        "ranges" property (NULL or empty = identity).
  @param[in]  RangesLen     Length of the property in bytes.
  @param[in]  ChildCells    #address-cells of /reserved-memory.
  @param[in]  ParentCells   #address-cells of the root.
  @param[in]  SizeCells     #size-cells of /reserved-memory.
  @param[in]  Address       Child address.
  @param[out] Translated    Parent (CPU physical) address.

  @retval TRUE   Translated.
  @retval FALSE  No matching range.
**/
STATIC
BOOLEAN
TranslateAddress (
  IN  CONST UINT32  *Ranges,
  IN  INT32         RangesLen,
  IN  INT32         ChildCells,
  IN  INT32         ParentCells,
  IN  INT32         SizeCells,
  IN  UINT64        Address,
  OUT UINT64        *Translated
  )
{
  INT32   Tuple;
  INT32   Offset;
  UINT64  ChildBase;
  UINT64  ParentBase;
  UINT64  Length;

  if ((Ranges == NULL) || (RangesLen <= 0)) {
    *Translated = Address;
    return TRUE;
  }

  Tuple = ChildCells + ParentCells + SizeCells;
  for (Offset = 0;
       (Offset + Tuple) * (INT32)sizeof (UINT32) <= RangesLen;
       Offset += Tuple)
  {
    ReadCells (Ranges + Offset, ChildCells, &ChildBase);
    ReadCells (Ranges + Offset + ChildCells, ParentCells, &ParentBase);
    ReadCells (Ranges + Offset + ChildCells + ParentCells, SizeCells, &Length);
    if ((Address >= ChildBase) && (Address - ChildBase < Length)) {
      *Translated = ParentBase + (Address - ChildBase);
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Read a mandatory single-cell property of a node.

  @param[in]  Fdt    Device tree.
  @param[in]  Node   Node offset.
  @param[in]  Name   Property name.
  @param[out] Value  Value.

  @retval TRUE  Present and exactly one cell long.
**/
STATIC
BOOLEAN
GetCellProp (
  IN  CONST VOID   *Fdt,
  IN  INT32        Node,
  IN  CONST CHAR8  *Name,
  OUT INT32        *Value
  )
{
  CONST UINT32  *Prop;
  INT32         Len;

  Prop = FdtGetProp (Fdt, Node, Name, &Len);
  if ((Prop == NULL) || (Len != sizeof (UINT32))) {
    return FALSE;
  }

  *Value = (INT32)Fdt32ToCpu (Prop[0]);
  return TRUE;
}

/**
  Parse every /reserved-memory child that has a reg property.

  Like Linux (__reserved_mem_check_root()), /reserved-memory must carry its
  own #address-cells and #size-cells, equal to the root ones; anything else
  is fatal, because the children's reg tuples (and thus the location of
  no-map carveouts) could not be decoded reliably. A no-map child whose reg
  is empty, not a whole number of tuples, or has a zero size is fatal too.
  Mapped/reusable children that are malformed are counted and skipped.

  @param[in] Fdt  Device tree.
**/
STATIC
VOID
ParseReservedMemory (
  IN CONST VOID  *Fdt
  )
{
  INT32         Parent;
  INT32         Node;
  INT32         AddressCells;
  INT32         SizeCells;
  INT32         RootAddressCells;
  INT32         RootSizeCells;
  INT32         Len;
  INT32         RangesLen;
  INT32         TupleBytes;
  INT32         Offset;
  CONST UINT32  *Reg;
  CONST UINT32  *Ranges;
  UINT32        Kind;
  UINT64        Base;
  UINT64        Size;

  Parent = FdtPathOffset (Fdt, "/reserved-memory");
  if (Parent < 0) {
    return;
  }

  RootAddressCells = FdtAddressCells (Fdt, 0);
  RootSizeCells    = FdtSizeCells (Fdt, 0);
  if (!GetCellProp (Fdt, Parent, "#address-cells", &AddressCells) ||
      !GetCellProp (Fdt, Parent, "#size-cells", &SizeCells))
  {
    PrePiFatal ("PrePi: /reserved-memory lacks #address-cells/#size-cells, cannot locate carveouts\n");
  }

  if ((AddressCells != RootAddressCells) || (SizeCells != RootSizeCells) ||
      (AddressCells < 1) || (AddressCells > 2) || (SizeCells < 1) || (SizeCells > 2))
  {
    PrePiFatal ("PrePi: /reserved-memory #address-cells/#size-cells differ from the root, cannot locate carveouts\n");
  }

  Ranges = FdtGetProp (Fdt, Parent, "ranges", &RangesLen);
  if (Ranges == NULL) {
    //
    // Linux requires an (empty) ranges property; treat its absence as the
    // identity mapping it stands for and remember the anomaly.
    //
    RangesLen = 0;
    gLayout.RsvSkipped++;
  }

  TupleBytes = (AddressCells + SizeCells) * (INT32)sizeof (UINT32);

  FdtForEachSubnode (Node, Fdt, Parent) {
    if (FdtGetProp (Fdt, Node, "no-map", &Len) != NULL) {
      Kind = RsvKindNoMap;
    } else if ((FdtGetProp (Fdt, Node, "reusable", &Len) != NULL) &&
               FixedPcdGetBool (PcdReusableAsBootServicesData))
    {
      Kind = RsvKindReusable;
    } else {
      Kind = RsvKindReserved;
    }

    Reg = FdtGetProp (Fdt, Node, "reg", &Len);
    if (Reg == NULL) {
      //
      // Dynamically placed pool (size / alloc-ranges): the OS allocates it,
      // nothing for firmware to avoid.
      //
      gLayout.RsvSkipped++;
      continue;
    }

    if ((Len <= 0) || ((Len % TupleBytes) != 0)) {
      if (Kind == RsvKindNoMap) {
        PrePiFatal ("PrePi: malformed reg in a no-map reserved-memory node\n");
      }

      //
      // Use the complete tuples, remember that something was off.
      //
      gLayout.RsvSkipped++;
    }

    for (Offset = 0; Offset + TupleBytes <= Len; Offset += TupleBytes) {
      ReadCells (Reg + Offset / sizeof (UINT32), AddressCells, &Base);
      ReadCells (Reg + Offset / sizeof (UINT32) + AddressCells, SizeCells, &Size);
      if (Size == 0) {
        if (Kind == RsvKindNoMap) {
          PrePiFatal ("PrePi: zero-sized range in a no-map reserved-memory node\n");
        }

        gLayout.RsvSkipped++;
        continue;
      }

      if (!TranslateAddress (Ranges, RangesLen, AddressCells, RootAddressCells, SizeCells, Base, &Base)) {
        //
        // No translation applies. Reserve the untranslated range as well as
        // we can and keep going.
        //
        gLayout.RsvSkipped++;
      }

      AddCarveout (Base, Size, Kind);
    }
  }
}

/**
  Read a 32 or 64-bit integer property.

  @param[in]  Fdt    Device tree.
  @param[in]  Node   Node offset.
  @param[in]  Name   Property name.
  @param[out] Value  Value.

  @retval TRUE  Found and decoded.
**/
STATIC
BOOLEAN
GetIntProp (
  IN  CONST VOID   *Fdt,
  IN  INT32        Node,
  IN  CONST CHAR8  *Name,
  OUT UINT64       *Value
  )
{
  CONST UINT32  *Prop;
  INT32         Len;

  Prop = FdtGetProp (Fdt, Node, Name, &Len);
  if ((Prop == NULL) || ((Len != 4) && (Len != 8))) {
    return FALSE;
  }

  return ReadCells (Prop, Len / 4, Value);
}

/**
  Parse /chosen linux,initrd-start / linux,initrd-end.

  @param[in] Fdt  Device tree.
**/
STATIC
VOID
ParseInitrd (
  IN CONST VOID  *Fdt
  )
{
  INT32   Node;
  UINT64  Start;
  UINT64  End;

  Node = FdtPathOffset (Fdt, "/chosen");
  if (Node < 0) {
    return;
  }

  if (GetIntProp (Fdt, Node, "linux,initrd-start", &Start) &&
      GetIntProp (Fdt, Node, "linux,initrd-end", &End) &&
      (End > Start))
  {
    SetRange (&gLayout.Initrd, Start, End - Start);
  }
}

/**
  Read the first reg tuple of a node using its parent's cell sizes.

  @param[in]  Fdt   Device tree.
  @param[in]  Node  Node offset.
  @param[out] Base  Base address.
  @param[out] Size  Size.

  @retval TRUE  Decoded.
**/
STATIC
BOOLEAN
GetFirstReg (
  IN  CONST VOID  *Fdt,
  IN  INT32       Node,
  OUT UINT64      *Base,
  OUT UINT64      *Size
  )
{
  INT32         Parent;
  INT32         AddressCells;
  INT32         SizeCells;
  INT32         Len;
  CONST UINT32  *Reg;

  Parent = FdtParentOffset (Fdt, Node);
  if (Parent < 0) {
    return FALSE;
  }

  AddressCells = FdtAddressCells (Fdt, Parent);
  SizeCells    = FdtSizeCells (Fdt, Parent);
  Reg          = FdtGetProp (Fdt, Node, "reg", &Len);
  if ((Reg == NULL) || (AddressCells < 1) || (SizeCells < 0) ||
      (Len < (AddressCells + SizeCells) * (INT32)sizeof (UINT32)))
  {
    return FALSE;
  }

  return ReadCells (Reg, AddressCells, Base) &&
         ReadCells (Reg + AddressCells, SizeCells, Size);
}

/**
  Look for a usable DT simple-framebuffer node.

  @param[in]  Fdt   Device tree.
  @param[out] Size  Size of the framebuffer memory (from reg).

  All enabled simple-framebuffer nodes are tried in order; nodes that cannot
  be used (no address, unsupported format, inconsistent geometry) are
  counted in gLayout.FbDtSkipped and skipped.

  @retval TRUE   Found a usable node; gLayout.Fb* filled in.
  @retval FALSE  No usable node.
**/
STATIC
BOOLEAN
FindDtFrameBuffer (
  IN  CONST VOID  *Fdt,
  OUT UINT64      *Size
  )
{
  INT32         Node;
  INT32         Len;
  INT32         Target;
  CONST UINT32  *Phandle;
  CONST CHAR8   *Format;
  UINT64        Base;
  UINT64        Width;
  UINT64        Height;
  UINT64        Stride;

  for (Node = FdtNodeOffsetByCompatible (Fdt, -1, "simple-framebuffer");
       Node >= 0;
       Node = FdtNodeOffsetByCompatible (Fdt, Node, "simple-framebuffer"))
  {
    if (IsNodeDisabled (Fdt, Node)) {
      continue;
    }

    if (!GetFirstReg (Fdt, Node, &Base, Size)) {
      Phandle = FdtGetProp (Fdt, Node, "memory-region", &Len);
      if ((Phandle == NULL) || (Len < 4)) {
        gLayout.FbDtSkipped++;
        continue;
      }

      Target = FdtNodeOffsetByPhandle (Fdt, Fdt32ToCpu (Phandle[0]));
      if ((Target < 0) || !GetFirstReg (Fdt, Target, &Base, Size)) {
        gLayout.FbDtSkipped++;
        continue;
      }
    }

    Format = FdtGetProp (Fdt, Node, "format", &Len);
    if (!GetIntProp (Fdt, Node, "width", &Width) ||
        !GetIntProp (Fdt, Node, "height", &Height) ||
        !GetIntProp (Fdt, Node, "stride", &Stride) ||
        (Format == NULL) || (Len <= 0))
    {
      gLayout.FbDtSkipped++;
      continue;
    }

    if ((AsciiStrnCmp (Format, "a8r8g8b8", Len) == 0) ||
        (AsciiStrnCmp (Format, "x8r8g8b8", Len) == 0))
    {
      gLayout.FbPixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    } else if ((AsciiStrnCmp (Format, "a8b8g8r8", Len) == 0) ||
               (AsciiStrnCmp (Format, "x8b8g8r8", Len) == 0))
    {
      gLayout.FbPixelFormat = PixelRedGreenBlueReserved8BitPerColor;
    } else {
      gLayout.FbDtSkipped++;
      continue;
    }

    if (((Stride % 4) != 0) || (Width == 0) || (Height == 0) ||
        (Stride / 4 < Width) || (Width > MAX_UINT16) || (Height > MAX_UINT16) || (Base == 0))
    {
      gLayout.FbDtSkipped++;
      continue;
    }

    gLayout.FbBase              = Base;
    gLayout.FbWidth             = (UINT32)Width;
    gLayout.FbHeight            = (UINT32)Height;
    gLayout.FbPixelsPerScanLine = (UINT32)(Stride / 4);
    gLayout.FbSource            = 1;
    return TRUE;
  }

  return FALSE;
}

/**
  Determine the framebuffer (DT node preferred, PCDs otherwise).

  @param[in] Fdt  Device tree.
**/
STATIC
VOID
ParseFrameBuffer (
  IN CONST VOID  *Fdt
  )
{
  BOOLEAN  Found;
  UINT64   Size;
  UINT64   Needed;
  UINTN    Index;

  if (!FixedPcdGetBool (PcdFrameBufferEnable)) {
    return;
  }

  Found = FALSE;
  Size  = 0;
  if (FixedPcdGetBool (PcdFrameBufferPreferDt)) {
    Found = FindDtFrameBuffer (Fdt, &Size);
  }

  if (!Found) {
    Size                        = 0;
    gLayout.FbBase              = FixedPcdGet64 (PcdFrameBufferBase);
    gLayout.FbWidth             = FixedPcdGet32 (PcdFrameBufferWidth);
    gLayout.FbHeight            = FixedPcdGet32 (PcdFrameBufferHeight);
    gLayout.FbPixelsPerScanLine = FixedPcdGet32 (PcdFrameBufferPixelsPerScanLine);
    gLayout.FbPixelFormat       = FixedPcdGet32 (PcdFrameBufferPixelFormat);
    gLayout.FbSource            = 0;
    if ((gLayout.FbPixelFormat != PixelRedGreenBlueReserved8BitPerColor) &&
        (gLayout.FbPixelFormat != PixelBlueGreenRedReserved8BitPerColor))
    {
      gLayout.FbRejected = "unsupported PCD pixel format";
      return;
    }
  }

  if ((gLayout.FbBase == 0) || (gLayout.FbWidth == 0) || (gLayout.FbHeight == 0) ||
      (gLayout.FbPixelsPerScanLine < gLayout.FbWidth))
  {
    gLayout.FbRejected = "invalid geometry";
    return;
  }

  Needed = MultU64x32 ((UINT64)gLayout.FbPixelsPerScanLine * 4, gLayout.FbHeight);
  if (Size < Needed) {
    Size = Needed;
  }

  SetRange (&gLayout.FbRange, gLayout.FbBase, Size);

  //
  // Never map (Normal-NC) or cache-invalidate a range that could be secure:
  // a framebuffer that overlaps a no-map carveout (other than one that is
  // exactly the framebuffer) or the running image is not used at all.
  //
  for (Index = 0; Index < gLayout.RsvCount; Index++) {
    if ((gLayout.Rsv[Index].Kind == RsvKindNoMap) &&
        (gLayout.Rsv[Index].Base < gLayout.FbRange.End) &&
        (gLayout.FbRange.Base < gLayout.Rsv[Index].End) &&
        !((gLayout.Rsv[Index].Base == gLayout.FbRange.Base) &&
          (gLayout.Rsv[Index].End == gLayout.FbRange.End)))
    {
      gLayout.FbRejected = "overlaps a no-map carveout";
      break;
    }
  }

  if ((gLayout.Fd.Base < gLayout.FbRange.End) && (gLayout.FbRange.Base < gLayout.Fd.End)) {
    gLayout.FbRejected = "overlaps the firmware image";
  }

  if (gLayout.FbRejected != NULL) {
    gLayout.FbRejectedRange = gLayout.FbRange;
    ZeroMem (&gLayout.FbRange, sizeof (gLayout.FbRange));
  }
}

/**
  Check whether an address lies in a range.

  @param[in] Range    Range.
  @param[in] Address  Address.

  @retval TRUE  Base <= Address < End.
**/
STATIC
BOOLEAN
InRange (
  IN CONST PREPI_RANGE  *Range,
  IN UINT64             Address
  )
{
  return (Address >= Range->Base) && (Address < Range->End);
}

/**
  Insert a boundary point into the sorted, de-duplicated point list.

  @param[in,out] Count  Number of points.
  @param[in]     Point  Point to add.
**/
STATIC
VOID
AddPoint (
  IN OUT UINTN   *Count,
  IN     UINT64  Point
  )
{
  UINTN  Index;
  UINTN  Move;

  for (Index = 0; Index < *Count; Index++) {
    if (mPoints[Index] == Point) {
      return;
    }

    if (mPoints[Index] > Point) {
      break;
    }
  }

  if (*Count >= MAX_LAYOUT_POINTS) {
    PrePiFatal ("PrePi: memory layout too complex\n");
  }

  for (Move = *Count; Move > Index; Move--) {
    mPoints[Move] = mPoints[Move - 1];
  }

  mPoints[Index] = Point;
  (*Count)++;
}

/**
  Add both bounds of a range as points (if the range is not empty).

  @param[in,out] Count  Number of points.
  @param[in]     Range  Range.
**/
STATIC
VOID
AddRangePoints (
  IN OUT UINTN              *Count,
  IN     CONST PREPI_RANGE  *Range
  )
{
  if (Range->End > Range->Base) {
    AddPoint (Count, Range->Base);
    AddPoint (Count, Range->End);
  }
}

/**
  Fold all inputs into the non-overlapping region table.
**/
STATIC
VOID
BuildRegionTable (
  VOID
  )
{
  UINTN         PointCount;
  UINTN         Index;
  UINTN         Range;
  UINT64        Base;
  UINT64        End;
  UINT32        Class;
  UINT32        Flags;
  BOOLEAN       Rsv[RsvKindMax];
  PREPI_REGION  *Last;

  PointCount = 0;
  for (Index = 0; Index < gLayout.DramCount; Index++) {
    AddRangePoints (&PointCount, &gLayout.Dram[Index]);
  }

  for (Index = 0; Index < gLayout.RsvCount; Index++) {
    AddRangePoints (&PointCount, &gLayout.Rsv[Index]);
  }

  AddRangePoints (&PointCount, &gLayout.Fd);
  AddRangePoints (&PointCount, &gLayout.DtbRange);
  AddRangePoints (&PointCount, &gLayout.Initrd);
  AddRangePoints (&PointCount, &gLayout.FbRange);
  AddRangePoints (&PointCount, &gLayout.Window);

  gLayout.RegionCount = 0;
  for (Index = 0; Index + 1 < PointCount; Index++) {
    Base  = mPoints[Index];
    End   = mPoints[Index + 1];
    Flags = 0;

    for (Range = 0; Range < gLayout.DramCount; Range++) {
      if (InRange (&gLayout.Dram[Range], Base)) {
        Flags |= REGION_FLAG_DRAM;
        break;
      }
    }

    Rsv[RsvKindReusable] = FALSE;
    Rsv[RsvKindReserved] = FALSE;
    Rsv[RsvKindNoMap]    = FALSE;
    for (Range = 0; Range < gLayout.RsvCount; Range++) {
      if (InRange (&gLayout.Rsv[Range], Base)) {
        Rsv[gLayout.Rsv[Range].Kind] = TRUE;
      }
    }

    if (InRange (&gLayout.DtbRange, Base) || InRange (&gLayout.Initrd, Base)) {
      Flags |= REGION_FLAG_AVOID;
    }

    if (InRange (&gLayout.FbRange, Base)) {
      Class = RegionFrameBuffer;
    } else if (InRange (&gLayout.Fd, Base)) {
      Class = RegionFirmware;
    } else if (Rsv[RsvKindNoMap]) {
      Class = RegionNoMap;
    } else if ((Flags & REGION_FLAG_DRAM) != 0) {
      if (Rsv[RsvKindReserved]) {
        Class = RegionReserved;
      } else if (Rsv[RsvKindReusable]) {
        Class = RegionReusable;
      } else {
        Class = RegionSystemMemory;
      }
    } else if (InRange (&gLayout.Window, Base)) {
      Class = RegionDevice;
    } else {
      Class = RegionNone;
    }

    if (Class == RegionNone) {
      continue;
    }

    if (gLayout.RegionCount > 0) {
      Last = &gLayout.Region[gLayout.RegionCount - 1];
      if ((Last->End == Base) && (Last->Class == Class) && (Last->Flags == Flags)) {
        Last->End = End;
        continue;
      }
    }

    if (gLayout.RegionCount >= MAX_LAYOUT_REGIONS) {
      PrePiFatal ("PrePi: too many memory regions\n");
    }

    Last        = &gLayout.Region[gLayout.RegionCount++];
    Last->Base  = Base;
    Last->End   = End;
    Last->Class = Class;
    Last->Flags = Flags;
  }
}

/**
  Pick the UEFI permanent memory region: the highest free DRAM range that
  ends at or below PcdUefiRegionMaxAddress (falling back to any free DRAM),
  that overlaps no carveout, the FD, the DTB, the initrd or the framebuffer.

  @retval TRUE  gLayout.UefiBase / UefiSize are set.
**/
STATIC
BOOLEAN
ChooseUefiRegion (
  VOID
  )
{
  UINTN    Pass;
  UINTN    Index;
  UINT64   Size;
  UINT64   Limit;
  UINT64   Top;
  UINT64   Candidate;
  BOOLEAN  Found;
  CONST PREPI_REGION  *Region;

  Size  = FixedPcdGet32 (PcdSystemMemoryUefiRegionSize);
  Found = FALSE;

  for (Pass = 0; Pass < 2 && !Found; Pass++) {
    Limit = (Pass == 0) ? FixedPcdGet64 (PcdUefiRegionMaxAddress) : MAX_UINT64;
    for (Index = 0; Index < gLayout.RegionCount; Index++) {
      Region = &gLayout.Region[Index];
      if ((Region->Class != RegionSystemMemory) ||
          ((Region->Flags & REGION_FLAG_AVOID) != 0))
      {
        continue;
      }

      Top = MIN (Region->End, Limit);
      if ((Top <= Region->Base) || (Top - Region->Base < Size)) {
        continue;
      }

      Candidate = (Top - Size) & ~(UINT64)(SIZE_2MB - 1);
      if (Candidate < Region->Base) {
        Candidate = (Top - Size) & ~(UINT64)EFI_PAGE_MASK;
      }

      if ((Candidate >= Region->Base) && (!Found || (Candidate > gLayout.UefiBase))) {
        gLayout.UefiBase = Candidate;
        Found            = TRUE;
      }
    }
  }

  gLayout.UefiSize = Size;
  return Found;
}

/**
  Early discovery, called from assembly with a temporary stack, MMU off.

  @param[in]  Fdt        DTB address passed by the boot loader in x0.
  @param[in]  ImageBase  Runtime base address of the FD image.

  @return  Base of the UEFI region. Does not return on failure.
**/
UINTN
EFIAPI
PrePiDiscoverMemory (
  IN VOID   *Fdt,
  IN UINTN  ImageBase
  )
{
  UINT32  FdtSize;

  //
  // The ABL leaves the SoC watchdog(s) armed; stop them before doing
  // anything else. Plain MMIO, safe with the MMU off. A base address PCD of
  // 0 (QEMU_SIM builds) makes this a no-op.
  //
  ExynosWdtDisableAll ();

  //
  // The ABL's fastboot USB gadget is still running and would DMA events
  // into its event buffer (memory we are about to reuse) on any bus
  // activity, e.g. when the cable is unplugged. Halt it and detach the
  // event buffers. A base address PCD of 0 (QEMU_SIM) makes this a no-op.
  //
  Dwc3Quiesce ((UINTN)FixedPcdGet64 (PcdEarlyDwc3QuiesceBase));

  if ((Fdt == NULL) || (((UINTN)Fdt & 7) != 0) || (FdtCheckHeader (Fdt) != 0)) {
    PrePiFatal ("PrePi: no valid DTB in x0, cannot discover memory\n");
  }

  FdtSize = Fdt32ToCpu (((CONST UINT32 *)Fdt)[1]);   // totalsize
  if ((FdtSize < 64) || (FdtSize > SIZE_64MB)) {
    PrePiFatal ("PrePi: implausible DTB size\n");
  }

  gLayout.Fdt = Fdt;
  SetRange (&gLayout.Fd, ImageBase, FixedPcdGet32 (PcdFdSize));
  SetRange (&gLayout.DtbRange, (UINTN)Fdt, FdtSize);
  SetRange (
    &gLayout.Window,
    FixedPcdGet64 (PcdPeripheralWindowBase),
    FixedPcdGet64 (PcdPeripheralWindowSize)
    );

  ParseMemoryNodes (Fdt);
  if (gLayout.DramCount == 0) {
    PrePiFatal ("PrePi: no /memory found in the DTB\n");
  }

  ParseMemReserve (Fdt);
  ParseReservedMemory (Fdt);
  ParseInitrd (Fdt);
  ParseFrameBuffer (Fdt);

  BuildRegionTable ();

  if (!ChooseUefiRegion ()) {
    PrePiFatal ("PrePi: no free DRAM range for the UEFI region\n");
  }

  //
  // We are about to write to the UEFI region with the caches off. Make sure
  // no stale (possibly dirty) lines left by the previous boot stage can be
  // evicted on top of our data, or hit once the caches are enabled. Do the
  // same for the framebuffer, which we will write uncached as well.
  //
  InvalidateDataCacheRange ((VOID *)(UINTN)gLayout.UefiBase, (UINTN)gLayout.UefiSize);
  if (gLayout.FbRange.End != 0) {
    InvalidateDataCacheRange (
      (VOID *)(UINTN)gLayout.FbRange.Base,
      (UINTN)(gLayout.FbRange.End - gLayout.FbRange.Base)
      );
  }

  return (UINTN)gLayout.UefiBase;
}
