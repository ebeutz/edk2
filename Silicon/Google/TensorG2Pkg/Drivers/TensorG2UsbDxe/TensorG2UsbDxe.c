/** @file
  EXPERIMENTAL USB host bring-up for the Google Tensor G2 (gs201) DWC3
  controller. Nothing in this file has run on real hardware.

  The stock bootloader (ABL) runs fastboot in USB device mode immediately
  before it starts UEFI, so clocks, power domain, PHY isolation and the
  Samsung USB 2.0 PHY are expected to be up, with the DWC3 in device mode.
  This driver:

  1. stops the device controller ABL left running (DCTL.RUN_STOP = 0, then a
     device-side soft reset DCTL.CSFTRST) and detaches ABL's event buffers,
     so that the controller no longer DMAs into bootloader memory;
  2. switches the Samsung USBCON block to host settings (D+/D- pull-downs on,
     forced VBUS-valid/B-valid off, as phy_exynos_usb_v3p1_config_host_mode()
     does downstream; over-current inputs taken from the "set" register and
     held de-asserted; optionally SuperSpeed port tied off);
  3. switches GCTL.PRTCAPDIR to host, with the GCTL.CORESOFTRESET pulse that
     the Synopsys mode-switch flow requires for DWC_usb3 and DWC_usb31
     releases before 1.90a;
  4. programs the host-relevant global registers the way the downstream
     Exynos glue does (bus bursts/AXI cache attributes, GUCTL, GFLADJ);
  5. asks TENSOR_G2_USB_VBUS_PROTOCOL (if/when present) to source VBUS, and
  6. registers the xHCI register window (xHCI capabilities at offset 0 of the
     DWC3 window) as a non-discoverable XHCI device, so that
     NonDiscoverablePciDeviceDxe -> XhciDxe -> UsbBusDxe -> class drivers
     attach.

  At ExitBootServices() VBUS is turned off, the xHC is halted (XhciDxe also
  halts it from its own, earlier, TPL_NOTIFY handler) and the controller is
  put back into device mode with the USBCON registers ABL programmed.

  This is an independent BSD-licensed implementation; the Linux mainline and
  Google downstream drivers were only used as a reference for register
  meanings and ordering (see TensorG2Usb.h for the sources).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/TensorG2UsbVbus.h>

#include "TensorG2Usb.h"

STATIC UINTN    mDwc3Base;
STATIC UINTN    mPhyConBase;

//
// IP identification.
//
STATIC UINT32   mIp;
STATIC UINT32   mRevision;

//
// USBCON / GCTL state as ABL left it, restored at ExitBootServices().
//
STATIC BOOLEAN  mSaved;
STATIC UINT32   mSavedUtmi;
STATIC UINT32   mSavedHsp;
STATIC UINT32   mSavedLinkPort;

STATIC BOOLEAN  mHostActive;
STATIC BOOLEAN  mExiting;

//
// VBUS control.
//
STATIC TENSOR_G2_USB_VBUS_PROTOCOL  *mVbus;
STATIC BOOLEAN                      mVbusEnabled;
STATIC EFI_EVENT                    mVbusNotifyEvent;
STATIC VOID                         *mVbusRegistration;
STATIC EFI_EVENT                    mVbusRetryEvent;
STATIC EFI_EVENT                    mExitBootServicesEvent;

STATIC
UINT32
Dwc3Read (
  IN UINTN  Offset
  )
{
  return MmioRead32 (mDwc3Base + Offset);
}

STATIC
VOID
Dwc3Write (
  IN UINTN   Offset,
  IN UINT32  Value
  )
{
  MmioWrite32 (mDwc3Base + Offset, Value);
}

STATIC
UINT32
PhyConRead (
  IN UINTN  Offset
  )
{
  return MmioRead32 (mPhyConBase + Offset);
}

STATIC
VOID
PhyConWrite (
  IN UINTN   Offset,
  IN UINT32  Value
  )
{
  MmioWrite32 (mPhyConBase + Offset, Value);
}

/**
  Poll a 32-bit register until (Value & Mask) == Expected.

  @retval TRUE   The condition was met.
  @retval FALSE  Timed out.
**/
STATIC
BOOLEAN
PollRegister (
  IN UINTN   Address,
  IN UINT32  Mask,
  IN UINT32  Expected,
  IN UINTN   TimeoutUs
  )
{
  UINTN  Waited;

  for (Waited = 0; ; Waited += TENSOR_G2_USB_POLL_INTERVAL_US) {
    if ((MmioRead32 (Address) & Mask) == Expected) {
      return TRUE;
    }

    if (Waited >= TimeoutUs) {
      return FALSE;
    }

    gBS->Stall (TENSOR_G2_USB_POLL_INTERVAL_US);
  }
}

STATIC
BOOLEAN
IsDwc31Within (
  IN UINT32  From,
  IN UINT32  To
  )
{
  return (mIp == DWC3_IP_DWC31) && (mRevision >= From) && (mRevision <= To);
}

/**
  Log the registers that tell what state the previous stage left behind.
**/
STATIC
VOID
DumpState (
  IN CONST CHAR8  *When
  )
{
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Usb %a: GCTL=0x%08x GSTS=0x%08x GUCTL=0x%08x GUCTL1=0x%08x GSBUSCFG0=0x%08x\n",
    When,
    Dwc3Read (DWC3_GCTL),
    Dwc3Read (DWC3_GSTS),
    Dwc3Read (DWC3_GUCTL),
    Dwc3Read (DWC3_GUCTL1),
    Dwc3Read (DWC3_GSBUSCFG0)
    ));
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Usb %a: GUSB2PHYCFG=0x%08x GUSB3PIPECTL=0x%08x GFLADJ=0x%08x GDBGLTSSM=0x%08x\n",
    When,
    Dwc3Read (DWC3_GUSB2PHYCFG),
    Dwc3Read (DWC3_GUSB3PIPECTL),
    Dwc3Read (DWC3_GFLADJ),
    Dwc3Read (DWC3_GDBGLTSSM)
    ));
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Usb %a: DCFG=0x%08x DCTL=0x%08x DEVTEN=0x%08x DSTS=0x%08x GEVNTADR0=0x%08x%08x GEVNTSIZ0=0x%08x\n",
    When,
    Dwc3Read (DWC3_DCFG),
    Dwc3Read (DWC3_DCTL),
    Dwc3Read (DWC3_DEVTEN),
    Dwc3Read (DWC3_DSTS),
    Dwc3Read (DWC3_GEVNTADRHI (0)),
    Dwc3Read (DWC3_GEVNTADRLO (0)),
    Dwc3Read (DWC3_GEVNTSIZ (0))
    ));

  if (mPhyConBase != 0) {
    DEBUG ((
      DEBUG_INFO,
      "TensorG2Usb %a: USBCON VER=0x%08x LINK_CTRL=0x%08x LINK_PORT=0x%08x CLKRST=0x%08x UTMI=0x%08x HSP=0x%08x\n",
      When,
      PhyConRead (USBCON_CTRL_VER),
      PhyConRead (USBCON_LINK_CTRL),
      PhyConRead (USBCON_LINK_PORT),
      PhyConRead (USBCON_CLKRST),
      PhyConRead (USBCON_UTMI),
      PhyConRead (USBCON_HSP)
      ));
  }
}

/**
  Identify the Synopsys IP and its release.

  @retval EFI_SUCCESS    A DWC_usb3/31/32 core was found.
  @retval EFI_NOT_FOUND  GSNPSID does not identify a DWC3 core (window not
                         mapped, block powered down, or wrong address).
**/
STATIC
EFI_STATUS
IdentifyCore (
  VOID
  )
{
  UINT32  SnpsId;

  SnpsId = Dwc3Read (DWC3_GSNPSID);
  mIp    = DWC3_GSNPSID_IP (SnpsId);

  switch (mIp) {
    case DWC3_IP_DWC3:
      mRevision = SnpsId;
      DEBUG ((DEBUG_INFO, "TensorG2Usb: DWC_usb3 GSNPSID=0x%08x\n", SnpsId));
      break;

    case DWC3_IP_DWC31:
    case DWC3_IP_DWC32:
      mRevision = Dwc3Read (DWC3_VER_NUMBER);
      DEBUG ((
        DEBUG_INFO,
        "TensorG2Usb: DWC_usb3%c GSNPSID=0x%08x release %c.%c%c%c (0x%08x) type 0x%08x\n",
        (mIp == DWC3_IP_DWC31) ? '1' : '2',
        SnpsId,
        (CHAR8)(mRevision >> 24),
        (CHAR8)(mRevision >> 16),
        (CHAR8)(mRevision >> 8),
        (CHAR8)mRevision,
        mRevision,
        Dwc3Read (DWC3_VER_TYPE)
        ));
      break;

    default:
      DEBUG ((
        DEBUG_ERROR,
        "TensorG2Usb: no DWC3 core at 0x%lx (GSNPSID=0x%08x)\n",
        (UINT64)mDwc3Base,
        SnpsId
        ));
      mIp = 0;
      return EFI_NOT_FOUND;
  }

  return EFI_SUCCESS;
}

/**
  Stop the device-mode controller ABL left running and detach its event
  buffers, so that nothing DMAs into bootloader memory any more.
**/
STATIC
EFI_STATUS
QuiesceDeviceController (
  VOID
  )
{
  UINT32  Dctl;
  UINT32  NumEventBuffers;
  UINT32  Index;
  UINT32  Count;

  //
  // No more device events, and mask the event interrupt of every buffer.
  //
  Dwc3Write (DWC3_DEVTEN, 0);
  NumEventBuffers = DWC3_GHWPARAMS1_NUM_INT (Dwc3Read (DWC3_GHWPARAMS1));
  if (NumEventBuffers == 0) {
    NumEventBuffers = 1;
  }

  for (Index = 0; Index < NumEventBuffers; Index++) {
    Dwc3Write (DWC3_GEVNTSIZ (Index), Dwc3Read (DWC3_GEVNTSIZ (Index)) | DWC3_GEVNTSIZ_INTMASK);
  }

  //
  // Disconnect from the host (removes the D+ pull-up) and wait for the
  // device controller to halt.
  //
  Dctl = Dwc3Read (DWC3_DCTL);
  if ((Dctl & DWC3_DCTL_RUN_STOP) != 0) {
    Dwc3Write (DWC3_DCTL, Dctl & ~DWC3_DCTL_RUN_STOP);
    if (!PollRegister (
           mDwc3Base + DWC3_DSTS,
           DWC3_DSTS_DEVCTRLHLT,
           DWC3_DSTS_DEVCTRLHLT,
           TENSOR_G2_USB_HALT_TIMEOUT_US
           ))
    {
      DEBUG ((DEBUG_WARN, "TensorG2Usb: device controller did not halt (DSTS=0x%08x)\n", Dwc3Read (DWC3_DSTS)));
    }
  }

  //
  // Device-side core soft reset. DWC_usb31 >= 1.90a only clears CSFTRST
  // after all clock domains synchronized, which can take > 50 ms.
  //
  Dctl = Dwc3Read (DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP;
  Dwc3Write (DWC3_DCTL, Dctl | DWC3_DCTL_CSFTRST);
  if (!PollRegister (
         mDwc3Base + DWC3_DCTL,
         DWC3_DCTL_CSFTRST,
         0,
         TENSOR_G2_USB_CSFTRST_TIMEOUT_US
         ))
  {
    DEBUG ((DEBUG_ERROR, "TensorG2Usb: DCTL.CSFTRST did not clear (DCTL=0x%08x)\n", Dwc3Read (DWC3_DCTL)));
    return EFI_TIMEOUT;
  }

  //
  // DWC_usb31 1.80a and older: wait 50 ms before touching the PHY domain.
  //
  if ((mIp == DWC3_IP_DWC31) && (mRevision <= DWC31_REVISION_180A)) {
    gBS->Stall (50 * 1000);
  }

  //
  // Forget ABL's event buffers (they point into bootloader memory).
  //
  for (Index = 0; Index < NumEventBuffers; Index++) {
    Dwc3Write (DWC3_GEVNTADRLO (Index), 0);
    Dwc3Write (DWC3_GEVNTADRHI (Index), 0);
    Dwc3Write (DWC3_GEVNTSIZ (Index), DWC3_GEVNTSIZ_INTMASK);
    Count = Dwc3Read (DWC3_GEVNTCOUNT (Index)) & 0xFFFF;
    if (Count != 0) {
      Dwc3Write (DWC3_GEVNTCOUNT (Index), Count);
    }
  }

  return EFI_SUCCESS;
}

/**
  Change GCTL.PRTCAPDIR. For DWC_usb3 and DWC_usb31 < 1.90a, the Synopsys
  role-switch flow (as followed by Linux __dwc3_set_mode()) pulses
  GCTL.CORESOFTRESET for long enough (>= 50 ms) for the internal clock
  domains to synchronize; newer releases do not need (and on some SoCs do
  not tolerate) it.
**/
STATIC
VOID
SetPortCapability (
  IN UINT32  Mode
  )
{
  UINT32  Gctl;

  if ((mIp == DWC3_IP_DWC3) || ((mIp == DWC3_IP_DWC31) && (mRevision < DWC31_REVISION_190A))) {
    Gctl = Dwc3Read (DWC3_GCTL);
    Dwc3Write (DWC3_GCTL, Gctl | DWC3_GCTL_CORESOFTRESET);
    gBS->Stall (TENSOR_G2_USB_CORESOFTRESET_HOLD_US);
    Dwc3Write (DWC3_GCTL, Gctl & ~DWC3_GCTL_CORESOFTRESET);
  }

  Gctl  = Dwc3Read (DWC3_GCTL);
  Gctl &= ~DWC3_GCTL_PRTCAPDIR_MASK;
  Gctl |= Mode << DWC3_GCTL_PRTCAPDIR_SHIFT;
  Dwc3Write (DWC3_GCTL, Gctl);
}

/**
  Put the Samsung USBCON block into host configuration. Saves the previous
  values for ExitBootServices().
**/
STATIC
VOID
ConfigureUsbConForHost (
  VOID
  )
{
  UINT32  Value;

  if (mPhyConBase == 0) {
    return;
  }

  mSavedUtmi     = PhyConRead (USBCON_UTMI);
  mSavedHsp      = PhyConRead (USBCON_HSP);
  mSavedLinkPort = PhyConRead (USBCON_LINK_PORT);
  mSaved         = TRUE;

  //
  // UTMI: no forced session/VBUS valid (those make the link behave as a
  // B-device), host pull-downs on D+ and D-, PHY not forced to sleep.
  // Matches phy_exynos_usb_v3p1_config_host_mode() [GS-PHY].
  //
  Value  = mSavedUtmi;
  Value &= ~(USBCON_UTMI_FORCE_BVALID | USBCON_UTMI_FORCE_VBUSVALID |
             USBCON_UTMI_FORCE_SUSPEND | USBCON_UTMI_FORCE_SLEEP);
  Value |= USBCON_UTMI_DP_PULLDOWN | USBCON_UTMI_DM_PULLDOWN;
  PhyConWrite (USBCON_UTMI, Value);

  //
  // HSP: VBUSVLDEXT doubles as the device D+ pull-up control on this PHY;
  // drop it and its select, as the downstream host-mode path does.
  //
  Value  = mSavedHsp;
  Value &= ~(USBCON_HSP_VBUSVLDEXTSEL | USBCON_HSP_VBUSVLDEXT);
  PhyConWrite (USBCON_HSP, Value);

  //
  // LINK_PORT: [GS201-DT] use_io_for_ovc = <0>, so the root hub over-current
  // inputs come from the HUB_PORT_SET_OCD bits, which must stay 0 or XhciDxe
  // would see a permanent over-current and port power would be cut.
  // Optionally tie off the SuperSpeed root port (see TensorG2Usb.h).
  //
  Value  = mSavedLinkPort;
  Value |= USBCON_LINK_PORT_HUB_PORT_SEL_OCD_U2 | USBCON_LINK_PORT_HUB_PORT_SEL_OCD_U3;
  Value &= ~(USBCON_LINK_PORT_HUB_PORT_SET_OCD_U2 | USBCON_LINK_PORT_HUB_PORT_SET_OCD_U3 |
             USBCON_LINK_PORT_HOST_U2_PORT_DISABLE);
  if (TENSOR_G2_USB_HOST_USB2_ONLY) {
    Value |= USBCON_LINK_PORT_HOST_U3_PORT_DISABLE;
  } else {
    Value &= ~USBCON_LINK_PORT_HOST_U3_PORT_DISABLE;
  }

  PhyConWrite (USBCON_LINK_PORT, Value);
}

/**
  Program the global registers that matter in host mode, following the
  downstream Exynos glue (dwc3_core_config(), dwc3_exynos_phy_setup(),
  dwc3_exynos_core_init(), dwc3_otg_set_host_mode()) [GS-DWC3]. Settings
  that only affect SuperSpeed link power management or vendor debug
  registers with undocumented bit fields are intentionally not reproduced.
**/
STATIC
VOID
ConfigureHostGlobals (
  VOID
  )
{
  UINT32  Value;

  //
  // PHY interfaces: keep the PHYs out of automatic suspend while UEFI polls
  // the controller (simplest and most robust; Linux turns SUSPHY on only
  // after its own init), enable utmi_sleep_n/l1_suspend_n signalling.
  //
  Value  = Dwc3Read (DWC3_GUSB2PHYCFG);
  Value &= ~(DWC3_GUSB2PHYCFG_SUSPHY | DWC3_GUSB2PHYCFG_PHYSOFTRST);
  Value |= DWC3_GUSB2PHYCFG_ENBLSLPM;
  Dwc3Write (DWC3_GUSB2PHYCFG, Value);

  Value  = Dwc3Read (DWC3_GUSB3PIPECTL);
  Value &= ~(DWC3_GUSB3PIPECTL_SUSPHY | DWC3_GUSB3PIPECTL_PHYSOFTRST);
  if (IsDwc31Within (DWC31_REVISION_180A, DWC31_REVISION_190A)) {
    Value &= ~(DWC3_GUSB3PIPECTL_DISRXDETINP3 | DWC3_GUSB3PIPECTL_RX_DETOPOLL);
  }

  Dwc3Write (DWC3_GUSB3PIPECTL, Value);

  //
  // AXI: fixed-length INCR16 (plus INCR8/INCR4 on DWC_usb31 1.80a-1.90a)
  // bursts, no undefined-length bursts in host mode, and "modifiable"
  // (normal non-cacheable) AXI cache attributes for all DMA. The latter is
  // consistent with registering the device as non-coherent.
  //
  Value  = Dwc3Read (DWC3_GSBUSCFG0);
  Value &= ~DWC3_GSBUSCFG0_INCRBRSTENA;
  Value |= DWC3_GSBUSCFG0_INCR16BRSTENA;
  if (IsDwc31Within (DWC31_REVISION_180A, DWC31_REVISION_190A)) {
    Value |= DWC3_GSBUSCFG0_INCR8BRSTENA | DWC3_GSBUSCFG0_INCR4BRSTENA;
  }

  if ((mIp != DWC3_IP_DWC3) || (mRevision >= DWC3_REVISION_220A)) {
    Value &= ~DWC3_GSBUSCFG0_REQINFO_MASK;
    Value |= DWC3_GSBUSCFG0_REQINFO_EXYNOS;
  }

  Dwc3Write (DWC3_GSBUSCFG0, Value);

  //
  // GUCTL: host IN auto-retry (Synopsys erratum workaround for SS bulk-IN,
  // set by both Linux and the Exynos glue), sparse control transfers
  // ([GS201-DT] enable_sprs_transfer = <1>), the maximum device timeout
  // ([GS201-DT] usb_host_device_timeout = <0x7ff>), and the 125 us ITP
  // interval reference-clock period for a 19.2 MHz ref_clk (52 ns) on
  // DWC_usb31 1.80a-1.90a, 0xF on 1.70a ([GS-DWC3]).
  //
  Value  = Dwc3Read (DWC3_GUCTL);
  Value |= DWC3_GUCTL_USBHSTINAUTORETRYEN | DWC3_GUCTL_SPRSCTRLTRANSEN;
  Value &= ~DWC3_GUCTL_DTOUT_MASK;
  Value |= TENSOR_G2_USB_HOST_DEVICE_TIMEOUT;
  if ((mIp == DWC3_IP_DWC31) && (mRevision == DWC31_REVISION_170A)) {
    Value &= ~DWC3_GUCTL_REFCLKPER_MASK;
    Value |= 0xFU << DWC3_GUCTL_REFCLKPER_SHIFT;
  } else if (IsDwc31Within (DWC31_REVISION_180A, DWC31_REVISION_190A)) {
    Value &= ~DWC3_GUCTL_REFCLKPER_MASK;
    Value |= (1000000000U / TENSOR_G2_USB_REFCLK_HZ) << DWC3_GUCTL_REFCLKPER_SHIFT;
  }

  Dwc3Write (DWC3_GUCTL, Value);

  //
  // GFLADJ (DWC_usb31 1.80a-1.90a, 19.2 MHz ref_clk): 240 MHz decrement
  // 12 + alternating +1 (240 / 19.2 = 12.5), ref_clk for SOF/ITP in LPM,
  // and the 30 MHz FLADJ field selected from this register. Unlike the
  // downstream code the 30 MHz FLADJ value itself is left as found.
  //
  if (IsDwc31Within (DWC31_REVISION_180A, DWC31_REVISION_190A)) {
    Value  = Dwc3Read (DWC3_GFLADJ);
    Value &= ~(DWC3_GFLADJ_240MHZDECR_MASK | DWC3_GFLADJ_REFCLK_FLADJ_MASK);
    Value |= ((240000000U / TENSOR_G2_USB_REFCLK_HZ) << DWC3_GFLADJ_240MHZDECR_SHIFT);
    if ((240000000U % TENSOR_G2_USB_REFCLK_HZ) != 0) {
      Value |= DWC3_GFLADJ_240MHZDECR_PLS1;
    } else {
      Value &= ~DWC3_GFLADJ_240MHZDECR_PLS1;
    }

    Value |= DWC3_GFLADJ_REFCLK_LPM_SEL | DWC3_GFLADJ_30MHZ_SDBND_SEL;
    Dwc3Write (DWC3_GFLADJ, Value);
  }

  //
  // GCTL: SOF/ITP from the UTMI/PIPE clock ([GS201-DT] adj-sof-accuracy = 0,
  // no u2-freeclk-exists quirk).
  //
  Dwc3Write (DWC3_GCTL, Dwc3Read (DWC3_GCTL) & ~DWC3_GCTL_SOFITPSYNC);
}

/**
  Sanity-check the xHCI capability registers after the switch to host mode.
**/
STATIC
BOOLEAN
XhciLooksValid (
  VOID
  )
{
  UINT32  Cap;
  UINT8   CapLength;
  UINT16  HciVersion;

  Cap        = MmioRead32 (mDwc3Base + XHCI_CAPLENGTH);
  CapLength  = (UINT8)Cap;
  HciVersion = (UINT16)(Cap >> 16);

  DEBUG ((
    DEBUG_INFO,
    "TensorG2Usb: xHCI CAPLENGTH=0x%x HCIVERSION=0x%04x HCSPARAMS1=0x%08x\n",
    CapLength,
    HciVersion,
    MmioRead32 (mDwc3Base + XHCI_HCSPARAMS1)
    ));

  return (CapLength >= 0x20) && (CapLength < 0x100) && (HciVersion >= 0x0096) && (HciVersion < 0x0200);
}

/**
  Halt the xHC if it is still running.
**/
STATIC
VOID
HaltXhci (
  VOID
  )
{
  UINTN   OpBase;
  UINT32  UsbCmd;

  OpBase = mDwc3Base + (MmioRead32 (mDwc3Base + XHCI_CAPLENGTH) & 0xFF);
  UsbCmd = MmioRead32 (OpBase + XHCI_OP_USBCMD);
  if ((UsbCmd & XHCI_USBCMD_RS) != 0) {
    MmioWrite32 (OpBase + XHCI_OP_USBCMD, UsbCmd & ~XHCI_USBCMD_RS);
  }

  PollRegister (
    OpBase + XHCI_OP_USBSTS,
    XHCI_USBSTS_HCH,
    XHCI_USBSTS_HCH,
    TENSOR_G2_USB_XHCI_HALT_TIMEOUT_US
    );
}

/**
  Return the controller to device mode (DCTL.RUN_STOP stays 0, so nothing
  is presented to a USB host) and restore the USBCON registers saved at
  entry. Used at ExitBootServices() and when host bring-up fails.
**/
STATIC
VOID
RestoreDeviceMode (
  VOID
  )
{
  SetPortCapability (DWC3_GCTL_PRTCAP_DEVICE);

  if (mSaved) {
    PhyConWrite (USBCON_LINK_PORT, mSavedLinkPort);
    PhyConWrite (USBCON_HSP, mSavedHsp);
    PhyConWrite (USBCON_UTMI, mSavedUtmi);
  }
}

/**
  Bring the DWC3 up in host mode.
**/
STATIC
EFI_STATUS
HostModeInit (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      PrtCap;

  Status = IdentifyCore ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  DumpState ("at entry");

  PrtCap = DWC3_GCTL_PRTCAP (Dwc3Read (DWC3_GCTL));
  if (PrtCap != DWC3_GCTL_PRTCAP_HOST) {
    Status = QuiesceDeviceController ();
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  ConfigureUsbConForHost ();

  if (PrtCap != DWC3_GCTL_PRTCAP_HOST) {
    SetPortCapability (DWC3_GCTL_PRTCAP_HOST);
  }

  ConfigureHostGlobals ();

  DumpState ("host mode");

  if (DWC3_GCTL_PRTCAP (Dwc3Read (DWC3_GCTL)) != DWC3_GCTL_PRTCAP_HOST) {
    DEBUG ((DEBUG_ERROR, "TensorG2Usb: GCTL.PRTCAPDIR did not switch to host\n"));
    return EFI_DEVICE_ERROR;
  }

  if (!XhciLooksValid ()) {
    DEBUG ((DEBUG_ERROR, "TensorG2Usb: xHCI capability registers look invalid\n"));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Ask the VBUS provider to source 5 V. On EFI_NOT_READY (no port partner
  yet), arm the periodic retry timer.
**/
STATIC
VOID
TryEnableVbus (
  VOID
  )
{
  EFI_STATUS  Status;

  if ((mVbus == NULL) || mVbusEnabled || mExiting || !mHostActive) {
    return;
  }

  Status = mVbus->SetVbus (mVbus, TRUE);
  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "TensorG2Usb: VBUS enabled\n"));
    mVbusEnabled = TRUE;
    if (mVbusRetryEvent != NULL) {
      gBS->SetTimer (mVbusRetryEvent, TimerCancel, 0);
    }

    return;
  }

  if ((Status == EFI_NOT_READY) && (mVbusRetryEvent != NULL) &&
      (TENSOR_G2_USB_VBUS_RETRY_PERIOD_MS != 0))
  {
    DEBUG ((DEBUG_INFO, "TensorG2Usb: VBUS not enabled yet (%r), will retry\n", Status));
    gBS->SetTimer (
           mVbusRetryEvent,
           TimerPeriodic,
           EFI_TIMER_PERIOD_MILLISECONDS (TENSOR_G2_USB_VBUS_RETRY_PERIOD_MS)
           );
    return;
  }

  //
  // Not fatal: an externally powered hub / power-injecting OTG cable still
  // works without the phone sourcing VBUS.
  //
  DEBUG ((DEBUG_WARN, "TensorG2Usb: SetVbus(TRUE) failed: %r, continuing without VBUS\n", Status));
  if (mVbusRetryEvent != NULL) {
    gBS->SetTimer (mVbusRetryEvent, TimerCancel, 0);
  }
}

STATIC
VOID
EFIAPI
VbusRetryNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  TryEnableVbus ();
}

/**
  Protocol notify: the VBUS provider was installed after this driver ran.
**/
STATIC
VOID
EFIAPI
VbusProtocolNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;
  VOID        *Interface;

  if (mVbus != NULL) {
    return;
  }

  Status = gBS->LocateProtocol (&gTensorG2UsbVbusProtocolGuid, mVbusRegistration, &Interface);
  if (EFI_ERROR (Status)) {
    return;
  }

  mVbus = (TENSOR_G2_USB_VBUS_PROTOCOL *)Interface;
  DEBUG ((DEBUG_INFO, "TensorG2Usb: VBUS protocol revision 0x%x appeared\n", mVbus->Revision));
  gBS->CloseEvent (Event);
  mVbusNotifyEvent = NULL;

  //
  // The xHCI controller may already be registered; a later VBUS turn-on is
  // picked up by root-port connect detection.
  //
  TryEnableVbus ();
}

/**
  ExitBootServices(): stop sourcing VBUS, halt the xHC and hand the OS the
  controller in device mode, as ABL did. Runs at TPL_CALLBACK, i.e. after
  XhciDxe's TPL_NOTIFY handler has already halted the host controller.
  Must not allocate or free memory.
**/
STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  mExiting = TRUE;

  if (mVbusRetryEvent != NULL) {
    gBS->SetTimer (mVbusRetryEvent, TimerCancel, 0);
  }

  if (mVbusEnabled && (mVbus != NULL)) {
    Status = mVbus->SetVbus (mVbus, FALSE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "TensorG2Usb: SetVbus(FALSE) failed: %r\n", Status));
    }

    mVbusEnabled = FALSE;
  }

  if (!mHostActive) {
    return;
  }

  HaltXhci ();

  if (TENSOR_G2_USB_RESTORE_DEVICE_MODE_ON_EXIT) {
    RestoreDeviceMode ();
  }

  mHostActive = FALSE;
}

/**
  Driver entry point.

  @retval EFI_SUCCESS   The controller is in host mode and registered.
  @retval other         Bring-up failed; the controller was left alone or
                        returned to device mode.
**/
EFI_STATUS
EFIAPI
TensorG2UsbDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *Interface;

  mDwc3Base   = (UINTN)TENSOR_G2_USB_DWC3_BASE;
  mPhyConBase = (UINTN)TENSOR_G2_USB_PHYCON_BASE;

  Status = HostModeInit ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "TensorG2Usb: host mode bring-up failed: %r\n", Status));
    if (mIp != 0) {
      //
      // The xHC was never started; just undo the role switch (device mode,
      // RUN_STOP = 0) and the USBCON changes, if any were made.
      //
      RestoreDeviceMode ();
    }

    return Status;
  }

  mHostActive = TRUE;

  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &mExitBootServicesEvent
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  VbusRetryNotify,
                  NULL,
                  &mVbusRetryEvent
                  );
  if (EFI_ERROR (Status)) {
    mVbusRetryEvent = NULL;
  }

  //
  // VBUS: no depex on the provider. Use it now if it is already there,
  // otherwise turn VBUS on whenever it gets installed.
  //
  Status = gBS->LocateProtocol (&gTensorG2UsbVbusProtocolGuid, NULL, &Interface);
  if (!EFI_ERROR (Status)) {
    mVbus = (TENSOR_G2_USB_VBUS_PROTOCOL *)Interface;
    TryEnableVbus ();
    if (mVbusEnabled) {
      gBS->Stall (TENSOR_G2_USB_VBUS_SETTLE_US);
    }
  } else {
    DEBUG ((DEBUG_INFO, "TensorG2Usb: no VBUS protocol yet, waiting for it\n"));
    mVbusNotifyEvent = EfiCreateProtocolNotifyEvent (
                         &gTensorG2UsbVbusProtocolGuid,
                         TPL_CALLBACK,
                         VbusProtocolNotify,
                         NULL,
                         &mVbusRegistration
                         );
  }

  Status = RegisterNonDiscoverableMmioDevice (
             NonDiscoverableDeviceTypeXhci,
             TENSOR_G2_USB_DMA_COHERENT ?
             NonDiscoverableDeviceDmaTypeCoherent :
             NonDiscoverableDeviceDmaTypeNonCoherent,
             NULL,
             NULL,
             1,
             mDwc3Base,
             (UINTN)TENSOR_G2_USB_DWC3_SIZE
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "TensorG2Usb: failed to register xHCI: %r\n", Status));
    //
    // Leave the events in place: OnExitBootServices() still restores the
    // device-mode state and turns VBUS off.
    //
    return EFI_SUCCESS;
  }

  DEBUG ((
    DEBUG_INFO,
    "TensorG2Usb: xHCI at 0x%lx registered (%a DMA, %a)\n",
    (UINT64)mDwc3Base,
    TENSOR_G2_USB_DMA_COHERENT ? "coherent" : "non-coherent",
    TENSOR_G2_USB_HOST_USB2_ONLY ? "USB 2.0 only" : "USB 2.0 + SuperSpeed"
    ));

  return EFI_SUCCESS;
}
