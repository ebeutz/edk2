/** @file
  Private definitions for the Google Tensor G2 (gs201) USB host bring-up
  driver: platform constants, Synopsys DWC_usb3/DWC_usb31 global registers
  and the Samsung "USBCON" link-control block that sits in front of the
  DWC3 core.

  Sources for the values (facts only, no code was copied):
  [GS201-DT]   https://android.googlesource.com/kernel/devices/google/gs201/+/refs/heads/android-gs-lynx-6.1-android16/dts/gs201.dtsi
               udc: usb@11210000 ("samsung,exynos9-dwusb") with child
               dwc3 (dr_mode = "peripheral", no "dma-coherent"),
               usb_host_device_timeout = <0x7ff>, enable_sprs_transfer = <1>,
               usbdrd_phy0: phy@11200000 ("samsung,exynos-usbdrd-phy",
               phy_version = <0x301>, is_not_vbus_pad = <1>,
               use_io_for_ovc = <0>, phy_ref_clock = <19200000>).
  [GS-PHY]     https://android.googlesource.com/kernel/google-modules/soc/gs/+/refs/heads/android-gs-lynx-6.1-android16/drivers/phy/samsung/phy-exynos-usb3p1-reg.h
               (USBCON register layout) and phy-exynos-usb3p1.c
               (phy_exynos_usb_v3p1_config_host_mode()).
  [GS-DWC3]    .../drivers/usb/dwc3/dwc3-exynos.c (dwc3_core_config(),
               dwc3_exynos_core_init()) and dwc3-exynos-otg.c
               (dwc3_otg_set_host_mode()).
  [DWC3-LINUX] Linux drivers/usb/dwc3/core.h (register offsets/bit numbers
               of the Synopsys IP, which are hardware facts).

  Nothing in this file has been validated on real hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// ---------------------------------------------------------------------------
// Platform configuration.
//
// TODO: these should become PCDs in TensorG2Pkg.dec (this driver may not
// edit the DEC). Suggested names are given next to each value.
// ---------------------------------------------------------------------------
//

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbDwc3Base / PcdUsbDwc3Size
// DWC3 (USB 3.1 DRD) register window. xHCI capability registers start at
// offset 0, the DWC3 global registers at +0xC100. [GS201-DT] usb@11210000.
//
#define TENSOR_G2_USB_DWC3_BASE  0x11210000ULL
#define TENSOR_G2_USB_DWC3_SIZE  0x10000

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbPhyConBase
// Samsung USBCON link/PHY control block (first "reg" of usbdrd_phy0).
// 0 = never touch it (DWC3-only reconfiguration).
//
#define TENSOR_G2_USB_PHYCON_BASE  0x11200000ULL

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbHostUsb2Only (BOOLEAN)
// TRUE: tie off the xHCI SuperSpeed root port (USBCON LINK_PORT
// HOST_U3_PORT_DISABLE) so that only the USB 2.0 port is used. The USB-C
// SuperSpeed lane orientation is selected by the Type-C port controller
// (CC polarity) and the USB/DP combo PHY needs a calibration sequence that
// this driver does not implement, so SuperSpeed is unlikely to work.
// USB 3 devices fall back to High-Speed.
//
#define TENSOR_G2_USB_HOST_USB2_ONLY  TRUE

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbDmaCoherent (BOOLEAN)
// [GS201-DT] has no "dma-coherent" on the USB nodes (unlike UFS), so the
// controller is registered as non-coherent: NonDiscoverablePciDeviceDxe then
// hands XhciDxe uncached common buffers and does cache maintenance on maps.
//
#define TENSOR_G2_USB_DMA_COHERENT  FALSE

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbVbusSettleUs (UINT32)
// Delay between enabling VBUS through TENSOR_G2_USB_VBUS_PROTOCOL and
// registering the xHCI controller.
//
#define TENSOR_G2_USB_VBUS_SETTLE_US  (100 * 1000)

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbVbusRetryPeriodMs (UINT32)
// If SetVbus(TRUE) returns EFI_NOT_READY (no port partner yet), retry with
// this period until it succeeds or ExitBootServices(). 0 = do not retry.
//
#define TENSOR_G2_USB_VBUS_RETRY_PERIOD_MS  1000

//
// gTensorG2PkgTokenSpaceGuid.PcdUsbRestoreDeviceModeOnExit (BOOLEAN)
// At ExitBootServices(), halt xHCI, restore the USBCON registers saved at
// entry and put the DWC3 back into device mode (as ABL left it) so that the
// OS starts from the state it expects.
//
#define TENSOR_G2_USB_RESTORE_DEVICE_MODE_ON_EXIT  TRUE

//
// Reference clock of the DWC3 (MUX_HSI0_USB20_REF). [GS201-DT]
// phy_ref_clock = <19200000>. Only used to log/derive the GUCTL.REFCLKPER
// and GFLADJ values below, which [GS-DWC3] hard-codes for DWC_usb31
// 1.80a..1.90a.
//
#define TENSOR_G2_USB_REFCLK_HZ  19200000U

//
// ---------------------------------------------------------------------------
// Synopsys DWC_usb3x global/device registers (offsets from the controller
// base, i.e. including the 0xC100 globals offset). [DWC3-LINUX]
// ---------------------------------------------------------------------------
//
#define DWC3_GSBUSCFG0    0xC100
#define DWC3_GSBUSCFG1    0xC104
#define DWC3_GCTL         0xC110
#define DWC3_GSTS         0xC118
#define DWC3_GUCTL1       0xC11C
#define DWC3_GSNPSID      0xC120
#define DWC3_GUCTL        0xC12C
#define DWC3_GHWPARAMS0   0xC140
#define DWC3_GHWPARAMS1   0xC144
#define DWC3_GHWPARAMS3   0xC14C
#define DWC3_GDBGLTSSM    0xC164
#define DWC3_VER_NUMBER   0xC1A0
#define DWC3_VER_TYPE     0xC1A4
#define DWC3_GUSB2PHYCFG  0xC200
#define DWC3_GUSB3PIPECTL 0xC2C0
#define DWC3_GFLADJ       0xC630

#define DWC3_GEVNTADRLO(n)  (0xC400 + (n) * 0x10)
#define DWC3_GEVNTADRHI(n)  (0xC404 + (n) * 0x10)
#define DWC3_GEVNTSIZ(n)    (0xC408 + (n) * 0x10)
#define DWC3_GEVNTCOUNT(n)  (0xC40C + (n) * 0x10)

#define DWC3_DCFG    0xC700
#define DWC3_DCTL    0xC704
#define DWC3_DEVTEN  0xC708
#define DWC3_DSTS    0xC70C

//
// GSNPSID: upper 16 bits identify the IP. DWC_usb3 puts the release in the
// low half; DWC_usb31/32 report it in VER_NUMBER (ASCII, e.g. "190*").
//
#define DWC3_GSNPSID_IP(x)      ((x) >> 16)
#define DWC3_IP_DWC3            0x5533
#define DWC3_IP_DWC31           0x3331
#define DWC3_IP_DWC32           0x3332
#define DWC3_REVISION_220A      0x5533220AU
#define DWC31_REVISION_170A     0x3137302AU
#define DWC31_REVISION_180A     0x3138302AU
#define DWC31_REVISION_190A     0x3139302AU

#define DWC3_GSBUSCFG0_INCRBRSTENA   BIT0
#define DWC3_GSBUSCFG0_INCR4BRSTENA  BIT1
#define DWC3_GSBUSCFG0_INCR8BRSTENA  BIT2
#define DWC3_GSBUSCFG0_INCR16BRSTENA BIT3
#define DWC3_GSBUSCFG0_REQINFO_MASK  0xFFFF0000U
//
// [GS-DWC3]: DESWRREQINFO/DATWRREQINFO/DESRDREQINFO/DATRDREQINFO = 2 each,
// i.e. AXI AxCACHE "modifiable" (normal non-cacheable) for all DMA.
//
#define DWC3_GSBUSCFG0_REQINFO_EXYNOS  0x22220000U

#define DWC3_GCTL_DSBLCLKGTNG    BIT0
#define DWC3_GCTL_SOFITPSYNC     BIT10
#define DWC3_GCTL_CORESOFTRESET  BIT11
#define DWC3_GCTL_PRTCAPDIR_SHIFT  12
#define DWC3_GCTL_PRTCAPDIR_MASK   (0x3U << DWC3_GCTL_PRTCAPDIR_SHIFT)
#define DWC3_GCTL_PRTCAP_HOST      1U
#define DWC3_GCTL_PRTCAP_DEVICE    2U
#define DWC3_GCTL_PRTCAP_OTG       3U
#define DWC3_GCTL_PRTCAP(x)        (((x) & DWC3_GCTL_PRTCAPDIR_MASK) >> DWC3_GCTL_PRTCAPDIR_SHIFT)

#define DWC3_GUCTL_DTOUT_MASK           0x7FFU
#define DWC3_GUCTL_USBHSTINAUTORETRYEN  BIT14
#define DWC3_GUCTL_SPRSCTRLTRANSEN      BIT17
#define DWC3_GUCTL_REFCLKPER_SHIFT      22
#define DWC3_GUCTL_REFCLKPER_MASK       (0x3FFU << DWC3_GUCTL_REFCLKPER_SHIFT)
//
// [GS201-DT] usb_host_device_timeout = <0x7ff> /* Max value */
//
#define TENSOR_G2_USB_HOST_DEVICE_TIMEOUT  0x7FFU

#define DWC3_GHWPARAMS1_NUM_INT(x)  (((x) >> 15) & 0x3F)

#define DWC3_GUSB2PHYCFG_SUSPHY     BIT6
#define DWC3_GUSB2PHYCFG_ENBLSLPM   BIT8
#define DWC3_GUSB2PHYCFG_PHYSOFTRST BIT31

#define DWC3_GUSB3PIPECTL_RX_DETOPOLL   BIT8
#define DWC3_GUSB3PIPECTL_SUSPHY        BIT17
#define DWC3_GUSB3PIPECTL_DISRXDETINP3  BIT28
#define DWC3_GUSB3PIPECTL_PHYSOFTRST    BIT31

#define DWC3_GFLADJ_30MHZ_SDBND_SEL      BIT7
#define DWC3_GFLADJ_REFCLK_FLADJ_MASK    (0x3FFFU << 8)
#define DWC3_GFLADJ_REFCLK_LPM_SEL       BIT23
#define DWC3_GFLADJ_240MHZDECR_SHIFT     24
#define DWC3_GFLADJ_240MHZDECR_MASK      (0x7FU << DWC3_GFLADJ_240MHZDECR_SHIFT)
#define DWC3_GFLADJ_240MHZDECR_PLS1      BIT31

#define DWC3_GEVNTSIZ_INTMASK  BIT31

#define DWC3_DCTL_RUN_STOP  BIT31
#define DWC3_DCTL_CSFTRST   BIT30

#define DWC3_DSTS_DEVCTRLHLT  BIT22

//
// xHCI capability/operational registers (offsets from the controller base).
//
#define XHCI_CAPLENGTH       0x00
#define XHCI_HCSPARAMS1      0x04
#define XHCI_OP_USBCMD       0x00
#define XHCI_OP_USBSTS       0x04
#define XHCI_USBCMD_RS       BIT0
#define XHCI_USBCMD_HCRST    BIT1
#define XHCI_USBSTS_HCH      BIT0
#define XHCI_USBSTS_CNR      BIT11

//
// ---------------------------------------------------------------------------
// Samsung USBCON link/PHY control block (USBCON version 0x301 on gs201).
// [GS-PHY] phy-exynos-usb3p1-reg.h
// ---------------------------------------------------------------------------
//
#define USBCON_CTRL_VER   0x00
#define USBCON_LINK_CTRL  0x04
#define USBCON_LINK_PORT  0x08
#define USBCON_CLKRST     0x20
#define USBCON_UTMI       0x50
#define USBCON_HSP        0x54

#define USBCON_LINK_CTRL_PIPE3_FORCE_EN  BIT16

#define USBCON_LINK_PORT_HUB_PORT_SEL_OCD_U2   BIT2
#define USBCON_LINK_PORT_HUB_PORT_SEL_OCD_U3   BIT3
#define USBCON_LINK_PORT_HUB_PORT_SET_OCD_U2   BIT4
#define USBCON_LINK_PORT_HUB_PORT_SET_OCD_U3   BIT5
#define USBCON_LINK_PORT_HOST_U2_PORT_DISABLE  BIT8
#define USBCON_LINK_PORT_HOST_U3_PORT_DISABLE  BIT9

#define USBCON_UTMI_FORCE_SLEEP       BIT0
#define USBCON_UTMI_FORCE_SUSPEND     BIT1
#define USBCON_UTMI_DM_PULLDOWN       BIT2
#define USBCON_UTMI_DP_PULLDOWN       BIT3
#define USBCON_UTMI_FORCE_BVALID      BIT4
#define USBCON_UTMI_FORCE_VBUSVALID   BIT5

#define USBCON_HSP_VBUSVLDEXT     BIT12
#define USBCON_HSP_VBUSVLDEXTSEL  BIT13

//
// Timeouts.
//
#define TENSOR_G2_USB_HALT_TIMEOUT_US        (500 * 1000)
#define TENSOR_G2_USB_CSFTRST_TIMEOUT_US     (1000 * 1000)
#define TENSOR_G2_USB_CORESOFTRESET_HOLD_US  (100 * 1000)
#define TENSOR_G2_USB_XHCI_HALT_TIMEOUT_US   (20 * 1000)
#define TENSOR_G2_USB_POLL_INTERVAL_US       100
