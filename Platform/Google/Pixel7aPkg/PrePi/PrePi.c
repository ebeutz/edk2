/** @file
  Pixel 7a relocatable PrePi (fork of ArmVirtPkg/PrePi).

  Copyright (c) 2011-2023, Arm Limited. All rights reserved.
  Copyright (c) 2014-2020, Linaro Limited. All rights reserved.
  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <PiPei.h>
#include <Pi/PiBootMode.h>

#include <Library/CacheMaintenanceLib.h>
#include <Library/FdtLib.h>
#include <Library/PeCoffLib.h>
#include <Library/PerformanceLib.h>
#include <Library/PrePiHobListPointerLib.h>
#include <Library/PrePiLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>

#include <Guid/ArmMpCoreInfo.h>
#include <Guid/FdtHob.h>
#include <Guid/Pixel7aFrameBuffer.h>

#include "PrePi.h"

//
// Extra room in the DTB copy for DXE-time edits (FdtClientDxe, fixups).
//
#define FDT_PADDING  SIZE_64KB

/**
  Print a fatal message on the debug console and halt.

  @param[in]  Message  ASCII message.
**/
VOID
EFIAPI
PrePiFatal (
  IN CONST CHAR8  *Message
  )
{
  SerialPortWrite ((UINT8 *)Message, AsciiStrLen (Message));
  CpuDeadLoop ();
}

/**
  Report an unexpected exception taken through PrePiExceptionVectors and halt.

  Called from AArch64/ExceptionVectors.S on a private stack.

  @param[in]  Index  Vector index (0-15).
  @param[in]  Esr    ESR_ELx.
  @param[in]  Elr    ELR_ELx.
  @param[in]  Far    FAR_ELx.
  @param[in]  Spsr   SPSR_ELx.
**/
VOID
EFIAPI
PrePiExceptionHandler (
  IN UINTN   Index,
  IN UINT64  Esr,
  IN UINT64  Elr,
  IN UINT64  Far,
  IN UINT64  Spsr
  )
{
  STATIC BOOLEAN      mInHandler;
  //
  // Character arrays, not pointer tables: this may run before the image has
  // been relocated.
  //
  STATIC CONST CHAR8  mSource[4][20] = { "current EL/SP0", "current EL/SPx", "lower EL/AArch64", "lower EL/AArch32" };
  STATIC CONST CHAR8  mKind[4][12]   = { "synchronous", "IRQ", "FIQ", "SError" };
  CHAR8               Buffer[256];
  UINTN               Length;
  UINT64              ImageBase;

  if (mInHandler) {
    CpuDeadLoop ();
  }

  mInHandler = TRUE;
  ImageBase  = PcdGet64 (PcdFdBaseAddress);
  Length     = AsciiSPrint (
                 Buffer,
                 sizeof (Buffer),
                 "\n*** PrePi: unexpected %a exception from %a at EL%u ***\n"
                 "ESR 0x%08lx (EC 0x%02x)  ELR 0x%lx  FAR 0x%lx  SPSR 0x%lx\n"
                 "FD at 0x%lx, ELR - FD = 0x%lx. Halted.\n",
                 mKind[Index & 3],
                 mSource[(Index >> 2) & 3],
                 (UINT32)(ArmReadCurrentEL () >> 2),
                 Esr,
                 (UINT32)((Esr >> 26) & 0x3F),
                 Elr,
                 Far,
                 Spsr,
                 ImageBase,
                 Elr - ImageBase
                 );
  SerialPortInitialize ();
  SerialPortWrite ((UINT8 *)Buffer, Length);
  CpuDeadLoop ();
}

/**
  Initialize the architecture specific bits.
**/
STATIC
VOID
ArchInitialize (
  VOID
  )
{
  if (ArmReadCurrentEL () == AARCH64_EL2) {
    //
    // Trap General Exceptions: all exceptions that would be routed to EL1
    // are routed to EL2. Also make sure the non-VHE EL2 translation regime
    // that ArmMmuLib programs is the one in use (HCR_EL2.E2H = 0); we run
    // with the MMU off, so changing E2H here is safe.
    //
    ArmWriteHcr ((ArmReadHcr () | ARM_HCR_TGE) & ~BIT34);
  }
}

/**
  Publish the framebuffer HOB and the shared console state page.

  Must run before anything prints after the HOB list exists, so that the
  FrameBufferSerialPortLib switches to the shared cursor immediately.
**/
STATIC
VOID
PublishFrameBuffer (
  VOID
  )
{
  PIXEL7A_FRAMEBUFFER_INFO  *Info;
  VOID                      *State;

  if (!FixedPcdGetBool (PcdFrameBufferEnable)) {
    return;
  }

  Info = BuildGuidHob (&gPixel7aFrameBufferInfoHobGuid, sizeof (*Info));
  if (Info == NULL) {
    return;
  }

  ZeroMem (Info, sizeof (*Info));
  if (gLayout.FbRange.End == 0) {
    //
    // Base == 0 tells every consumer that there is no usable framebuffer.
    //
    return;
  }

  State = AllocatePages (1);
  if (State != NULL) {
    ZeroMem (State, EFI_PAGE_SIZE);
  }

  Info->Base              = gLayout.FbBase;
  Info->Size              = gLayout.FbRange.End - gLayout.FbBase;
  Info->Width             = gLayout.FbWidth;
  Info->Height            = gLayout.FbHeight;
  Info->PixelsPerScanLine = gLayout.FbPixelsPerScanLine;
  Info->PixelFormat       = gLayout.FbPixelFormat;
  Info->ConsoleState      = (UINTN)State;
  Info->Source            = gLayout.FbSource;
}

/**
  Check whether an FDT node is an enabled CPU node.

  @param[in]  Fdt   The device tree.
  @param[in]  Node  The node offset.

  @retval TRUE  The node is an enabled CPU node.
**/
STATIC
BOOLEAN
IsFdtCpuNodeEnabled (
  IN  CONST VOID  *Fdt,
  IN  INT32       Node
  )
{
  CONST CHAR8  *DeviceType;
  CONST CHAR8  *NodeStatus;
  INT32        PropSize;

  DeviceType = FdtGetProp (Fdt, Node, "device_type", &PropSize);
  if ((DeviceType == NULL) || (AsciiStrCmp (DeviceType, "cpu") != 0)) {
    return FALSE;
  }

  //
  // Only an absent status or "okay"/"ok" means usable; "disabled", "fail",
  // "fail-sss" and "reserved" do not.
  //
  NodeStatus = FdtGetProp (Fdt, Node, "status", &PropSize);
  if ((NodeStatus != NULL) && (PropSize > 0) &&
      (AsciiStrCmp (NodeStatus, "okay") != 0) && (AsciiStrCmp (NodeStatus, "ok") != 0))
  {
    return FALSE;
  }

  return TRUE;
}

/**
  Build the gArmMpCoreInfoGuid HOB (consumed by ArmPsciMpServicesDxe) from
  the /cpus node of the device tree.

  @param[in] Fdt  The device tree.
**/
STATIC
VOID
BuildMpCoreInfoHob (
  IN CONST VOID  *Fdt
  )
{
  INT32          CpusNode;
  INT32          CpuNode;
  INT32          AddressCells;
  INT32          Len;
  CONST UINT32   *Reg;
  UINTN          CpuCount;
  UINTN          CpuIndex;
  UINT64         Mpidr;
  ARM_CORE_INFO  *CoreInfo;

  CpusNode = FdtPathOffset (Fdt, "/cpus");
  if (CpusNode < 0) {
    return;
  }

  AddressCells = FdtAddressCells (Fdt, CpusNode);
  if ((AddressCells != 1) && (AddressCells != 2)) {
    return;
  }

  CpuCount = 0;
  FdtForEachSubnode (CpuNode, Fdt, CpusNode) {
    Reg = FdtGetProp (Fdt, CpuNode, "reg", &Len);
    if (IsFdtCpuNodeEnabled (Fdt, CpuNode) && (Reg != NULL) &&
        (Len == AddressCells * (INT32)sizeof (UINT32)))
    {
      CpuCount++;
    }
  }

  if (CpuCount == 0) {
    return;
  }

  CoreInfo = BuildGuidHob (&gArmMpCoreInfoGuid, sizeof (*CoreInfo) * CpuCount);
  if (CoreInfo == NULL) {
    return;
  }

  ZeroMem (CoreInfo, sizeof (*CoreInfo) * CpuCount);
  CpuIndex = 0;
  FdtForEachSubnode (CpuNode, Fdt, CpusNode) {
    if (!IsFdtCpuNodeEnabled (Fdt, CpuNode) || (CpuIndex >= CpuCount)) {
      continue;
    }

    Reg = FdtGetProp (Fdt, CpuNode, "reg", &Len);
    if ((Reg == NULL) || (Len != AddressCells * (INT32)sizeof (UINT32))) {
      continue;
    }

    Mpidr = Fdt32ToCpu (Reg[0]);
    if (AddressCells == 2) {
      Mpidr = LShiftU64 (Mpidr, 32) | Fdt32ToCpu (Reg[1]);
    }

    CoreInfo[CpuIndex].Mpidr             = Mpidr;
    CoreInfo[CpuIndex].MailboxClearValue = (UINT64)0xFFFFFFFF;
    DEBUG ((DEBUG_INFO, "CPU%u   MPIDR 0x%Lx\n", CpuIndex, Mpidr));
    CpuIndex++;
  }
}

/**
  Remove properties of the boot loader DTB that are stale once UEFI owns
  the machine (the OS loader regenerates what it needs).

  @param[in,out] Fdt  The DTB copy handed to DXE / the OS.
**/
STATIC
VOID
FixupFdtForOs (
  IN OUT VOID  *Fdt
  )
{
  INT32  Chosen;

  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    return;
  }

  //
  // The ABL ramdisk is not preserved (its memory is handed to UEFI as free
  // memory), and the Linux EFI stub adds its own initrd properties when an
  // initrd is passed to it. A stale kaslr-seed must not be reused either;
  // the EFI stub provides one via EFI_RNG_PROTOCOL when available.
  //
  FdtDelProp (Fdt, Chosen, "linux,initrd-start");
  FdtDelProp (Fdt, Chosen, "linux,initrd-end");
  FdtDelProp (Fdt, Chosen, "kaslr-seed");
}

/**
  Copy the boot loader DTB into allocated memory and publish gFdtHobGuid.
**/
STATIC
VOID
PublishFdt (
  VOID
  )
{
  UINTN   FdtPages;
  VOID    *NewFdt;
  UINT64  *FdtHobData;

  FdtPages = EFI_SIZE_TO_PAGES (FdtTotalSize (gLayout.Fdt) + FDT_PADDING);
  NewFdt   = AllocatePages (FdtPages);
  if (NewFdt == NULL) {
    PrePiFatal ("PrePi: out of memory for the DTB copy\n");
  }

  if (FdtOpenInto (gLayout.Fdt, NewFdt, (INT32)EFI_PAGES_TO_SIZE (FdtPages)) != 0) {
    PrePiFatal ("PrePi: failed to copy the DTB\n");
  }

  FixupFdtForOs (NewFdt);

  FdtHobData = BuildGuidHob (&gFdtHobGuid, sizeof (*FdtHobData));
  if (FdtHobData == NULL) {
    PrePiFatal ("PrePi: failed to build the FDT HOB\n");
  }

  *FdtHobData = (UINTN)NewFdt;
  DEBUG ((
    DEBUG_INFO,
    "DTB copied to 0x%p (%u bytes, %u pages)\n",
    NewFdt,
    FdtTotalSize (gLayout.Fdt),
    FdtPages
    ));

  //
  // From now on only the copy (inside the UEFI region, always mapped) is
  // used: the original may sit in memory the MMU map leaves out (a no-map
  // carveout, a page shared with one, or outside /memory).
  //
  gLayout.Fdt = NewFdt;
}

/**
  PrePi main routine: build the HOB list, enable the MMU, load DXE.

  @param[in]  UefiMemoryBase  Base of the UEFI permanent region.
  @param[in]  StacksBase      Base of the primary stack.
  @param[in]  StartTimeStamp  Timer value at entry.
**/
STATIC
VOID
PrePiMain (
  IN  UINTN   UefiMemoryBase,
  IN  UINTN   StacksBase,
  IN  UINT64  StartTimeStamp
  )
{
  EFI_HOB_HANDOFF_INFO_TABLE  *HobList;
  EFI_STATUS                  Status;
  CHAR8                       Buffer[128];
  UINTN                       CharCount;

  ArchInitialize ();

  //
  // Declare the PI/UEFI memory region. The top of it holds the stack.
  //
  HobList = HobConstructor (
              (VOID *)UefiMemoryBase,
              FixedPcdGet32 (PcdSystemMemoryUefiRegionSize),
              (VOID *)UefiMemoryBase,
              (VOID *)StacksBase
              );
  PrePeiSetHobList (HobList);

  //
  // Before anything prints: hand the console cursor over to the HOB.
  //
  PublishFrameBuffer ();

  //
  // Ensure that the loaded image is invalidated in the caches, so that any
  // modifications we made with the caches and MMU off (such as the applied
  // relocations and global variables) don't become invisible once we turn
  // them on.
  //
  InvalidateDataCacheRange ((VOID *)(UINTN)PcdGet64 (PcdFdBaseAddress), PcdGet32 (PcdFdSize));

  // SEC phase needs to run library constructors by hand.
  ProcessLibraryConstructorList ();

  SerialPortInitialize ();
  CharCount = AsciiSPrint (
                Buffer,
                sizeof (Buffer),
                "\nPixel 7a UEFI firmware (version %s built at %a on %a)\n",
                (CHAR16 *)PcdGetPtr (PcdFirmwareVersionString),
                __TIME__,
                __DATE__
                );
  SerialPortWrite ((UINT8 *)Buffer, CharCount);
  DEBUG ((
    DEBUG_INFO,
    "Entered at EL%u, image at 0x%lx, DTB at 0x%p\n",
    (UINT32)(ArmReadCurrentEL () >> 2),
    PcdGet64 (PcdFdBaseAddress),
    gLayout.Fdt
    ));

  PrePiDumpLayout ();

  //
  // Copy the DTB into the UEFI region while the MMU is still off: the
  // original is not necessarily mapped once the MMU is on.
  //
  PublishFdt ();
  BuildMpCoreInfoHob (gLayout.Fdt);

  //
  // Resource descriptor HOBs and the MMU, both from the region table.
  //
  PrePiInitMemory ();

  if (FeaturePcdGet (PcdPrePiProduceMemoryTypeInformationHob)) {
    BuildMemoryTypeInformationHob ();
  }

  // Create the Stacks HOB (reserve the memory for all stacks)
  BuildStackHob (StacksBase, PcdGet32 (PcdCPUCorePrimaryStackSize));

  BuildCpuHob (ArmGetPhysicalAddressBits (), PcdGet8 (PcdPrePiCpuIoSize));

  SetBootMode (BOOT_WITH_FULL_CONFIGURATION);

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));

  // Now, the HOB List has been initialized, we can register performance information
  PERF_START (NULL, "PEI", NULL, StartTimeStamp);

  // Assume the FV that contains the SEC (our code) also contains a compressed FV.
  Status = DecompressFirstFv ();
  if (EFI_ERROR (Status)) {
    PrePiFatal ("PrePi: failed to decompress FVMAIN\n");
  }

  // Load the DXE Core and transfer control to it
  Status = LoadDxeCoreFromFv (NULL, SIZE_128KB);
  PrePiFatal ("PrePi: failed to load the DXE core\n");
}

/**
  C entry point, called from ModuleEntryPoint.S on the permanent stack.

  @param[in]  MpId            MPIDR of the boot CPU.
  @param[in]  UefiMemoryBase  Base of the UEFI permanent region.
  @param[in]  StacksBase      Base of the primary stack.
**/
VOID
CEntryPoint (
  IN  UINTN  MpId,
  IN  UINTN  UefiMemoryBase,
  IN  UINTN  StacksBase
  )
{
  UINT64  StartTimeStamp;

  if (PerformanceMeasurementEnabled ()) {
    StartTimeStamp = GetPerformanceCounter ();
  } else {
    StartTimeStamp = 0;
  }

  // Data Cache enabled on Primary core when MMU is enabled.
  ArmDisableDataCache ();
  // Invalidate instruction cache
  ArmInvalidateInstructionCache ();
  // Enable Instruction Caches on all cores.
  ArmEnableInstructionCache ();

  PrePiMain (UefiMemoryBase, StacksBase, StartTimeStamp);

  // DXE Core should always load and never return
  CpuDeadLoop ();
}

/**
  Apply the PE/COFF relocations of this (SEC) image at its runtime address.
  Called before the relocations are applied, so it must be position
  independent (no absolute pointers, no jump tables).

  @param[in]  FwVolHeader  The FV holding this image.
  @param[in]  ImageRead    PE/COFF read routine.
**/
VOID
RelocatePeCoffImage (
  IN  EFI_PEI_FV_HANDLE         FwVolHeader,
  IN  PE_COFF_LOADER_READ_FILE  ImageRead
  )
{
  EFI_PEI_FILE_HANDLE           FileHandle;
  VOID                          *SectionData;
  PE_COFF_LOADER_IMAGE_CONTEXT  ImageContext;
  EFI_STATUS                    Status;

  FileHandle = NULL;
  Status     = FfsFindNextFile (
                 EFI_FV_FILETYPE_SECURITY_CORE,
                 FwVolHeader,
                 &FileHandle
                 );
  if (EFI_ERROR (Status)) {
    CpuDeadLoop ();
  }

  Status = FfsFindSectionData (EFI_SECTION_PE32, FileHandle, &SectionData);
  if (EFI_ERROR (Status)) {
    Status = FfsFindSectionData (EFI_SECTION_TE, FileHandle, &SectionData);
  }

  if (EFI_ERROR (Status)) {
    CpuDeadLoop ();
  }

  ZeroMem (&ImageContext, sizeof ImageContext);

  ImageContext.Handle    = (EFI_HANDLE)SectionData;
  ImageContext.ImageRead = ImageRead;
  PeCoffLoaderGetImageInfo (&ImageContext);

  if (ImageContext.ImageAddress != (UINTN)SectionData) {
    ImageContext.ImageAddress = (UINTN)SectionData;
    PeCoffLoaderRelocateImage (&ImageContext);
  }
}
