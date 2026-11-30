//
//  Pixel 7a relocatable PrePi entry point.
//
//  Entered through the arm64 Linux "Image" header at the start of the FD
//  (see Pixel7a.fdf) exactly like a Linux kernel:
//    x0 = physical address of the DTB built by the boot loader
//    MMU off, D-cache off, EL2 or EL1, any (4 KB aligned) load address.
//  The header's first instruction leaves the runtime base of the image in x1.
//
//  Copyright (c) 2011-2026, ARM Limited. All rights reserved.
//  Copyright (c) 2015-2016, Linaro Limited. All rights reserved.
//  Copyright (c) 2026, The EDK II contributors. All rights reserved.
//
//  SPDX-License-Identifier: BSD-2-Clause-Patent
//

#include <AsmMacroLib.h>

ASM_FUNC(_ModuleEntryPoint)
  mov   x28, x0             // preserve DTB pointer
  mov   x27, x1             // preserve base of image pointer

  // The TPIDR_EL0 register is used to store the HobList pointer. Clear it so
  // that early callers of GetHobList() see "no HOB list yet".
  msr   tpidr_el0, xzr

  // Enable Floating Point. This needs to be done before entering C code,
  // which may use FP/SIMD registers.
  bl    ArmEnableVFP

  //
  // Sanity check the image base: it must point at our arm64 Image header
  // (magic "ARM\x64" at offset 0x38) and be 4 KB aligned, otherwise
  // PC-relative (ADRP) addressing in the relocated code would be wrong.
  //
  LDR_LIT_TMP(w8, .LArm64LinuxMagic, x8)
  ldr   w9, [x27, #0x38]
  cmp   w8, w9
  bne   .LDeadLoop
  tst   x27, #0xfff
  bne   .LDeadLoop

  //
  // Update the base-of-image PCD to the actual runtime value, and add the
  // shift of PcdFdBaseAddress to PcdFvBaseAddress as well.
  //
  adr   x8, PcdGet64 (PcdFdBaseAddress)
  adr   x9, PcdGet64 (PcdFvBaseAddress)
  ldr   x6, [x8]
  ldr   x7, [x9]
  sub   x7, x7, x6
  add   x7, x7, x27
  str   x27, [x8]
  str   x7, [x9]

  //
  // The runtime address may differ from the link time address, so fix up
  // the PE/COFF relocations. Use the slack space between the 64 byte Image
  // header and the start of the FV (see Pixel7a.fdf) as a temporary stack.
  //
  mov   x0, x7
  adr   x1, PeCoffLoaderImageReadFromMemory
  mov   sp, x7
  mov   x29, xzr
  bl    RelocatePeCoffImage

  //
  // Parse the DTB (DRAM banks, /memreserve/, /reserved-memory, framebuffer)
  // and pick the UEFI permanent memory region. Still on the temporary stack.
  // Returns the base of the region in x0; does not return on failure.
  //
  mov   x0, x28
  mov   x1, x27
  bl    PrePiDiscoverMemory
  mov   x21, x0             // x21 = UefiMemoryBase

  // Get ID of this CPU in Multicore system
  bl    ASM_PFX(ArmReadMpidr)
  mov   x20, x0             // x20 = MpId

  // Top of the UEFI region = top of the primary stack
  MOV32 (x4, FixedPcdGet32(PcdSystemMemoryUefiRegionSize))
  add   x1, x21, x4
  mov   sp, x1

  // Stack for the primary core = PrimaryCoreStack
  MOV32 (x2, FixedPcdGet32(PcdCPUCorePrimaryStackSize))
  sub   x22, x1, x2

  mov   x0, x20
  mov   x1, x21
  mov   x2, x22

  // Set the frame pointer to NULL so any backtraces terminate here
  mov   x29, xzr

  // Jump to PrePiCore C code
  //    x0 = MpId
  //    x1 = UefiMemoryBase
  //    x2 = StacksBase
  bl    ASM_PFX(CEntryPoint)

.LDeadLoop:
  wfe
  b     .LDeadLoop

.LArm64LinuxMagic:
  .byte   0x41, 0x52, 0x4d, 0x64
