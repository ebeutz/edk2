/** @file
  EXPERIMENTAL Synopsys DWC3 peripheral-mode driver for Google Tensor G2
  (gs201), producing EmbeddedPkg's USB_DEVICE_PROTOCOL so that
  AndroidFastbootTransportUsbDxe / AndroidFastbootApp can offer `fastboot`
  over the USB-C port. Nothing in this file has run on real hardware.

  Scope (enough for fastboot):
  - High-Speed only (DCFG.DevSpd = HS); the SuperSpeed PHY is not used.
  - Control endpoint 0 with the standard requests a host issues during
    enumeration; vendor/class requests and OUT data stages are stalled.
  - One bulk IN and one bulk OUT endpoint taken from configuration 1's
    descriptors, one TRB (LST) per transfer, a new Start Transfer each time.
  - Polled: the event buffer is drained from a periodic timer at
    TPL_CALLBACK; the DWC3 interrupt is masked (GEVNTSIZ.EvntIntMask) and
    not used.
  - All DMA goes through uncached common buffers from DmaLib (the gs201
    USB block is not cache coherent) and the data is copied by the CPU.

  This is an independent BSD-licensed implementation of the programming
  model documented in the Synopsys DWC_usb3 databook as reflected by the
  Linux dwc3 driver (used as a reference only).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Usb.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DmaLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/UsbDevice.h>

#include "Dwc3UsbDevice.h"

typedef enum {
  Ep0StateSetup,       // SETUP TRB armed on physical EP 0
  Ep0StateData,        // data stage TRB armed
  Ep0StateWaitStatus,  // waiting for XferNotReady(Control Status)
  Ep0StateStatus       // status stage TRB armed
} EP0_STATE;

//
// Everything the controller DMAs to/from, except the bulk bounce buffers.
//
typedef struct {
  UINT32      Events[DWC3_DEV_EVENT_BUF_BYTES / sizeof (UINT32)];
  DWC3_TRB    Ep0Trb[2];
  DWC3_TRB    BulkOutTrb;
  DWC3_TRB    BulkInTrb;
  UINT8       Setup[64];
  UINT8       Ep0Buf[DWC3_DEV_EP0_BUF_BYTES];
} DWC3_DMA_AREA;

typedef struct {
  UINT8      Address;    // USB endpoint address (with direction bit)
  UINT8      Phys;       // DWC3 physical endpoint number
  UINT16     MaxPacket;
  BOOLEAN    Active;     // Start Transfer issued, XferComplete pending
  UINT32     RscIdx;
  UINT32     Requested;
} DWC3_BULK_EP;

STATIC UINTN                   mBase;
STATIC UINTN                   mPhyCon;
STATIC UINT32                  mIp;
STATIC UINT32                  mRevision;

STATIC DWC3_DMA_AREA           *mDma;
STATIC EFI_PHYSICAL_ADDRESS    mDmaDev;
STATIC UINT8                   *mRxBuf;
STATIC EFI_PHYSICAL_ADDRESS    mRxDev;
STATIC UINT8                   *mTxBuf;
STATIC EFI_PHYSICAL_ADDRESS    mTxDev;
STATIC UINTN                   mTxPages;
STATIC VOID                    *mTxMapping;

STATIC UINT32                  mEventOffset;
STATIC EFI_EVENT               mPollEvent;
STATIC EFI_EVENT               mExitBootServicesEvent;
STATIC BOOLEAN                 mStarted;
STATIC BOOLEAN                 mConfigured;
STATIC UINT8                   mConfigValue;

STATIC EP0_STATE               mEp0State;
STATIC BOOLEAN                 mEp0ThreeStage;
STATIC UINT8                   mEp0DataPhys;
STATIC BOOLEAN                 mEp0StatusPending;
STATIC UINT8                   mEp0StatusPendingPhys;
STATIC BOOLEAN                 mEp0Active[2];
STATIC UINT32                  mEp0RscIdx[2];
STATIC UINT16                  mEp0MaxPacket;
STATIC USB_DEVICE_REQUEST      mSetup;

STATIC DWC3_BULK_EP            mBulkIn;
STATIC DWC3_BULK_EP            mBulkOut;
STATIC UINT64                  mDownloadRemaining;

STATIC USB_DEVICE_DESCRIPTOR   *mDeviceDescriptor;
STATIC VOID                    **mConfigDescriptors;
STATIC USB_DEVICE_RX_CALLBACK  mRxCallback;
STATIC USB_DEVICE_TX_CALLBACK  mTxCallback;

STATIC
UINT32
Rd (
  IN UINTN  Offset
  )
{
  return MmioRead32 (mBase + Offset);
}

STATIC
VOID
Wr (
  IN UINTN   Offset,
  IN UINT32  Value
  )
{
  MmioWrite32 (mBase + Offset, Value);
}

STATIC
EFI_PHYSICAL_ADDRESS
DmaDev (
  IN CONST VOID  *Ptr
  )
{
  return mDmaDev + ((UINTN)Ptr - (UINTN)mDma);
}

/**
  DCTL writes must never carry a non-zero ULSTCHNGREQ by accident.
**/
STATIC
VOID
DctlWrite (
  IN UINT32  Value
  )
{
  Wr (DWC3_DCTL, Value & ~DWC3_DCTL_ULSTCHNGREQ_MASK);
}

STATIC
BOOLEAN
Poll (
  IN UINTN   Offset,
  IN UINT32  Mask,
  IN UINT32  Expected,
  IN UINTN   TimeoutUs
  )
{
  UINTN  Waited;

  for (Waited = 0; ; Waited += 10) {
    if ((Rd (Offset) & Mask) == Expected) {
      return TRUE;
    }

    if (Waited >= TimeoutUs) {
      return FALSE;
    }

    gBS->Stall (10);
  }
}

/**
  Issue an endpoint command and wait for it to be accepted.

  @param[out] Result  Optional: DEPCMD value after completion (carries the
                      transfer resource index after Start Transfer).
**/
STATIC
EFI_STATUS
EpCommand (
  IN  UINT8   Phys,
  IN  UINT32  Command,
  IN  UINT32  Param0,
  IN  UINT32  Param1,
  IN  UINT32  Param2,
  OUT UINT32  *Result OPTIONAL
  )
{
  UINT32  Value;

  Wr (DWC3_DEPCMDPAR0 (Phys), Param0);
  Wr (DWC3_DEPCMDPAR1 (Phys), Param1);
  Wr (DWC3_DEPCMDPAR2 (Phys), Param2);
  Wr (DWC3_DEPCMD (Phys), Command | DWC3_DEPCMD_CMDACT);

  if (!Poll (DWC3_DEPCMD (Phys), DWC3_DEPCMD_CMDACT, 0, DWC3_DEV_CMD_TIMEOUT_US)) {
    DEBUG ((DEBUG_ERROR, "Dwc3Dev: EP%u command 0x%x timed out\n", Phys, Command));
    return EFI_TIMEOUT;
  }

  Value = Rd (DWC3_DEPCMD (Phys));
  if (Result != NULL) {
    *Result = Value;
  }

  if (DWC3_DEPCMD_STATUS (Value) != 0) {
    DEBUG ((
      DEBUG_ERROR,
      "Dwc3Dev: EP%u command 0x%x failed, status %u\n",
      Phys,
      Command,
      DWC3_DEPCMD_STATUS (Value)
      ));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Set Endpoint Configuration (+ Set Transfer Resource and DALEPENA on INIT).
**/
STATIC
EFI_STATUS
EpConfigure (
  IN UINT8    Phys,
  IN UINT32   Type,
  IN UINT16   MaxPacket,
  IN UINT32   Action
  )
{
  EFI_STATUS  Status;
  UINT32      Param0;
  UINT32      Param1;

  Param0 = DWC3_DEPCFG_EP_TYPE (Type) | DWC3_DEPCFG_MAX_PACKET_SIZE (MaxPacket) | Action;
  if ((Phys & 1) != 0) {
    Param0 |= DWC3_DEPCFG_FIFO_NUMBER (Phys >> 1);
  }

  Param1 = DWC3_DEPCFG_XFER_COMPLETE_EN | DWC3_DEPCFG_EP_NUMBER (Phys);
  if (Type == DWC3_EP_TYPE_CONTROL) {
    Param1 |= DWC3_DEPCFG_XFER_NOT_READY_EN;
  }

  Status = EpCommand (Phys, DWC3_DEPCMD_SETEPCONFIG, Param0, Param1, 0, NULL);
  if (EFI_ERROR (Status) || (Action != DWC3_DEPCFG_ACTION_INIT)) {
    return Status;
  }

  Status = EpCommand (Phys, DWC3_DEPCMD_SETTRANSFRESOURCE, 1, 0, 0, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Wr (DWC3_DALEPENA, Rd (DWC3_DALEPENA) | (BIT0 << Phys));
  return EFI_SUCCESS;
}

STATIC
VOID
PrepareTrb (
  OUT DWC3_TRB             *Trb,
  IN  EFI_PHYSICAL_ADDRESS  Buffer,
  IN  UINT32                Length,
  IN  UINT32                Control
  )
{
  Trb->BufferLow  = (UINT32)Buffer;
  Trb->BufferHigh = (UINT32)RShiftU64 (Buffer, 32);
  Trb->Size       = Length & DWC3_TRB_SIZE_MASK;
  MemoryFence ();
  Trb->Control = Control | DWC3_TRB_CTRL_HWO;
  MemoryFence ();
}

STATIC
EFI_STATUS
StartTransfer (
  IN  UINT8     Phys,
  IN  DWC3_TRB  *Trb,
  OUT UINT32    *RscIdx
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  TrbDev;
  UINT32                Result;

  TrbDev = DmaDev (Trb);
  Status = EpCommand (
             Phys,
             DWC3_DEPCMD_STARTTRANSFER,
             (UINT32)RShiftU64 (TrbDev, 32),
             (UINT32)TrbDev,
             0,
             &Result
             );
  if (!EFI_ERROR (Status)) {
    *RscIdx = DWC3_DEPCMD_GET_RSC_IDX (Result);
  }

  return Status;
}

STATIC
VOID
EndTransfer (
  IN UINT8   Phys,
  IN UINT32  RscIdx
  )
{
  EpCommand (
    Phys,
    DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM | DWC3_DEPCMD_PARAM (RscIdx),
    0,
    0,
    0,
    NULL
    );
  //
  // Give the controller time to stop accessing the TRB and buffer.
  //
  gBS->Stall (1000);
}

// ---------------------------------------------------------------------------
// Control endpoint
// ---------------------------------------------------------------------------

STATIC
VOID
Ep0Start (
  IN UINT8  Phys
  )
{
  if (!EFI_ERROR (StartTransfer (Phys, &mDma->Ep0Trb[0], &mEp0RscIdx[Phys]))) {
    mEp0Active[Phys] = TRUE;
  }
}

STATIC
VOID
Ep0StartSetup (
  VOID
  )
{
  mEp0State         = Ep0StateSetup;
  mEp0StatusPending = FALSE;
  PrepareTrb (
    &mDma->Ep0Trb[0],
    DmaDev (mDma->Setup),
    8,
    DWC3_TRBCTL_CONTROL_SETUP | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI
    );
  Ep0Start (0);
}

STATIC
VOID
Ep0EndActive (
  VOID
  )
{
  UINT8  Phys;

  for (Phys = 0; Phys < 2; Phys++) {
    if (mEp0Active[Phys]) {
      EndTransfer (Phys, mEp0RscIdx[Phys]);
      mEp0Active[Phys] = FALSE;
    }
  }
}

/**
  Protocol stall on EP0, then wait for the next SETUP.
**/
STATIC
VOID
Ep0StallAndRestart (
  VOID
  )
{
  Ep0EndActive ();
  EpCommand (0, DWC3_DEPCMD_SETSTALL, 0, 0, 0, NULL);
  Ep0StartSetup ();
}

/**
  Start an IN data stage of Length bytes from mDma->Ep0Buf. Adds a
  zero-length packet when the answer is shorter than wLength and ends on a
  packet boundary.
**/
STATIC
VOID
Ep0StartInData (
  IN UINT32  Length
  )
{
  EFI_PHYSICAL_ADDRESS  Buffer;
  UINT32                Last;

  Buffer         = DmaDev (mDma->Ep0Buf);
  Last           = DWC3_TRBCTL_CONTROL_DATA | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI;
  mEp0ThreeStage = TRUE;
  mEp0DataPhys   = 1;
  mEp0State      = Ep0StateData;

  if ((Length != 0) && (Length < mSetup.Length) && ((Length % mEp0MaxPacket) == 0)) {
    PrepareTrb (&mDma->Ep0Trb[1], Buffer, 0, Last);
    PrepareTrb (
      &mDma->Ep0Trb[0],
      Buffer,
      Length,
      DWC3_TRBCTL_CONTROL_DATA | DWC3_TRB_CTRL_CHN | DWC3_TRB_CTRL_ISP_IMI
      );
  } else {
    PrepareTrb (&mDma->Ep0Trb[0], Buffer, Length, Last);
  }

  Ep0Start (1);
}

STATIC
VOID
Ep0StartStatus (
  IN UINT8  Phys
  )
{
  mEp0State         = Ep0StateStatus;
  mEp0StatusPending = FALSE;
  PrepareTrb (
    &mDma->Ep0Trb[0],
    DmaDev (mDma->Ep0Buf),
    0,
    (mEp0ThreeStage ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2) |
    DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI
    );
  Ep0Start (Phys);
}

/**
  Answer an IN request with Length bytes of Data.
**/
STATIC
VOID
Ep0Reply (
  IN CONST VOID  *Data,
  IN UINTN       Length
  )
{
  Length = MIN (Length, mSetup.Length);
  Length = MIN (Length, sizeof (mDma->Ep0Buf));
  if ((Data != NULL) && (Length != 0)) {
    CopyMem (mDma->Ep0Buf, Data, Length);
  }

  Ep0StartInData ((UINT32)Length);
}

/**
  Request with no data stage accepted: wait for the status stage.
**/
STATIC
VOID
Ep0Ack (
  VOID
  )
{
  mEp0ThreeStage = FALSE;
  mEp0State      = Ep0StateWaitStatus;
}

// ---------------------------------------------------------------------------
// Bulk endpoints
// ---------------------------------------------------------------------------

STATIC
VOID
BulkOutArm (
  VOID
  )
{
  UINT64  Length;

  if (!mConfigured || mBulkOut.Active) {
    return;
  }

  //
  // Command phase: one packet (commands are always short packets).
  // Download phase: exactly the announced size (rounded up to a packet),
  // so that a download ending on a packet boundary still completes without
  // a zero-length packet from the host. See the "download:" snoop below.
  //
  if (mDownloadRemaining != 0) {
    Length = ALIGN_VALUE (mDownloadRemaining, mBulkOut.MaxPacket);
    Length = MIN (Length, DWC3_DEV_RX_MAX_BYTES);
  } else {
    Length = mBulkOut.MaxPacket;
  }

  mBulkOut.Requested = (UINT32)Length;
  PrepareTrb (
    &mDma->BulkOutTrb,
    mRxDev,
    (UINT32)Length,
    DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI
    );
  if (!EFI_ERROR (StartTransfer (mBulkOut.Phys, &mDma->BulkOutTrb, &mBulkOut.RscIdx))) {
    mBulkOut.Active = TRUE;
  }
}

STATIC
VOID
BulkStopAll (
  VOID
  )
{
  if (mBulkOut.Active) {
    EndTransfer (mBulkOut.Phys, mBulkOut.RscIdx);
    mBulkOut.Active = FALSE;
  }

  if (mBulkIn.Active) {
    EndTransfer (mBulkIn.Phys, mBulkIn.RscIdx);
    mBulkIn.Active = FALSE;
  }
}

STATIC
VOID
Deconfigure (
  VOID
  )
{
  BulkStopAll ();
  Wr (DWC3_DALEPENA, Rd (DWC3_DALEPENA) & ~((BIT0 << mBulkOut.Phys) | (BIT0 << mBulkIn.Phys)));
  mConfigured        = FALSE;
  mConfigValue       = 0;
  mDownloadRemaining = 0;
}

STATIC
EFI_STATUS
Configure (
  IN UINT8  Value
  )
{
  EFI_STATUS  Status;

  if (mConfigured) {
    Deconfigure ();
  }

  //
  // Reset the transfer resources of all non-control endpoints.
  //
  Status = EpCommand (0, DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM (2), 0, 0, 0, NULL);
  if (!EFI_ERROR (Status)) {
    Status = EpConfigure (mBulkOut.Phys, DWC3_EP_TYPE_BULK, mBulkOut.MaxPacket, DWC3_DEPCFG_ACTION_INIT);
  }

  if (!EFI_ERROR (Status)) {
    Status = EpConfigure (mBulkIn.Phys, DWC3_EP_TYPE_BULK, mBulkIn.MaxPacket, DWC3_DEPCFG_ACTION_INIT);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  mConfigured  = TRUE;
  mConfigValue = Value;
  BulkOutArm ();
  return EFI_SUCCESS;
}

/**
  Parse "download:%08x" from a received command, so that the following
  data phase can be received in exactly-sized transfers.
**/
STATIC
VOID
SnoopFastbootCommand (
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  UINT64  Size;
  UINTN   Index;
  UINT8   Char;

  if ((Length < 17) || (CompareMem (Data, "download:", 9) != 0)) {
    return;
  }

  Size = 0;
  for (Index = 9; Index < 17; Index++) {
    Char = Data[Index];
    if ((Char >= '0') && (Char <= '9')) {
      Size = (Size << 4) | (UINT64)(Char - '0');
    } else if ((Char >= 'a') && (Char <= 'f')) {
      Size = (Size << 4) | (UINT64)(Char - 'a' + 10);
    } else if ((Char >= 'A') && (Char <= 'F')) {
      Size = (Size << 4) | (UINT64)(Char - 'A' + 10);
    } else {
      return;
    }
  }

  mDownloadRemaining = Size;
}

STATIC
VOID
BulkOutComplete (
  VOID
  )
{
  UINT32  Residue;
  UINT32  Received;
  VOID    *Buffer;

  mBulkOut.Active = FALSE;
  Residue         = mDma->BulkOutTrb.Size & DWC3_TRB_SIZE_MASK;
  Received        = (Residue <= mBulkOut.Requested) ? (mBulkOut.Requested - Residue) : 0;

  if (Received != 0) {
    Buffer = AllocatePool (Received);
    if (Buffer == NULL) {
      DEBUG ((DEBUG_ERROR, "Dwc3Dev: out of memory, dropping %u bytes\n", Received));
    } else {
      CopyMem (Buffer, mRxBuf, Received);
      if (mDownloadRemaining != 0) {
        mDownloadRemaining -= MIN ((UINT64)Received, mDownloadRemaining);
      } else {
        SnoopFastbootCommand (Buffer, Received);
      }

      mRxCallback (Received, Buffer);
    }
  }

  BulkOutArm ();
}

STATIC
VOID
BulkInComplete (
  VOID
  )
{
  mBulkIn.Active = FALSE;
  mTxCallback (mBulkIn.Address & 0x0F);
}

STATIC
DWC3_BULK_EP *
FindBulkEp (
  IN UINT16  EndpointAddress
  )
{
  if ((UINT8)EndpointAddress == mBulkIn.Address) {
    return &mBulkIn;
  }

  if ((UINT8)EndpointAddress == mBulkOut.Address) {
    return &mBulkOut;
  }

  return NULL;
}

/**
  ENDPOINT_HALT feature on a bulk endpoint.
**/
STATIC
BOOLEAN
SetEndpointHalt (
  IN UINT16   EndpointAddress,
  IN BOOLEAN  Halt
  )
{
  DWC3_BULK_EP  *Ep;
  BOOLEAN       WasActive;

  Ep = FindBulkEp (EndpointAddress);
  if ((Ep == NULL) || !mConfigured) {
    return FALSE;
  }

  WasActive = Ep->Active;
  if (WasActive) {
    EndTransfer (Ep->Phys, Ep->RscIdx);
    Ep->Active = FALSE;
  }

  if (Halt) {
    EpCommand (Ep->Phys, DWC3_DEPCMD_SETSTALL, 0, 0, 0, NULL);
    return TRUE;
  }

  //
  // Clear Stall also resets the data toggle / sequence number.
  //
  EpCommand (Ep->Phys, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0, NULL);
  if (Ep == &mBulkOut) {
    BulkOutArm ();
  } else if (WasActive) {
    //
    // Re-queue the interrupted IN transfer (TRB still describes it).
    //
    PrepareTrb (&mDma->BulkInTrb, mTxDev, mBulkIn.Requested, DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC);
    if (!EFI_ERROR (StartTransfer (mBulkIn.Phys, &mDma->BulkInTrb, &mBulkIn.RscIdx))) {
      mBulkIn.Active = TRUE;
    }
  }

  return TRUE;
}

// ---------------------------------------------------------------------------
// SETUP handling
// ---------------------------------------------------------------------------

STATIC
VOID
HandleGetDescriptor (
  VOID
  )
{
  UINT8                  Type;
  UINT8                  Index;
  USB_CONFIG_DESCRIPTOR  *Config;
  UINT8                  Buffer[10];

  Type  = (UINT8)(mSetup.Value >> 8);
  Index = (UINT8)mSetup.Value;

  switch (Type) {
    case USB_DESC_TYPE_DEVICE:
      Ep0Reply (mDeviceDescriptor, mDeviceDescriptor->Length);
      return;

    case USB_DESC_TYPE_CONFIG:
      if (Index < mDeviceDescriptor->NumConfigurations) {
        Config = (USB_CONFIG_DESCRIPTOR *)mConfigDescriptors[Index];
        Ep0Reply (Config, Config->TotalLength);
        return;
      }

      break;

    case USB_DESC_TYPE_STRING:
      if (Index == 0) {
        //
        // Supported languages: English (US) only. The fastboot descriptors
        // have no other string indices.
        //
        Buffer[0] = 4;
        Buffer[1] = USB_DESC_TYPE_STRING;
        Buffer[2] = 0x09;
        Buffer[3] = 0x04;
        Ep0Reply (Buffer, 4);
        return;
      }

      break;

    case 0x06:  // DEVICE_QUALIFIER
      Buffer[0] = 10;
      Buffer[1] = 0x06;
      Buffer[2] = (UINT8)mDeviceDescriptor->BcdUSB;
      Buffer[3] = (UINT8)(mDeviceDescriptor->BcdUSB >> 8);
      Buffer[4] = mDeviceDescriptor->DeviceClass;
      Buffer[5] = mDeviceDescriptor->DeviceSubClass;
      Buffer[6] = mDeviceDescriptor->DeviceProtocol;
      Buffer[7] = mDeviceDescriptor->MaxPacketSize0;
      Buffer[8] = mDeviceDescriptor->NumConfigurations;
      Buffer[9] = 0;
      Ep0Reply (Buffer, 10);
      return;

    default:
      break;
  }

  Ep0StallAndRestart ();
}

STATIC
VOID
HandleSetup (
  VOID
  )
{
  UINT8                  Recipient;
  UINT8                  Buffer[2];
  USB_CONFIG_DESCRIPTOR  *Config;

  CopyMem (&mSetup, mDma->Setup, sizeof (mSetup));
  Recipient = mSetup.RequestType & 0x1F;

  //
  // Only standard requests; host-to-device data stages are not supported.
  //
  if (((mSetup.RequestType & 0x60) != 0) ||
      (((mSetup.RequestType & USB_ENDPOINT_DIR_IN) == 0) && (mSetup.Length != 0)))
  {
    Ep0StallAndRestart ();
    return;
  }

  Config = (USB_CONFIG_DESCRIPTOR *)mConfigDescriptors[0];

  switch (mSetup.Request) {
    case USB_REQ_GET_DESCRIPTOR:
      HandleGetDescriptor ();
      return;

    case USB_REQ_SET_ADDRESS:
      //
      // DCFG.DevAddr is programmed before the status stage; the controller
      // starts using it after the status stage completes.
      //
      Wr (
        DWC3_DCFG,
        (Rd (DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK) |
        (((UINT32)mSetup.Value & 0x7F) << DWC3_DCFG_DEVADDR_SHIFT)
        );
      Ep0Ack ();
      return;

    case USB_REQ_SET_CONFIG:
      if ((mSetup.Value & 0xFF) == 0) {
        if (mConfigured) {
          Deconfigure ();
        }

        Ep0Ack ();
        return;
      }

      if (((mSetup.Value & 0xFF) == Config->ConfigurationValue) &&
          !EFI_ERROR (Configure ((UINT8)mSetup.Value)))
      {
        Ep0Ack ();
        return;
      }

      break;

    case USB_REQ_GET_CONFIG:
      Buffer[0] = mConfigValue;
      Ep0Reply (Buffer, 1);
      return;

    case USB_REQ_GET_STATUS:
      Buffer[0] = 0;
      Buffer[1] = 0;
      if ((Recipient == USB_TARGET_DEVICE) && ((Config->Attributes & BIT6) != 0)) {
        Buffer[0] = BIT0;   // self-powered
      }

      Ep0Reply (Buffer, 2);
      return;

    case USB_REQ_GET_INTERFACE:
      Buffer[0] = 0;
      Ep0Reply (Buffer, 1);
      return;

    case USB_REQ_SET_INTERFACE:
      if (mSetup.Value == 0) {
        Ep0Ack ();
        return;
      }

      break;

    case USB_REQ_CLEAR_FEATURE:
    case USB_REQ_SET_FEATURE:
      if ((Recipient == USB_TARGET_ENDPOINT) && (mSetup.Value == USB_FEATURE_ENDPOINT_HALT)) {
        if (SetEndpointHalt (mSetup.Index, (BOOLEAN)(mSetup.Request == USB_REQ_SET_FEATURE))) {
          Ep0Ack ();
          return;
        }
      } else if ((Recipient == USB_TARGET_DEVICE) && (mSetup.Value == DWC3_USB_FEATURE_REMOTE_WAKEUP)) {
        Ep0Ack ();
        return;
      }

      break;

    default:
      break;
  }

  Ep0StallAndRestart ();
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

STATIC
VOID
HandleEp0Event (
  IN UINT8   Phys,
  IN UINT32  Type,
  IN UINT32  Status
  )
{
  if (Type == DWC3_DEPEVT_XFERCOMPLETE) {
    mEp0Active[Phys] = FALSE;
    switch (mEp0State) {
      case Ep0StateSetup:
        HandleSetup ();
        break;

      case Ep0StateData:
        mEp0State = Ep0StateWaitStatus;
        if (mEp0StatusPending) {
          Ep0StartStatus (mEp0StatusPendingPhys);
        }

        break;

      case Ep0StateStatus:
        Ep0StartSetup ();
        break;

      default:
        break;
    }

    return;
  }

  if (Type != DWC3_DEPEVT_XFERNOTREADY) {
    return;
  }

  switch (Status & 0x3) {
    case DWC3_DEPEVT_STATUS_CONTROL_DATA:
      //
      // Host wants a data stage in the other direction than the one we
      // prepared: abort it and stall.
      //
      if ((mEp0State == Ep0StateData) && (Phys != mEp0DataPhys)) {
        DEBUG ((DEBUG_WARN, "Dwc3Dev: unexpected EP0 data direction\n"));
        Ep0StallAndRestart ();
      }

      break;

    case DWC3_DEPEVT_STATUS_CONTROL_STATUS:
      if (mEp0State == Ep0StateWaitStatus) {
        Ep0StartStatus (Phys);
      } else if (mEp0State == Ep0StateData) {
        mEp0StatusPending     = TRUE;
        mEp0StatusPendingPhys = Phys;
      }

      break;

    default:
      break;
  }
}

STATIC
VOID
HandleEndpointEvent (
  IN UINT32  Event
  )
{
  UINT8   Phys;
  UINT32  Type;

  Phys = (UINT8)DWC3_DEPEVT_EP (Event);
  Type = DWC3_DEPEVT_TYPE (Event);

  if (Phys < 2) {
    HandleEp0Event (Phys, Type, DWC3_DEPEVT_STATUS (Event));
    return;
  }

  if (Type != DWC3_DEPEVT_XFERCOMPLETE) {
    return;
  }

  if ((Phys == mBulkOut.Phys) && mBulkOut.Active) {
    BulkOutComplete ();
  } else if ((Phys == mBulkIn.Phys) && mBulkIn.Active) {
    BulkInComplete ();
  }
}

/**
  USB reset or disconnect: drop the configuration and the address, get EP0
  back to the SETUP phase.
**/
STATIC
VOID
HandleBusReset (
  VOID
  )
{
  if (mConfigured) {
    Deconfigure ();
  }

  Wr (DWC3_DCFG, Rd (DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);

  //
  // Abort an unfinished control transfer and re-arm SETUP (keep an already
  // armed SETUP TRB).
  //
  if ((mEp0State != Ep0StateSetup) || !mEp0Active[0]) {
    Ep0EndActive ();
    Ep0StartSetup ();
  }
}

STATIC
VOID
HandleConnectDone (
  VOID
  )
{
  UINT32  Speed;

  Speed         = Rd (DWC3_DSTS) & DWC3_DSTS_CONNECTSPD;
  mEp0MaxPacket = ((Speed == DWC3_DSTS_SUPERSPEED) || (Speed == DWC3_DSTS_SUPERSPEED_PLUS)) ? 512 : 64;
  DEBUG ((DEBUG_INFO, "Dwc3Dev: connected, speed %u, EP0 MPS %u\n", Speed, mEp0MaxPacket));

  EpConfigure (0, DWC3_EP_TYPE_CONTROL, mEp0MaxPacket, DWC3_DEPCFG_ACTION_MODIFY);
  EpConfigure (1, DWC3_EP_TYPE_CONTROL, mEp0MaxPacket, DWC3_DEPCFG_ACTION_MODIFY);
}

STATIC
VOID
HandleDeviceEvent (
  IN UINT32  Event
  )
{
  switch (DWC3_DEVT_TYPE (Event)) {
    case DWC3_DEVT_DISCONNECT:
      DEBUG ((DEBUG_INFO, "Dwc3Dev: disconnect\n"));
      HandleBusReset ();
      break;

    case DWC3_DEVT_RESET:
      DEBUG ((DEBUG_INFO, "Dwc3Dev: bus reset\n"));
      HandleBusReset ();
      break;

    case DWC3_DEVT_CONNECT_DONE:
      HandleConnectDone ();
      break;

    case DWC3_DEVT_OVERFLOW:
      DEBUG ((DEBUG_ERROR, "Dwc3Dev: event buffer overflow\n"));
      break;

    default:
      break;
  }
}

/**
  Drain the event buffer.
**/
STATIC
VOID
ProcessEvents (
  VOID
  )
{
  UINT32  Count;
  UINT32  Done;
  UINT32  Event;

  Count = Rd (DWC3_GEVNTCOUNT (0)) & DWC3_GEVNTCOUNT_MASK;
  for (Done = 0; Done < Count; Done += sizeof (UINT32)) {
    Event = ((volatile UINT32 *)mDma->Events)[mEventOffset / sizeof (UINT32)];
    mEventOffset = (mEventOffset + sizeof (UINT32)) % DWC3_DEV_EVENT_BUF_BYTES;

    if ((Event & DWC3_EVENT_IS_DEVSPEC) == 0) {
      HandleEndpointEvent (Event);
    } else if (((Event >> 1) & 0x7F) == 0) {
      HandleDeviceEvent (Event);
    }
  }

  if (Count != 0) {
    Wr (DWC3_GEVNTCOUNT (0), Count);
  }
}

STATIC
VOID
EFIAPI
PollNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mStarted) {
    ProcessEvents ();
  }
}

// ---------------------------------------------------------------------------
// Controller bring-up / shutdown
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
IdentifyCore (
  VOID
  )
{
  UINT32  SnpsId;

  SnpsId = Rd (DWC3_GSNPSID);
  mIp    = SnpsId >> 16;
  if (mIp == DWC3_IP_DWC3) {
    mRevision = SnpsId;
  } else if ((mIp == DWC3_IP_DWC31) || (mIp == DWC3_IP_DWC32)) {
    mRevision = Rd (DWC3_VER_NUMBER);
  } else {
    DEBUG ((DEBUG_ERROR, "Dwc3Dev: no DWC3 core at 0x%lx (GSNPSID 0x%08x)\n", (UINT64)mBase, SnpsId));
    return EFI_NOT_FOUND;
  }

  DEBUG ((DEBUG_INFO, "Dwc3Dev: GSNPSID 0x%08x release 0x%08x\n", SnpsId, mRevision));
  return EFI_SUCCESS;
}

/**
  Clear RUN_STOP and wait for the device controller to halt, acknowledging
  events meanwhile (the core does not halt with events outstanding).
**/
STATIC
VOID
HaltController (
  VOID
  )
{
  UINTN   Waited;
  UINT32  Count;

  DctlWrite (Rd (DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
  for (Waited = 0; Waited < DWC3_DEV_HALT_TIMEOUT_US; Waited += 100) {
    if ((Rd (DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0) {
      return;
    }

    Count = Rd (DWC3_GEVNTCOUNT (0)) & DWC3_GEVNTCOUNT_MASK;
    if (Count != 0) {
      Wr (DWC3_GEVNTCOUNT (0), Count);
    }

    gBS->Stall (100);
  }

  DEBUG ((DEBUG_WARN, "Dwc3Dev: controller did not halt (DSTS 0x%08x)\n", Rd (DWC3_DSTS)));
}

/**
  Stop whatever the previous owner (ABL, or an earlier Start()) left
  running and detach all event buffers.
**/
STATIC
EFI_STATUS
QuiesceController (
  VOID
  )
{
  UINT32  NumBuffers;
  UINT32  Index;
  UINT32  Gctl;

  Wr (DWC3_DEVTEN, 0);
  NumBuffers = MAX (DWC3_GHWPARAMS1_NUM_INT (Rd (DWC3_GHWPARAMS1)), 1);
  for (Index = 0; Index < NumBuffers; Index++) {
    Wr (DWC3_GEVNTSIZ (Index), Rd (DWC3_GEVNTSIZ (Index)) | DWC3_GEVNTSIZ_INTMASK);
  }

  Gctl = Rd (DWC3_GCTL);
  if (((Gctl & DWC3_GCTL_PRTCAPDIR_MASK) >> DWC3_GCTL_PRTCAPDIR_SHIFT) != DWC3_GCTL_PRTCAP_DEVICE) {
    //
    // Role switch to device; GCTL.CoreSoftReset only for DWC_usb3 and
    // DWC_usb31 < 1.90a (see TensorG2UsbDxe).
    //
    if ((mIp == DWC3_IP_DWC3) || ((mIp == DWC3_IP_DWC31) && (mRevision < DWC31_REVISION_190A))) {
      Wr (DWC3_GCTL, Gctl | DWC3_GCTL_CORESOFTRESET);
      gBS->Stall (100 * 1000);
      Wr (DWC3_GCTL, Gctl & ~DWC3_GCTL_CORESOFTRESET);
    }

    Wr (
      DWC3_GCTL,
      (Rd (DWC3_GCTL) & ~DWC3_GCTL_PRTCAPDIR_MASK) |
      (DWC3_GCTL_PRTCAP_DEVICE << DWC3_GCTL_PRTCAPDIR_SHIFT)
      );
  } else if ((Rd (DWC3_DCTL) & DWC3_DCTL_RUN_STOP) != 0) {
    HaltController ();
  }

  //
  // Device-side core soft reset.
  //
  DctlWrite ((Rd (DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
  if (!Poll (DWC3_DCTL, DWC3_DCTL_CSFTRST, 0, DWC3_DEV_CSFTRST_TIMEOUT_US)) {
    DEBUG ((DEBUG_ERROR, "Dwc3Dev: DCTL.CSFTRST did not clear\n"));
    return EFI_TIMEOUT;
  }

  if ((mIp == DWC3_IP_DWC31) && (mRevision <= DWC31_REVISION_180A)) {
    gBS->Stall (50 * 1000);
  }

  for (Index = 0; Index < NumBuffers; Index++) {
    Wr (DWC3_GEVNTADRLO (Index), 0);
    Wr (DWC3_GEVNTADRHI (Index), 0);
    Wr (DWC3_GEVNTSIZ (Index), DWC3_GEVNTSIZ_INTMASK);
    Wr (DWC3_GEVNTCOUNT (Index), Rd (DWC3_GEVNTCOUNT (Index)) & DWC3_GEVNTCOUNT_MASK);
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ControllerStart (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  EventDev;
  UINT32                Value;

  Status = QuiesceController ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Samsung USBCON: device-mode settings (forced B-session / VBUS valid,
  // no host pull-downs, D+ pull-up control enabled). ABL normally leaves
  // these programmed already.
  //
  if (mPhyCon != 0) {
    Value  = MmioRead32 (mPhyCon + USBCON_UTMI);
    Value &= ~(USBCON_UTMI_DP_PULLDOWN | USBCON_UTMI_DM_PULLDOWN |
               USBCON_UTMI_FORCE_SUSPEND | USBCON_UTMI_FORCE_SLEEP);
    Value |= USBCON_UTMI_FORCE_BVALID | USBCON_UTMI_FORCE_VBUSVALID;
    MmioWrite32 (mPhyCon + USBCON_UTMI, Value);
    MmioWrite32 (
      mPhyCon + USBCON_HSP,
      MmioRead32 (mPhyCon + USBCON_HSP) | USBCON_HSP_VBUSVLDEXTSEL | USBCON_HSP_VBUSVLDEXT
      );
  }

  //
  // Endpoint commands require GUSB2PHYCFG.SUSPHY/ENBLSLPM clear at USB 2.0
  // speeds; keep them clear for the lifetime of this driver.
  //
  Wr (DWC3_GUSB2PHYCFG, Rd (DWC3_GUSB2PHYCFG) & ~(DWC3_GUSB2PHYCFG_SUSPHY | DWC3_GUSB2PHYCFG_ENBLSLPM));
  Wr (DWC3_GUSB3PIPECTL, Rd (DWC3_GUSB3PIPECTL) & ~DWC3_GUSB3PIPECTL_SUSPHY);

  //
  // Event buffer 0, interrupt masked (polled).
  //
  ZeroMem (mDma->Events, sizeof (mDma->Events));
  mEventOffset = 0;
  EventDev     = DmaDev (mDma->Events);
  Wr (DWC3_GEVNTADRLO (0), (UINT32)EventDev);
  Wr (DWC3_GEVNTADRHI (0), (UINT32)RShiftU64 (EventDev, 32));
  Wr (DWC3_GEVNTSIZ (0), DWC3_GEVNTSIZ_INTMASK | DWC3_DEV_EVENT_BUF_BYTES);
  Wr (DWC3_GEVNTCOUNT (0), Rd (DWC3_GEVNTCOUNT (0)) & DWC3_GEVNTCOUNT_MASK);

  //
  // High-Speed, address 0, no LPM.
  //
  Value  = Rd (DWC3_DCFG);
  Value &= ~(DWC3_DCFG_SPEED_MASK | DWC3_DCFG_DEVADDR_MASK | DWC3_DCFG_LPM_CAP);
  Value |= DWC3_DCFG_HIGHSPEED;
  Wr (DWC3_DCFG, Value);

  //
  // Control endpoint (physical 0 = OUT, 1 = IN). Start with 512 and
  // adjust on Connect Done, like Linux does.
  //
  Wr (DWC3_DALEPENA, 0);
  Status = EpCommand (0, DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM (0), 0, 0, 0, NULL);
  if (!EFI_ERROR (Status)) {
    Status = EpConfigure (0, DWC3_EP_TYPE_CONTROL, 512, DWC3_DEPCFG_ACTION_INIT);
  }

  if (!EFI_ERROR (Status)) {
    Status = EpConfigure (1, DWC3_EP_TYPE_CONTROL, 512, DWC3_DEPCFG_ACTION_INIT);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  mEp0MaxPacket      = 64;
  mEp0Active[0]      = FALSE;
  mEp0Active[1]      = FALSE;
  mConfigured        = FALSE;
  mConfigValue       = 0;
  mDownloadRemaining = 0;
  mBulkIn.Active     = FALSE;
  mBulkOut.Active    = FALSE;
  Ep0StartSetup ();

  Wr (
    DWC3_DEVTEN,
    DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN | DWC3_DEVTEN_EVNTOVERFLOWEN
    );

  //
  // Connect (D+ pull-up).
  //
  DctlWrite ((Rd (DWC3_DCTL) & ~DWC3_DCTL_CSFTRST) | DWC3_DCTL_RUN_STOP);
  if (!Poll (DWC3_DSTS, DWC3_DSTS_DEVCTRLHLT, 0, DWC3_DEV_HALT_TIMEOUT_US)) {
    DEBUG ((DEBUG_WARN, "Dwc3Dev: controller still halted after RUN_STOP\n"));
  }

  DEBUG ((DEBUG_INFO, "Dwc3Dev: running, DCFG 0x%08x DSTS 0x%08x\n", Rd (DWC3_DCFG), Rd (DWC3_DSTS)));
  return EFI_SUCCESS;
}

STATIC
VOID
ControllerStop (
  VOID
  )
{
  if (mConfigured) {
    Deconfigure ();
  }

  Ep0EndActive ();
  HaltController ();
  Wr (DWC3_DEVTEN, 0);
  Wr (DWC3_GEVNTSIZ (0), DWC3_GEVNTSIZ_INTMASK);
  Wr (DWC3_GEVNTADRLO (0), 0);
  Wr (DWC3_GEVNTADRHI (0), 0);
  mStarted = FALSE;
}

/**
  (Re)allocate the bulk IN bounce buffer.
**/
STATIC
EFI_STATUS
EnsureTxBuffer (
  IN UINTN  Size
  )
{
  EFI_STATUS  Status;
  UINTN       Pages;
  UINTN       Bytes;
  VOID        *Buffer;

  Pages = EFI_SIZE_TO_PAGES (MAX (Size, (UINTN)DWC3_DEV_TX_INITIAL_BYTES));
  if ((mTxBuf != NULL) && (Pages <= mTxPages)) {
    return EFI_SUCCESS;
  }

  Status = DmaAllocateBuffer (EfiBootServicesData, Pages, &Buffer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (mTxBuf != NULL) {
    DmaUnmap (mTxMapping);
    DmaFreeBuffer (mTxPages, mTxBuf);
    mTxBuf = NULL;
  }

  Bytes  = EFI_PAGES_TO_SIZE (Pages);
  Status = DmaMap (MapOperationBusMasterCommonBuffer, Buffer, &Bytes, &mTxDev, &mTxMapping);
  if (EFI_ERROR (Status)) {
    DmaFreeBuffer (Pages, Buffer);
    return Status;
  }

  mTxBuf   = Buffer;
  mTxPages = Pages;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AllocateDmaBuffers (
  VOID
  )
{
  EFI_STATUS  Status;
  VOID        *Buffer;
  UINTN       Bytes;
  VOID        *Mapping;

  if (mDma != NULL) {
    return EFI_SUCCESS;
  }

  Status = DmaAllocateBuffer (EfiBootServicesData, EFI_SIZE_TO_PAGES (sizeof (DWC3_DMA_AREA)), &Buffer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Bytes  = sizeof (DWC3_DMA_AREA);
  Status = DmaMap (MapOperationBusMasterCommonBuffer, Buffer, &Bytes, &mDmaDev, &Mapping);
  if (EFI_ERROR (Status)) {
    DmaFreeBuffer (EFI_SIZE_TO_PAGES (sizeof (DWC3_DMA_AREA)), Buffer);
    return Status;
  }

  ZeroMem (Buffer, sizeof (DWC3_DMA_AREA));

  Status = DmaAllocateBuffer (EfiBootServicesData, EFI_SIZE_TO_PAGES (DWC3_DEV_RX_MAX_BYTES), (VOID **)&mRxBuf);
  if (EFI_ERROR (Status)) {
    DmaUnmap (Mapping);
    DmaFreeBuffer (EFI_SIZE_TO_PAGES (sizeof (DWC3_DMA_AREA)), Buffer);
    return Status;
  }

  Bytes  = DWC3_DEV_RX_MAX_BYTES;
  Status = DmaMap (MapOperationBusMasterCommonBuffer, mRxBuf, &Bytes, &mRxDev, &Mapping);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mDma = Buffer;
  return EnsureTxBuffer (DWC3_DEV_TX_INITIAL_BYTES);
}

/**
  Find the bulk IN and OUT endpoints of configuration 1.
**/
STATIC
EFI_STATUS
ParseConfiguration (
  IN VOID  *ConfigBuffer
  )
{
  USB_CONFIG_DESCRIPTOR    *Config;
  USB_ENDPOINT_DESCRIPTOR  *Ep;
  UINT8                    *Ptr;
  UINT8                    *End;

  Config = ConfigBuffer;
  if ((Config->DescriptorType != USB_DESC_TYPE_CONFIG) || (Config->TotalLength < sizeof (*Config))) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&mBulkIn, sizeof (mBulkIn));
  ZeroMem (&mBulkOut, sizeof (mBulkOut));

  Ptr = (UINT8 *)ConfigBuffer;
  End = Ptr + Config->TotalLength;
  while ((Ptr + 2 <= End) && (Ptr[0] >= 2) && (Ptr + Ptr[0] <= End)) {
    if ((Ptr[1] == USB_DESC_TYPE_ENDPOINT) && (Ptr[0] >= sizeof (USB_ENDPOINT_DESCRIPTOR))) {
      Ep = (USB_ENDPOINT_DESCRIPTOR *)Ptr;
      if ((Ep->Attributes & USB_ENDPOINT_TYPE_MASK) == USB_ENDPOINT_BULK) {
        if (((Ep->EndpointAddress & USB_ENDPOINT_DIR_IN) != 0) && (mBulkIn.Address == 0)) {
          mBulkIn.Address   = Ep->EndpointAddress;
          mBulkIn.Phys      = (UINT8)(((Ep->EndpointAddress & 0x0F) << 1) | 1);
          mBulkIn.MaxPacket = Ep->MaxPacketSize & 0x7FF;
        } else if (((Ep->EndpointAddress & USB_ENDPOINT_DIR_IN) == 0) && (mBulkOut.Address == 0)) {
          mBulkOut.Address   = Ep->EndpointAddress;
          mBulkOut.Phys      = (UINT8)((Ep->EndpointAddress & 0x0F) << 1);
          mBulkOut.MaxPacket = Ep->MaxPacketSize & 0x7FF;
        }
      }
    }

    Ptr += Ptr[0];
  }

  if ((mBulkIn.Address == 0) || (mBulkOut.Address == 0) ||
      (mBulkIn.MaxPacket == 0) || (mBulkOut.MaxPacket == 0) ||
      ((mBulkIn.Address & 0x0F) == 0) || ((mBulkOut.Address & 0x0F) == 0))
  {
    DEBUG ((DEBUG_ERROR, "Dwc3Dev: configuration needs one bulk IN and one bulk OUT endpoint\n"));
    return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// USB_DEVICE_PROTOCOL
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
Dwc3UsbDeviceStart (
  IN USB_DEVICE_DESCRIPTOR   *DeviceDescriptor,
  IN VOID                    **Descriptors,
  IN USB_DEVICE_RX_CALLBACK  RxCallback,
  IN USB_DEVICE_TX_CALLBACK  TxCallback
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;

  if ((DeviceDescriptor == NULL) || (Descriptors == NULL) || (Descriptors[0] == NULL) ||
      (RxCallback == NULL) || (TxCallback == NULL) || (DeviceDescriptor->NumConfigurations == 0))
  {
    return EFI_INVALID_PARAMETER;
  }

  Status = ParseConfiguration (Descriptors[0]);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = AllocateDmaBuffers ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  OldTpl = gBS->RaiseTPL (TPL_CALLBACK);

  if (mStarted) {
    ControllerStop ();
  }

  mDeviceDescriptor  = DeviceDescriptor;
  mConfigDescriptors = Descriptors;
  mRxCallback        = RxCallback;
  mTxCallback        = TxCallback;

  Status = ControllerStart ();
  if (!EFI_ERROR (Status)) {
    mStarted = TRUE;
    gBS->SetTimer (mPollEvent, TimerPeriodic, DWC3_DEV_POLL_PERIOD_US * 10);
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
Dwc3UsbDeviceSend (
  IN       UINT8  EndpointIndex,
  IN       UINTN  Size,
  IN CONST VOID   *Buffer
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;

  if ((Buffer == NULL) && (Size != 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Size > DWC3_TRB_SIZE_MASK) || ((EndpointIndex & 0x0F) != (mBulkIn.Address & 0x0F))) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_CALLBACK);

  if (!mStarted || !mConfigured || mBulkIn.Active) {
    gBS->RestoreTPL (OldTpl);
    return EFI_NOT_READY;
  }

  Status = EnsureTxBuffer (Size);
  if (!EFI_ERROR (Status)) {
    if (Size != 0) {
      CopyMem (mTxBuf, Buffer, Size);
    }

    mBulkIn.Requested = (UINT32)Size;
    PrepareTrb (&mDma->BulkInTrb, mTxDev, (UINT32)Size, DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC);
    Status = StartTransfer (mBulkIn.Phys, &mDma->BulkInTrb, &mBulkIn.RscIdx);
    if (!EFI_ERROR (Status)) {
      mBulkIn.Active = TRUE;
    }
  }

  gBS->RestoreTPL (OldTpl);
  return EFI_ERROR (Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

STATIC USB_DEVICE_PROTOCOL  mUsbDevice = {
  Dwc3UsbDeviceStart,
  Dwc3UsbDeviceSend
};

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->SetTimer (mPollEvent, TimerCancel, 0);
  if (mStarted) {
    ControllerStop ();
  }
}

/**
  Driver entry point: stop the controller the bootloader left running and
  install USB_DEVICE_PROTOCOL. The controller is (re)started by Start().
**/
EFI_STATUS
EFIAPI
Dwc3UsbDeviceDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mBase   = (UINTN)DWC3_DEV_BASE;
  mPhyCon = (UINTN)DWC3_DEV_PHYCON_BASE;

  Status = IdentifyCore ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // ABL's fastboot left the device controller running with event buffers
  // in bootloader memory: stop it now, before that memory gets reused.
  //
  Status = QuiesceController ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, PollNotify, NULL, &mPollEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &mExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mPollEvent);
    return Status;
  }

  return gBS->InstallMultipleProtocolInterfaces (
                &ImageHandle,
                &gUsbDeviceProtocolGuid,
                &mUsbDevice,
                NULL
                );
}
