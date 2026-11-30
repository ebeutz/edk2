/** @file
  Early quiesce of a DWC3 USB controller left running by the previous boot
  stage.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef DWC3_QUIESCE_LIB_H_
#define DWC3_QUIESCE_LIB_H_

/**
  Stop a DWC3 controller that the previous boot stage left in device mode
  (e.g. the Android bootloader's fastboot gadget) and detach its event
  buffers, so that no further USB bus activity (suspend, disconnect, a
  stray host packet) makes the controller DMA into memory that firmware
  has since reused.

  Safe to call with the MMU off. Does nothing if Base is 0, if no DWC3 is
  found at Base, or if the controller is not in device mode.

  @param[in]  Base  Physical base address of the DWC3 register window.
**/
VOID
EFIAPI
Dwc3Quiesce (
  IN UINTN  Base
  );

#endif // DWC3_QUIESCE_LIB_H_
