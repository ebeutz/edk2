//
//  Pixel 7a PrePi exception vectors.
//
//  Installed at entry (VBAR_EL2 or VBAR_EL1) so that an unexpected exception
//  in PrePi, or in the DXE core before CpuDxe installs its own handlers, is
//  reported on the debug console (framebuffer or serial) with ESR, ELR, FAR
//  and SPSR, after which the CPU halts. Every vector does the same thing.
//
//  Copyright (c) 2026, The EDK II contributors. All rights reserved.
//  SPDX-License-Identifier: BSD-2-Clause-Patent
//

#include <AsmMacroLib.h>

#define PREPI_EXCEPTION_STACK_SIZE  0x2000

.macro PREPI_VECTOR Index
  .balign 0x80
  mov   x0, #\Index
  b     PrePiExceptionCommon
.endm

  .section .text.PrePiExceptionVectors, "ax", %progbits
  .balign 0x800
ASM_GLOBAL ASM_PFX(PrePiExceptionVectors)
ASM_PFX(PrePiExceptionVectors):
  PREPI_VECTOR 0      // current EL, SP0:  synchronous
  PREPI_VECTOR 1      //                   IRQ
  PREPI_VECTOR 2      //                   FIQ
  PREPI_VECTOR 3      //                   SError
  PREPI_VECTOR 4      // current EL, SPx:  synchronous
  PREPI_VECTOR 5      //                   IRQ
  PREPI_VECTOR 6      //                   FIQ
  PREPI_VECTOR 7      //                   SError
  PREPI_VECTOR 8      // lower EL, AArch64
  PREPI_VECTOR 9
  PREPI_VECTOR 10
  PREPI_VECTOR 11
  PREPI_VECTOR 12     // lower EL, AArch32
  PREPI_VECTOR 13
  PREPI_VECTOR 14
  PREPI_VECTOR 15

  .balign 0x80
PrePiExceptionCommon:
  mrs   x5, CurrentEL
  cmp   x5, #(2 << 2)
  b.eq  1f
  mrs   x1, esr_el1
  mrs   x2, elr_el1
  mrs   x3, far_el1
  mrs   x4, spsr_el1
  b     2f
1:
  mrs   x1, esr_el2
  mrs   x2, elr_el2
  mrs   x3, far_el2
  mrs   x4, spsr_el2
2:
  //
  // The faulting context's stack may be the problem: use a private one.
  //
  adrp  x9, mPrePiExceptionStack
  add   x9, x9, :lo12:mPrePiExceptionStack
  add   x9, x9, #PREPI_EXCEPTION_STACK_SIZE
  mov   sp, x9
  mov   x29, xzr
  bl    ASM_PFX(PrePiExceptionHandler)
3:
  wfe
  b     3b

  .bss
  .balign 16
mPrePiExceptionStack:
  .skip PREPI_EXCEPTION_STACK_SIZE
