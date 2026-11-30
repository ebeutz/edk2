/** @file
  Private definitions for the DWC3 peripheral-mode driver that produces
  EFI_USBFN_IO_PROTOCOL on Google Tensor G2 (gs201).

  Register offsets and bit positions are those of the Synopsys DWC_usb3x IP
  as documented in Linux drivers/usb/dwc3/core.h and gadget.h (used as a
  reference for hardware facts only), and of the Samsung USBCON block from
  Google's gs201 kernel (phy-exynos-usb3p1-reg.h). See TensorG2UsbDxe for the
  full source list. Nothing here has been validated on real hardware.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

//
// ---------------------------------------------------------------------------
// Platform configuration. TODO: should become TensorG2Pkg PCDs (shared with
// TensorG2UsbDxe: PcdUsbDwc3Base, PcdUsbPhyConBase).
// ---------------------------------------------------------------------------
//
#define DWC3_DEV_BASE         0x11210000ULL     // [GS201-DT] usb@11210000
#define DWC3_DEV_PHYCON_BASE  0x11200000ULL     // [GS201-DT] phy@11200000, 0 = do not touch

//
// Identification returned by GetVendorIdProductId() and GetDeviceInfo().
// This is community firmware, not a Google product, so it does not use
// Google's vendor ID. The defaults are the IDs of the Linux USB
// "File-backed Storage Gadget" (0x0525:0xA4A5), which host operating systems
// bind to their generic mass-storage drivers; they are meant for development
// use. A product that ships this should use IDs it owns.
//
#define DWC3_DEV_VENDOR_ID          0x0525
#define DWC3_DEV_PRODUCT_ID         0xA4A5
#define DWC3_DEV_MANUFACTURER       L"EDK II"
#define DWC3_DEV_PRODUCT            L"Pixel 7a UEFI"
#define DWC3_DEV_SERIAL_FALLBACK    L"0000000000000001"
#define DWC3_DEV_SERIAL_MAX_CHARS   63

//
// Largest transfer accepted by Transfer() (GetMaxTransferSize()).
//
#ifndef DWC3_DEV_MAX_TRANSFER_BYTES
#define DWC3_DEV_MAX_TRANSFER_BYTES  SIZE_16MB
#endif

//
// Largest buffer one TRB describes. TRB BUFSIZ is 24 bits; this is kept a
// multiple of every possible bulk wMaxPacketSize (64/512/1024) so that only
// the last data TRB of an OUT transfer can be packet-unaligned.
//
#ifndef DWC3_DEV_TRB_MAX_BYTES
#define DWC3_DEV_TRB_MAX_BYTES  0x00FFF000U
#endif

//
// TRBs per non-control physical endpoint: enough data TRBs for the largest
// transfer plus one extra TRB (OUT packet padding or IN zero-length packet).
//
#define DWC3_DEV_TRBS_PER_EP  \
  (((DWC3_DEV_MAX_TRANSFER_BYTES) + (DWC3_DEV_TRB_MAX_BYTES) - 1) / (DWC3_DEV_TRB_MAX_BYTES) + 1)

//
// DWC3 physical endpoints (2 per USB endpoint number).
//
#define DWC3_DEV_PHYS_EPS  32

//
// Size of the EP0 data-stage buffer. Control requests with a longer data
// stage are refused (stalled for standard requests, EFI_INVALID_PARAMETER
// for Transfer() on endpoint 0).
//
#define DWC3_DEV_EP0_BUF_BYTES  4096

//
// Scratch buffer used for OUT padding and IN zero-length TRBs. Must be at
// least the largest bulk wMaxPacketSize.
//
#define DWC3_DEV_SCRATCH_BYTES  1024

//
// Event buffer size in bytes (4-byte events).
//
#define DWC3_DEV_EVENT_BUF_BYTES  4096

//
// Configurations accepted from ConfigureEnableEndpoints().
//
#define DWC3_DEV_MAX_CONFIGS  4

//
// EventHandler() message queue. Hardware events are only consumed while at
// least DWC3_DEV_MSG_HEADROOM entries are free (one hardware event can
// produce a bus message plus one aborted transfer per endpoint).
//
#define DWC3_DEV_MSG_QUEUE     128
#define DWC3_DEV_MSG_HEADROOM  (DWC3_DEV_PHYS_EPS + 4)

//
// ---------------------------------------------------------------------------
// DWC_usb3x registers (offsets from the controller base).
// ---------------------------------------------------------------------------
//
#define DWC3_GCTL           0xC110
#define DWC3_GSNPSID        0xC120
#define DWC3_GHWPARAMS1     0xC144
#define DWC3_GHWPARAMS3     0xC14C
#define DWC3_VER_NUMBER     0xC1A0
#define DWC3_GUSB2PHYCFG    0xC200
#define DWC3_GUSB3PIPECTL   0xC2C0
#define DWC3_GEVNTADRLO(n)  (0xC400 + (n) * 0x10)
#define DWC3_GEVNTADRHI(n)  (0xC404 + (n) * 0x10)
#define DWC3_GEVNTSIZ(n)    (0xC408 + (n) * 0x10)
#define DWC3_GEVNTCOUNT(n)  (0xC40C + (n) * 0x10)
#define DWC3_DCFG           0xC700
#define DWC3_DCTL           0xC704
#define DWC3_DEVTEN         0xC708
#define DWC3_DSTS           0xC70C
#define DWC3_DALEPENA       0xC720
#define DWC3_DEPCMDPAR2(n)  (0xC800 + (n) * 0x10)
#define DWC3_DEPCMDPAR1(n)  (0xC804 + (n) * 0x10)
#define DWC3_DEPCMDPAR0(n)  (0xC808 + (n) * 0x10)
#define DWC3_DEPCMD(n)      (0xC80C + (n) * 0x10)

#define DWC3_IP_DWC3         0x5533
#define DWC3_IP_DWC31        0x3331
#define DWC3_IP_DWC32        0x3332
#define DWC3_REVISION_230A   0x5533230AU
#define DWC31_REVISION_180A  0x3138302AU
#define DWC31_REVISION_190A  0x3139302AU

#define DWC3_GCTL_CORESOFTRESET    BIT11
#define DWC3_GCTL_PRTCAPDIR_SHIFT  12
#define DWC3_GCTL_PRTCAPDIR_MASK   (0x3U << DWC3_GCTL_PRTCAPDIR_SHIFT)
#define DWC3_GCTL_PRTCAP_DEVICE    2U

#define DWC3_GHWPARAMS1_NUM_INT(x)     (((x) >> 15) & 0x3F)
#define DWC3_GHWPARAMS3_NUM_EPS(x)     (((x) >> 12) & 0x3F)
#define DWC3_GHWPARAMS3_NUM_IN_EPS(x)  (((x) >> 18) & 0x1F)

#define DWC3_GUSB2PHYCFG_SUSPHY    BIT6
#define DWC3_GUSB2PHYCFG_ENBLSLPM  BIT8
#define DWC3_GUSB3PIPECTL_SUSPHY   BIT17

#define DWC3_GEVNTSIZ_INTMASK  BIT31
#define DWC3_GEVNTCOUNT_MASK   0xFFFFU

#define DWC3_DCFG_SPEED_MASK     0x7U
#define DWC3_DCFG_HIGHSPEED      0x0U
#define DWC3_DCFG_DEVADDR_SHIFT  3
#define DWC3_DCFG_DEVADDR_MASK   (0x7FU << DWC3_DCFG_DEVADDR_SHIFT)
#define DWC3_DCFG_LPM_CAP        BIT22

#define DWC3_DCTL_RUN_STOP          BIT31
#define DWC3_DCTL_CSFTRST           BIT30
#define DWC3_DCTL_ULSTCHNGREQ_MASK  (0xFU << 5)

#define DWC3_DEVTEN_DISCONNEVTEN    BIT0
#define DWC3_DEVTEN_USBRSTEN        BIT1
#define DWC3_DEVTEN_CONNECTDONEEN   BIT2
#define DWC3_DEVTEN_WKUPEVTEN       BIT4
#define DWC3_DEVTEN_U3L2L1SUSPEN    BIT6
#define DWC3_DEVTEN_EVNTOVERFLOWEN  BIT11

#define DWC3_DSTS_CONNECTSPD       0x7U
#define DWC3_DSTS_HIGHSPEED        0U
#define DWC3_DSTS_FULLSPEED        1U
#define DWC3_DSTS_LOWSPEED         2U
#define DWC3_DSTS_FULLSPEED_48     3U
#define DWC3_DSTS_SUPERSPEED       4U
#define DWC3_DSTS_SUPERSPEED_PLUS  5U
#define DWC3_DSTS_DEVCTRLHLT       BIT22

//
// Link states reported in device events (USB 2.0 meaning).
//
#define DWC3_LINK_STATE_U3      0x3   // L2: suspend
#define DWC3_LINK_STATE_RESUME  0xF

//
// Endpoint commands.
//
#define DWC3_DEPCMD_SETEPCONFIG        0x01U
#define DWC3_DEPCMD_SETTRANSFRESOURCE  0x02U
#define DWC3_DEPCMD_SETSTALL           0x04U
#define DWC3_DEPCMD_CLEARSTALL         0x05U
#define DWC3_DEPCMD_STARTTRANSFER      0x06U
#define DWC3_DEPCMD_ENDTRANSFER        0x08U
#define DWC3_DEPCMD_DEPSTARTCFG        0x09U
#define DWC3_DEPCMD_TYPE_MASK          0x0FU
#define DWC3_DEPCMD_CMDIOC             BIT8
#define DWC3_DEPCMD_CMDACT             BIT10
#define DWC3_DEPCMD_HIPRI_FORCERM      BIT11
#define DWC3_DEPCMD_STATUS(x)          (((x) >> 12) & 0xF)
#define DWC3_DEPCMD_PARAM(x)           ((UINT32)(x) << 16)
#define DWC3_DEPCMD_GET_RSC_IDX(x)     (((x) >> 16) & 0x7F)

//
// DEPCFG (Set Endpoint Configuration) parameters.
//
#define DWC3_DEPCFG_EP_TYPE(n)          (((UINT32)(n) & 0x3) << 1)
#define DWC3_DEPCFG_MAX_PACKET_SIZE(n)  (((UINT32)(n) & 0x7FF) << 3)
#define DWC3_DEPCFG_FIFO_NUMBER(n)      (((UINT32)(n) & 0x1F) << 17)
#define DWC3_DEPCFG_ACTION_INIT         (0U << 30)
#define DWC3_DEPCFG_ACTION_MODIFY       (2U << 30)
#define DWC3_DEPCFG_XFER_COMPLETE_EN    BIT8
#define DWC3_DEPCFG_XFER_NOT_READY_EN   BIT10
#define DWC3_DEPCFG_EP_NUMBER(n)        (((UINT32)(n) & 0x1F) << 25)

#define DWC3_EP_TYPE_CONTROL  0
#define DWC3_EP_TYPE_BULK     2

//
// Events.
//
#define DWC3_EVENT_IS_DEVSPEC     BIT0
#define DWC3_EVENT_DEV_SPECIFIC(e)  (((e) >> 1) & 0x7F)
#define DWC3_DEVT_TYPE(e)         (((e) >> 8) & 0xF)
#define DWC3_DEVT_INFO(e)         (((e) >> 16) & 0x1FF)
#define DWC3_DEVT_DISCONNECT      0
#define DWC3_DEVT_RESET           1
#define DWC3_DEVT_CONNECT_DONE    2
#define DWC3_DEVT_LINK_CHANGE     3
#define DWC3_DEVT_WAKEUP          4
#define DWC3_DEVT_SUSPEND         6
#define DWC3_DEVT_OVERFLOW        11

#define DWC3_DEPEVT_EP(e)                  (((e) >> 1) & 0x1F)
#define DWC3_DEPEVT_TYPE(e)                (((e) >> 6) & 0xF)
#define DWC3_DEPEVT_STATUS(e)              (((e) >> 12) & 0xF)
#define DWC3_DEPEVT_XFERCOMPLETE           1
#define DWC3_DEPEVT_XFERNOTREADY           3
#define DWC3_DEPEVT_EPCMDCMPLT             7
#define DWC3_DEPEVT_STATUS_BUSERR          BIT0
#define DWC3_DEPEVT_STATUS_SHORT           BIT1
#define DWC3_DEPEVT_STATUS_CONTROL_DATA    1
#define DWC3_DEPEVT_STATUS_CONTROL_STATUS  2

//
// Transfer Request Block.
//
typedef struct {
  UINT32    BufferLow;
  UINT32    BufferHigh;
  UINT32    Size;
  UINT32    Control;
} DWC3_TRB;

#define DWC3_TRB_SIZE_MASK           0x00FFFFFFU
#define DWC3_TRB_CTRL_HWO            BIT0
#define DWC3_TRB_CTRL_LST            BIT1
#define DWC3_TRB_CTRL_CHN            BIT2
#define DWC3_TRB_CTRL_ISP_IMI        BIT10
#define DWC3_TRB_CTRL_IOC            BIT11
#define DWC3_TRBCTL(n)               (((UINT32)(n) & 0x3F) << 4)
#define DWC3_TRBCTL_NORMAL           DWC3_TRBCTL (1)
#define DWC3_TRBCTL_CONTROL_SETUP    DWC3_TRBCTL (2)
#define DWC3_TRBCTL_CONTROL_STATUS2  DWC3_TRBCTL (3)
#define DWC3_TRBCTL_CONTROL_STATUS3  DWC3_TRBCTL (4)
#define DWC3_TRBCTL_CONTROL_DATA     DWC3_TRBCTL (5)

//
// Samsung USBCON (see TensorG2UsbDxe/TensorG2Usb.h). Device mode wants the
// forced session/VBUS valid and the D+ pull-up control (VBUSVLDEXT) set,
// as phy_exynos_usb_v3p1_enable() programs for is_not_vbus_pad = <1>.
//
#define USBCON_UTMI                  0x50
#define USBCON_HSP                   0x54
#define USBCON_UTMI_FORCE_SLEEP      BIT0
#define USBCON_UTMI_FORCE_SUSPEND    BIT1
#define USBCON_UTMI_DM_PULLDOWN      BIT2
#define USBCON_UTMI_DP_PULLDOWN      BIT3
#define USBCON_UTMI_FORCE_BVALID     BIT4
#define USBCON_UTMI_FORCE_VBUSVALID  BIT5
#define USBCON_HSP_VBUSVLDEXT        BIT12
#define USBCON_HSP_VBUSVLDEXTSEL     BIT13

//
// USB 2.0 chapter 9 values not defined in IndustryStandard/Usb.h.
//
#define DWC3_USB_FEATURE_REMOTE_WAKEUP    1
#define DWC3_USB_DESC_DEVICE_QUALIFIER    0x06
#define DWC3_USB_DESC_OTHER_SPEED_CONFIG  0x07
#define DWC3_USB_REQ_TYPE_MASK            0x60
#define DWC3_USB_RECIPIENT_MASK           0x1F
#define DWC3_USB_LANGID_EN_US             0x0409
#define DWC3_USB_BCD_USB20                0x0200

//
// Timeouts (microseconds).
//
#define DWC3_DEV_CMD_TIMEOUT_US      10000
#define DWC3_DEV_HALT_TIMEOUT_US     500000
#define DWC3_DEV_CSFTRST_TIMEOUT_US  1000000
#define DWC3_DEV_ENDXFER_DELAY_US    1000
