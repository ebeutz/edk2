/** @file
  EXPERIMENTAL Synopsys DWC3 peripheral-mode driver for Google Tensor G2
  (gs201), producing the UEFI EFI_USBFN_IO_PROTOCOL (USB Function I/O,
  MdePkg/Include/Protocol/UsbFunctionIo.h). Nothing in this file has run on
  real hardware.

  Model (see README.md next to this file for the full contract):
  - High-Speed only (DCFG.DevSpd = HS); the SuperSpeed PHY is not used.
  - The driver answers the USB 2.0 chapter 9 standard requests on endpoint 0
    itself, from the descriptors given to ConfigureEnableEndpoints() and the
    strings of GetDeviceInfo(). Class and vendor requests (and interface
    GET_DESCRIPTOR) are handed to the caller as EfiUsbMsgSetupPacket; the
    caller completes them with Transfer() on endpoint 0 or stalls them with
    SetEndpointStallState() on endpoint 0.
  - Bulk endpoints: one outstanding Transfer() per endpoint, described by a
    short chain of TRBs (CHN ... LST|IOC) and one Start Transfer command.
  - Polled: the event buffer is drained from EventHandler(); the DWC3
    interrupt is masked (GEVNTSIZ.EvntIntMask) and not used.
  - The controller is not cache coherent. Its own structures and the buffers
    from AllocateTransferBuffer() are uncached DmaLib common buffers; any
    other buffer passed to Transfer() goes through DmaMap()/DmaUnmap().

  This is an independent BSD-licensed implementation of the programming
  model documented in the Synopsys DWC_usb3 databook as reflected by the
  Linux dwc3 driver (used as a reference for hardware behaviour only).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FdtHob.h>
#include <IndustryStandard/Usb.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DmaLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/UsbFunctionIo.h>

#include "Dwc3UsbDevice.h"

typedef enum {
  Ep0StateSetup,            // SETUP TRB armed on physical EP 0
  Ep0StateDelegated,        // SETUP handed to the caller, nothing armed
  Ep0StateData,             // data stage TRB armed
  Ep0StateDelegatedStatus,  // caller's OUT data received, caller must ack
  Ep0StateWaitStatus,       // waiting for XferNotReady(Control Status)
  Ep0StateStatus            // status stage TRB armed
} EP0_STATE;

//
// Everything the controller DMAs to/from, except caller buffers.
//
typedef struct {
  UINT32      Events[DWC3_DEV_EVENT_BUF_BYTES / sizeof (UINT32)];
  DWC3_TRB    Trbs[DWC3_DEV_PHYS_EPS][DWC3_DEV_TRBS_PER_EP];
  DWC3_TRB    Ep0Trb[2];
  UINT8       Setup[64];
  UINT8       Ep0Buf[DWC3_DEV_EP0_BUF_BYTES];
  UINT8       Scratch[DWC3_DEV_SCRATCH_BYTES];
} DWC3_DMA_AREA;

//
// One non-control physical endpoint.
//
typedef struct {
  BOOLEAN                 Defined;   // in the descriptors given by the caller
  BOOLEAN                 Enabled;   // configured (DEPCFG) by SET_CONFIGURATION
  BOOLEAN                 Stalled;
  BOOLEAN                 Busy;      // Transfer() accepted, no result reported yet
  BOOLEAN                 Started;   // Start Transfer issued
  BOOLEAN                 Zlt;       // EfiUsbPolicyZeroLengthTermination
  UINT16                  MaxPacket;
  UINT32                  RscIdx;
  VOID                    *Buffer;   // caller's buffer
  UINTN                   Length;    // caller's length
  EFI_PHYSICAL_ADDRESS    DevAddr;   // device address of Buffer
  VOID                    *Mapping;  // DmaMap() mapping, NULL if none
  UINT32                  HwLength;  // bytes described by the TRBs
  UINT32                  TrbCount;
} DWC3_EP;

//
// One configuration, serialized as GET_DESCRIPTOR(CONFIGURATION) returns it.
//
typedef struct {
  UINT8     *Blob;
  UINT16    Length;
  UINT8     Value;
  UINT8     NumInterfaces;
  UINT8     Attributes;
  UINT8     NumEps;
  UINT8     EpAddress[DWC3_DEV_PHYS_EPS];
} DWC3_CONFIG;

//
// A buffer from AllocateTransferBuffer().
//
typedef struct {
  LIST_ENTRY              Link;
  VOID                    *Host;
  UINTN                   Size;
  UINTN                   Pages;
  EFI_PHYSICAL_ADDRESS    Dev;
  VOID                    *Mapping;
} DWC3_XFER_BUFFER;

typedef struct {
  EFI_USBFN_MESSAGE            Message;
  UINTN                        PayloadSize;
  EFI_USBFN_MESSAGE_PAYLOAD    Payload;
} DWC3_MSG;

STATIC UINTN  mBase;
STATIC UINTN  mPhyCon;
STATIC UINT32  mIp;
STATIC UINT32  mRevision;
STATIC UINT32  mNumPhysEps;
STATIC UINT32  mNumInEps;

STATIC DWC3_DMA_AREA         *mDma;
STATIC EFI_PHYSICAL_ADDRESS  mDmaDev;
STATIC LIST_ENTRY            mXferBuffers = INITIALIZE_LIST_HEAD_VARIABLE (mXferBuffers);

STATIC EFI_EVENT  mExitBootServicesEvent;
STATIC UINT32     mEventOffset;
STATIC BOOLEAN    mInitialized;          // StartController() done
STATIC BOOLEAN    mRunning;              // RUN_STOP set by ConfigureEnableEndpoints()

//
// Bus state.
//
STATIC EFI_USB_BUS_SPEED  mSpeed;
STATIC BOOLEAN            mAttached;
STATIC BOOLEAN            mSawReset;
STATIC BOOLEAN            mSuspended;
STATIC BOOLEAN            mRemoteWakeup;
STATIC BOOLEAN            mConfigured;
STATIC UINTN              mConfigIndex;
STATIC UINT8              mConfigValue;

//
// Control endpoint.
//
STATIC EP0_STATE           mEp0State;
STATIC USB_DEVICE_REQUEST  mSetup;
STATIC UINT16              mEp0MaxPacket;
STATIC BOOLEAN             mEp0Active[2];
STATIC UINT32              mEp0RscIdx[2];
STATIC BOOLEAN             mEp0ThreeStage;
STATIC BOOLEAN             mEp0DataIn;
STATIC UINT8               mEp0DataPhys;
STATIC UINT32              mEp0Requested;
STATIC BOOLEAN             mEp0StatusPending;
STATIC UINT8               mEp0StatusPendingPhys;
STATIC BOOLEAN             mEp0Stalled;
STATIC BOOLEAN             mEp0Delegated;       // current request belongs to the caller
STATIC VOID                *mEp0UserBuffer;
STATIC UINTN               mEp0UserLength;
STATIC BOOLEAN             mEp0StatusNotify;    // report the status stage to the caller
STATIC EFI_USBFN_ENDPOINT_DIRECTION  mEp0StatusNotifyDir;
STATIC VOID                *mEp0StatusNotifyBuffer;
STATIC BOOLEAN             mEp0CompatRxAllowed; // see Ep0UserTransfer()
STATIC BOOLEAN             mEp0CompatStatusDone;

STATIC DWC3_EP  mEp[DWC3_DEV_PHYS_EPS];

//
// Descriptors from ConfigureEnableEndpoints().
//
STATIC BOOLEAN                mHaveDescriptors;
STATIC USB_DEVICE_DESCRIPTOR  mDeviceDesc;
STATIC DWC3_CONFIG            mConfigs[DWC3_DEV_MAX_CONFIGS];
STATIC UINTN                  mNumConfigs;

STATIC CHAR16  mSerial[DWC3_DEV_SERIAL_MAX_CHARS + 1];

STATIC DWC3_MSG  mMsgQueue[DWC3_DEV_MSG_QUEUE];
STATIC UINTN     mMsgHead;
STATIC UINTN     mMsgCount;

// ---------------------------------------------------------------------------
// Low-level helpers
// ---------------------------------------------------------------------------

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

STATIC
EFI_TPL
Lock (
  VOID
  )
{
  return gBS->RaiseTPL (TPL_NOTIFY);
}

STATIC
VOID
Unlock (
  IN EFI_TPL  OldTpl
  )
{
  gBS->RestoreTPL (OldTpl);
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
  IN UINT8   Phys,
  IN UINT32  Type,
  IN UINT16  MaxPacket,
  IN UINT32  Action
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

/**
  Fill one TRB; HWO is set last.
**/
STATIC
VOID
PrepareTrb (
  OUT DWC3_TRB              *Trb,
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
  // Give the controller time to stop accessing the TRBs and buffers.
  //
  gBS->Stall (DWC3_DEV_ENDXFER_DELAY_US);
}

// ---------------------------------------------------------------------------
// EventHandler() message queue
// ---------------------------------------------------------------------------

STATIC
VOID
QueueMessage (
  IN EFI_USBFN_MESSAGE  Message,
  IN CONST VOID         *Payload  OPTIONAL,
  IN UINTN              PayloadSize
  )
{
  DWC3_MSG  *Msg;

  if (mMsgCount == DWC3_DEV_MSG_QUEUE) {
    DEBUG ((DEBUG_ERROR, "Dwc3Dev: message queue full, dropping message %u\n", Message));
    return;
  }

  Msg = &mMsgQueue[(mMsgHead + mMsgCount) % DWC3_DEV_MSG_QUEUE];
  ZeroMem (Msg, sizeof (*Msg));
  Msg->Message     = Message;
  Msg->PayloadSize = PayloadSize;
  if (PayloadSize != 0) {
    CopyMem (&Msg->Payload, Payload, PayloadSize);
  }

  mMsgCount++;
}

STATIC
VOID
QueueTransferResult (
  IN UINT8                         EndpointIndex,
  IN EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN EFI_USBFN_TRANSFER_STATUS     TransferStatus,
  IN UINTN                         Bytes,
  IN VOID                          *Buffer
  )
{
  EFI_USBFN_TRANSFER_RESULT  Result;

  ZeroMem (&Result, sizeof (Result));
  Result.BytesTransferred = Bytes;
  Result.TransferStatus   = TransferStatus;
  Result.EndpointIndex    = EndpointIndex;
  Result.Direction        = Direction;
  Result.Buffer           = Buffer;
  QueueMessage (
    (Direction == EfiUsbEndpointDirectionDeviceTx) ?
    EfiUsbMsgEndpointStatusChangedTx : EfiUsbMsgEndpointStatusChangedRx,
    &Result,
    sizeof (Result)
    );
}

// ---------------------------------------------------------------------------
// Transfer buffers
// ---------------------------------------------------------------------------

/**
  Look Buffer..Buffer+Length up in the AllocateTransferBuffer() list.
**/
STATIC
DWC3_XFER_BUFFER *
FindXferBuffer (
  IN CONST VOID  *Buffer,
  IN UINTN       Length
  )
{
  LIST_ENTRY        *Link;
  DWC3_XFER_BUFFER  *Entry;
  UINTN             Start;

  Start = (UINTN)Buffer;
  for (Link = GetFirstNode (&mXferBuffers); !IsNull (&mXferBuffers, Link); Link = GetNextNode (&mXferBuffers, Link)) {
    Entry = BASE_CR (Link, DWC3_XFER_BUFFER, Link);
    if ((Start >= (UINTN)Entry->Host) && (Start - (UINTN)Entry->Host <= Entry->Size) &&
        (Length <= Entry->Size - (Start - (UINTN)Entry->Host)))
    {
      return Entry;
    }
  }

  return NULL;
}

// ---------------------------------------------------------------------------
// Non-control endpoints
// ---------------------------------------------------------------------------

STATIC
UINT8
PhysFromAddress (
  IN UINT8  Address
  )
{
  return (UINT8)(((Address & 0x0F) << 1) | (((Address & USB_ENDPOINT_DIR_IN) != 0) ? 1 : 0));
}

STATIC
UINT16
BulkMaxPacket (
  IN EFI_USB_BUS_SPEED  Speed
  )
{
  switch (Speed) {
    case UsbBusSpeedSuper:
      return 1024;
    case UsbBusSpeedFull:
    case UsbBusSpeedLow:
      return 64;
    default:
      return 512;
  }
}

/**
  @return The physical endpoint for a caller's (index, direction), or 0 if
          it is not a non-control endpoint of the current descriptors.
**/
STATIC
UINT8
FindEp (
  IN UINT8                         EndpointIndex,
  IN EFI_USBFN_ENDPOINT_DIRECTION  Direction
  )
{
  UINT8  Phys;

  if ((EndpointIndex == 0) || (EndpointIndex > 15) ||
      ((Direction != EfiUsbEndpointDirectionDeviceTx) && (Direction != EfiUsbEndpointDirectionDeviceRx)))
  {
    return 0;
  }

  Phys = (UINT8)((EndpointIndex << 1) | ((Direction == EfiUsbEndpointDirectionDeviceTx) ? 1 : 0));
  return mEp[Phys].Defined ? Phys : 0;
}

/**
  Build the TRB chain for the transfer recorded in mEp[Phys].

  Data TRBs cover the caller's buffer in chunks of DWC3_DEV_TRB_MAX_BYTES.
  One extra TRB pointing at the scratch buffer is added:
  - OUT: when the length is not a multiple of wMaxPacketSize (or is 0), so
    that the chain size is (the controller requires it); a longer packet
    than the caller asked for spills into scratch and is dropped;
  - IN: a zero-length TRB for a zero-length transfer, or for a ZLP after a
    packet-multiple transfer when the ZLT policy is enabled.
  All TRBs but the last have CHN; the last has LST and IOC.
**/
STATIC
VOID
BuildTrbs (
  IN UINT8  Phys
  )
{
  DWC3_EP               *Ep;
  DWC3_TRB              *Trbs;
  BOOLEAN               In;
  UINTN                 Remaining;
  EFI_PHYSICAL_ADDRESS  Address;
  UINT32                Chunk;
  UINT32                Count;
  UINT32                Extra;
  BOOLEAN               NeedExtra;
  UINT32                Index;
  UINT32                Control;

  Ep        = &mEp[Phys];
  Trbs      = mDma->Trbs[Phys];
  In        = (BOOLEAN)((Phys & 1) != 0);
  Remaining = Ep->Length;
  Address   = Ep->DevAddr;
  Count     = 0;

  ZeroMem (Trbs, sizeof (mDma->Trbs[Phys]));
  MemoryFence ();

  while (Remaining > 0) {
    Chunk = (UINT32)MIN (Remaining, (UINTN)DWC3_DEV_TRB_MAX_BYTES);
    Trbs[Count].BufferLow  = (UINT32)Address;
    Trbs[Count].BufferHigh = (UINT32)RShiftU64 (Address, 32);
    Trbs[Count].Size       = Chunk;
    Address               += Chunk;
    Remaining             -= Chunk;
    Count++;
  }

  Extra     = 0;
  NeedExtra = FALSE;
  if (!In) {
    if ((Ep->Length == 0) || ((Ep->Length % Ep->MaxPacket) != 0)) {
      NeedExtra = TRUE;
      Extra     = Ep->MaxPacket - (UINT32)(Ep->Length % Ep->MaxPacket);
    }
  } else if ((Ep->Length == 0) || (Ep->Zlt && ((Ep->Length % Ep->MaxPacket) == 0))) {
    NeedExtra = TRUE;
  }

  if (NeedExtra) {
    Trbs[Count].BufferLow  = (UINT32)DmaDev (mDma->Scratch);
    Trbs[Count].BufferHigh = (UINT32)RShiftU64 (DmaDev (mDma->Scratch), 32);
    Trbs[Count].Size       = Extra;
    Count++;
  }

  ASSERT (Count <= DWC3_DEV_TRBS_PER_EP);
  Ep->TrbCount = Count;
  Ep->HwLength = (UINT32)Ep->Length + Extra;

  MemoryFence ();
  for (Index = 0; Index < Count; Index++) {
    Control = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_HWO;
    if (!In) {
      Control |= DWC3_TRB_CTRL_ISP_IMI;
    }

    if (Index + 1 < Count) {
      Control |= DWC3_TRB_CTRL_CHN;
    } else {
      Control |= DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC;
    }

    Trbs[Index].Control = Control;
  }

  MemoryFence ();
}

/**
  Bytes moved by the transfer on mEp[Phys] (clamped to the caller's length),
  computed from the TRB residues. Also returns the TRBs to software.
**/
STATIC
UINTN
BulkBytesDone (
  IN UINT8  Phys
  )
{
  DWC3_EP   *Ep;
  DWC3_TRB  *Trbs;
  UINT32    Index;
  UINT32    Residue;
  UINT32    Done;

  Ep      = &mEp[Phys];
  Trbs    = mDma->Trbs[Phys];
  Residue = 0;

  MemoryFence ();
  for (Index = 0; Index < Ep->TrbCount; Index++) {
    //
    // TRBs skipped after a short packet keep HWO and their original size,
    // which is exactly their residue.
    //
    Residue          += Trbs[Index].Size & DWC3_TRB_SIZE_MASK;
    Trbs[Index].Control &= ~DWC3_TRB_CTRL_HWO;
  }

  MemoryFence ();
  Done = (Residue <= Ep->HwLength) ? Ep->HwLength - Residue : 0;
  if (Done > Ep->Length) {
    DEBUG ((
      DEBUG_WARN,
      "Dwc3Dev: EP%u received %u bytes into a %u byte transfer, excess dropped\n",
      Phys,
      Done,
      (UINT32)Ep->Length
      ));
    Done = (UINT32)Ep->Length;
  }

  return Done;
}

/**
  Report the result of the transfer on mEp[Phys] and release it.
**/
STATIC
VOID
BulkFinish (
  IN UINT8                      Phys,
  IN EFI_USBFN_TRANSFER_STATUS  TransferStatus,
  IN UINTN                      Bytes,
  IN BOOLEAN                    Report
  )
{
  DWC3_EP  *Ep;

  Ep = &mEp[Phys];
  if (Ep->Mapping != NULL) {
    DmaUnmap (Ep->Mapping);
    Ep->Mapping = NULL;
  }

  Ep->Busy    = FALSE;
  Ep->Started = FALSE;
  if (Report) {
    QueueTransferResult (
      Phys >> 1,
      ((Phys & 1) != 0) ? EfiUsbEndpointDirectionDeviceTx : EfiUsbEndpointDirectionDeviceRx,
      TransferStatus,
      Bytes,
      Ep->Buffer
      );
  }
}

/**
  Start the accepted transfer of mEp[Phys] if the endpoint can run it now.
**/
STATIC
EFI_STATUS
BulkKick (
  IN UINT8  Phys
  )
{
  DWC3_EP     *Ep;
  EFI_STATUS  Status;

  Ep = &mEp[Phys];
  if (!Ep->Busy || Ep->Started || !Ep->Enabled || Ep->Stalled) {
    return EFI_SUCCESS;
  }

  BuildTrbs (Phys);
  Status = StartTransfer (Phys, &mDma->Trbs[Phys][0], &Ep->RscIdx);
  if (!EFI_ERROR (Status)) {
    Ep->Started = TRUE;
  }

  return Status;
}

/**
  BulkKick() for an internal event: a failure is reported as an aborted
  transfer.
**/
STATIC
VOID
BulkKickOrFail (
  IN UINT8  Phys
  )
{
  if (EFI_ERROR (BulkKick (Phys))) {
    BulkFinish (Phys, UsbTransferStatusAborted, 0, TRUE);
  }
}

/**
  End the transfer running on mEp[Phys]. With Finish, the transfer is
  completed (reported as aborted if Report); without, it stays accepted and
  is restarted from its beginning by the next BulkKick().
**/
STATIC
VOID
BulkStop (
  IN UINT8    Phys,
  IN BOOLEAN  Finish,
  IN BOOLEAN  Report
  )
{
  DWC3_EP  *Ep;
  UINTN    Bytes;

  Ep    = &mEp[Phys];
  Bytes = 0;
  if (Ep->Started) {
    EndTransfer (Phys, Ep->RscIdx);
    Bytes       = BulkBytesDone (Phys);
    Ep->Started = FALSE;
  }

  if (Finish && Ep->Busy) {
    BulkFinish (Phys, UsbTransferStatusAborted, Bytes, Report);
  }
}

STATIC
VOID
BulkXferComplete (
  IN UINT8   Phys,
  IN UINT32  EventStatus
  )
{
  DWC3_EP  *Ep;
  UINTN    Bytes;

  Ep = &mEp[Phys];
  if (!Ep->Started) {
    return;
  }

  //
  // A completion that raced with an End Transfer belongs to the previous
  // transfer; the new chain still owns its first TRB.
  //
  MemoryFence ();
  if ((mDma->Trbs[Phys][0].Control & DWC3_TRB_CTRL_HWO) != 0) {
    DEBUG ((DEBUG_VERBOSE, "Dwc3Dev: EP%u stale XferComplete ignored\n", Phys));
    return;
  }

  Bytes = BulkBytesDone (Phys);
  BulkFinish (
    Phys,
    ((EventStatus & DWC3_DEPEVT_STATUS_BUSERR) != 0) ? UsbTransferStatusAborted : UsbTransferStatusComplete,
    Bytes,
    TRUE
    );
}

/**
  ENDPOINT_HALT on a non-control endpoint, from the host or the caller.
  Clearing it also resets the data toggle (Clear Stall command), as USB 2.0
  9.4.5 requires even when the endpoint was not halted.
**/
STATIC
EFI_STATUS
BulkSetHalt (
  IN UINT8    Phys,
  IN BOOLEAN  Halt
  )
{
  DWC3_EP     *Ep;
  EFI_STATUS  Status;

  Ep = &mEp[Phys];
  if (!Ep->Enabled) {
    //
    // Not configured: there is no halt to clear (a bus reset or
    // SET_CONFIGURATION clears it), and nothing to halt yet.
    //
    Ep->Stalled = FALSE;
    return Halt ? EFI_NOT_READY : EFI_SUCCESS;
  }

  //
  // Stall commands are issued with no transfer in progress; an accepted
  // transfer is restarted from its beginning once the halt is cleared.
  //
  BulkStop (Phys, FALSE, FALSE);

  if (Halt) {
    Status = EpCommand (Phys, DWC3_DEPCMD_SETSTALL, 0, 0, 0, NULL);
    if (!EFI_ERROR (Status)) {
      Ep->Stalled = TRUE;
    }

    return Status;
  }

  Status = EpCommand (Phys, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ep->Stalled = FALSE;
  BulkKickOrFail (Phys);
  return EFI_SUCCESS;
}

/**
  Leave the configured state: end running transfers (reported as aborted
  when Report) and disable all non-control endpoints. Accepted transfers
  that never started stay queued for the next SET_CONFIGURATION.
**/
STATIC
VOID
Deconfigure (
  IN BOOLEAN  Report
  )
{
  UINT8  Phys;

  for (Phys = 2; Phys < DWC3_DEV_PHYS_EPS; Phys++) {
    if (!mEp[Phys].Enabled) {
      continue;
    }

    if (mEp[Phys].Started) {
      BulkStop (Phys, TRUE, Report);
    }

    if (mEp[Phys].Stalled) {
      EpCommand (Phys, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0, NULL);
      mEp[Phys].Stalled = FALSE;
    }

    Wr (DWC3_DALEPENA, Rd (DWC3_DALEPENA) & ~(BIT0 << Phys));
    mEp[Phys].Enabled = FALSE;
  }

  mConfigured   = FALSE;
  mConfigValue  = 0;
  mConfigIndex  = 0;
}

/**
  SET_CONFIGURATION(mConfigs[Index].Value).
**/
STATIC
EFI_STATUS
Configure (
  IN UINTN  Index
  )
{
  EFI_STATUS   Status;
  DWC3_CONFIG  *Config;
  UINT16       MaxPacket;
  UINTN        Ep;
  UINT8        Phys;

  if (mConfigured) {
    Deconfigure (TRUE);
  }

  Config    = &mConfigs[Index];
  MaxPacket = BulkMaxPacket (mSpeed);

  //
  // Reset the transfer resources of all non-control endpoints.
  //
  Status = EpCommand (0, DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM (2), 0, 0, 0, NULL);
  for (Ep = 0; !EFI_ERROR (Status) && (Ep < Config->NumEps); Ep++) {
    Phys   = PhysFromAddress (Config->EpAddress[Ep]);
    Status = EpConfigure (Phys, DWC3_EP_TYPE_BULK, MaxPacket, DWC3_DEPCFG_ACTION_INIT);
    if (!EFI_ERROR (Status)) {
      mEp[Phys].Enabled   = TRUE;
      mEp[Phys].Stalled   = FALSE;
      mEp[Phys].MaxPacket = MaxPacket;
    }
  }

  if (EFI_ERROR (Status)) {
    Deconfigure (FALSE);
    return Status;
  }

  mConfigured  = TRUE;
  mConfigIndex = Index;
  mConfigValue = Config->Value;

  for (Ep = 0; Ep < Config->NumEps; Ep++) {
    BulkKickOrFail (PhysFromAddress (Config->EpAddress[Ep]));
  }

  return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Control endpoint
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
Ep0Start (
  IN UINT8  Phys
  )
{
  EFI_STATUS  Status;

  Status = StartTransfer (Phys, &mDma->Ep0Trb[0], &mEp0RscIdx[Phys]);
  if (!EFI_ERROR (Status)) {
    mEp0Active[Phys] = TRUE;
  }

  return Status;
}

STATIC
VOID
Ep0StartSetup (
  VOID
  )
{
  mEp0State         = Ep0StateSetup;
  mEp0StatusPending = FALSE;
  mEp0Delegated     = FALSE;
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
  mEp0Stalled      = TRUE;
  mEp0StatusNotify = FALSE;
  Ep0StartSetup ();
}

/**
  Start an IN data stage of Length bytes from mDma->Ep0Buf. Adds a
  zero-length packet when the answer is shorter than wLength and ends on a
  packet boundary (USB 2.0 8.5.3.2).
**/
STATIC
EFI_STATUS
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
  mEp0Requested  = Length;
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

  return Ep0Start (1);
}

/**
  Start an OUT data stage of Length (1..DWC3_DEV_EP0_BUF_BYTES) bytes into
  mDma->Ep0Buf. The TRB size is rounded up to a packet as the controller
  requires; the host sends at most wLength bytes.
**/
STATIC
EFI_STATUS
Ep0StartOutData (
  IN UINT32  Length
  )
{
  mEp0ThreeStage = TRUE;
  mEp0DataPhys   = 0;
  mEp0Requested  = ALIGN_VALUE (Length, (UINT32)mEp0MaxPacket);
  mEp0State      = Ep0StateData;
  PrepareTrb (
    &mDma->Ep0Trb[0],
    DmaDev (mDma->Ep0Buf),
    mEp0Requested,
    DWC3_TRBCTL_CONTROL_DATA | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI
    );
  return Ep0Start (0);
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
  if (EFI_ERROR (Ep0Start (Phys))) {
    Ep0StallAndRestart ();
  }
}

/**
  The request is accepted: run the status stage as soon as the host asks
  for it (XferNotReady(Control Status)).
**/
STATIC
VOID
Ep0EnterWaitStatus (
  VOID
  )
{
  mEp0State = Ep0StateWaitStatus;
  if (mEp0StatusPending) {
    Ep0StartStatus (mEp0StatusPendingPhys);
  }
}

/**
  Answer an IN request with Length bytes of Data (internal requests).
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
  if ((Data != NULL) && (Length != 0) && (Data != mDma->Ep0Buf)) {
    CopyMem (mDma->Ep0Buf, Data, Length);
  }

  if (EFI_ERROR (Ep0StartInData ((UINT32)Length))) {
    Ep0StallAndRestart ();
  }
}

/**
  Internal request with no data stage accepted.
**/
STATIC
VOID
Ep0Ack (
  VOID
  )
{
  mEp0ThreeStage = FALSE;
  Ep0EnterWaitStatus ();
}

/**
  Data stage finished (XferComplete in Ep0StateData).
**/
STATIC
VOID
Ep0DataDone (
  VOID
  )
{
  UINT32  Residue;
  UINT32  Done;
  UINTN   Copy;

  MemoryFence ();
  Residue = mDma->Ep0Trb[0].Size & DWC3_TRB_SIZE_MASK;
  Done    = (Residue <= mEp0Requested) ? mEp0Requested - Residue : 0;

  if (!mEp0Delegated) {
    Ep0EnterWaitStatus ();
    return;
  }

  if (mEp0DataIn) {
    QueueTransferResult (
      0,
      EfiUsbEndpointDirectionDeviceTx,
      UsbTransferStatusComplete,
      MIN ((UINTN)Done, mEp0UserLength),
      mEp0UserBuffer
      );
    //
    // Status stage of a device-to-host request is the host's OUT ZLP; it
    // needs no decision from the caller and is run automatically.
    //
    mEp0CompatRxAllowed = TRUE;
    Ep0EnterWaitStatus ();
    return;
  }

  Copy = MIN ((UINTN)Done, mEp0UserLength);
  if (Copy != 0) {
    CopyMem (mEp0UserBuffer, mDma->Ep0Buf, Copy);
  }

  QueueTransferResult (0, EfiUsbEndpointDirectionDeviceRx, UsbTransferStatusComplete, Copy, mEp0UserBuffer);
  //
  // Host-to-device: the caller accepts the data with Transfer(0, Tx, 0) or
  // rejects it with a stall.
  //
  mEp0State = Ep0StateDelegatedStatus;
}

/**
  Status stage finished (XferComplete in Ep0StateStatus).
**/
STATIC
VOID
Ep0StatusDone (
  VOID
  )
{
  if (mEp0StatusNotify) {
    mEp0StatusNotify = FALSE;
    QueueTransferResult (0, mEp0StatusNotifyDir, UsbTransferStatusComplete, 0, mEp0StatusNotifyBuffer);
  }

  if (mEp0Delegated && mEp0DataIn && mEp0ThreeStage) {
    mEp0CompatStatusDone = TRUE;
  }

  Ep0StartSetup ();
}

/**
  Transfer() on endpoint 0, for a request handed over as
  EfiUsbMsgSetupPacket. See README.md for the sequences.
**/
STATIC
EFI_STATUS
Ep0UserTransfer (
  IN EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN UINTN                         Length,
  IN VOID                          *Buffer
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Tx;

  Tx = (BOOLEAN)(Direction == EfiUsbEndpointDirectionDeviceTx);

  //
  // Compatibility with callers that explicitly run the (host OUT ZLP)
  // status stage of a device-to-host request with Transfer(0, Rx, 0): the
  // driver already runs it, so only the completion message is produced.
  //
  if (!Tx && (Length == 0) && mEp0CompatRxAllowed) {
    mEp0CompatRxAllowed = FALSE;
    if (mEp0CompatStatusDone) {
      QueueTransferResult (0, EfiUsbEndpointDirectionDeviceRx, UsbTransferStatusComplete, 0, Buffer);
    } else {
      mEp0StatusNotify       = TRUE;
      mEp0StatusNotifyDir    = EfiUsbEndpointDirectionDeviceRx;
      mEp0StatusNotifyBuffer = Buffer;
    }

    return EFI_SUCCESS;
  }

  if (!mEp0Delegated) {
    return EFI_NOT_READY;
  }

  if ((mEp0State == Ep0StateDelegated) && mEp0ThreeStage) {
    //
    // Data stage, in the direction bmRequestType announced.
    //
    if ((Tx != mEp0DataIn) || ((Length != 0) && (Buffer == NULL))) {
      return EFI_INVALID_PARAMETER;
    }

    if (Tx) {
      Length = MIN (Length, (UINTN)mSetup.Length);
      if (Length > sizeof (mDma->Ep0Buf)) {
        return EFI_INVALID_PARAMETER;
      }

      if (Length != 0) {
        CopyMem (mDma->Ep0Buf, Buffer, Length);
      }

      mEp0UserBuffer = Buffer;
      mEp0UserLength = Length;
      Status         = Ep0StartInData ((UINT32)Length);
    } else {
      if (mSetup.Length > sizeof (mDma->Ep0Buf)) {
        return EFI_INVALID_PARAMETER;
      }

      mEp0UserBuffer = Buffer;
      mEp0UserLength = Length;
      Status         = Ep0StartOutData (mSetup.Length);
    }

    if (EFI_ERROR (Status)) {
      Ep0StallAndRestart ();
      return EFI_DEVICE_ERROR;
    }

    return EFI_SUCCESS;
  }

  if ((mEp0State == Ep0StateDelegated) || (mEp0State == Ep0StateDelegatedStatus)) {
    //
    // No data stage, or the caller's OUT data received: Transfer(0, Tx, 0)
    // accepts the request and lets the IN status stage (ZLP) run.
    //
    if (!Tx || (Length != 0)) {
      return EFI_INVALID_PARAMETER;
    }

    mEp0StatusNotify       = TRUE;
    mEp0StatusNotifyDir    = EfiUsbEndpointDirectionDeviceTx;
    mEp0StatusNotifyBuffer = Buffer;
    Ep0EnterWaitStatus ();
    return EFI_SUCCESS;
  }

  //
  // Data or status stage already running.
  //
  return EFI_NOT_READY;
}

// ---------------------------------------------------------------------------
// Standard requests
// ---------------------------------------------------------------------------

STATIC
CONST CHAR16 *
StringForIndex (
  IN UINT8  Index
  )
{
  if (Index == 0) {
    return NULL;
  }

  if (Index == mDeviceDesc.StrManufacturer) {
    return DWC3_DEV_MANUFACTURER;
  }

  if (Index == mDeviceDesc.StrProduct) {
    return DWC3_DEV_PRODUCT;
  }

  if (Index == mDeviceDesc.StrSerialNumber) {
    return mSerial;
  }

  return NULL;
}

/**
  Copy configuration Index into mDma->Ep0Buf as descriptor Type (CONFIG or
  OTHER_SPEED_CONFIGURATION) with bulk wMaxPacketSize for Speed.

  @return Number of bytes written.
**/
STATIC
UINTN
BuildConfigDescriptor (
  IN UINTN              Index,
  IN UINT8              Type,
  IN EFI_USB_BUS_SPEED  Speed
  )
{
  UINT8   *Buf;
  UINTN   Length;
  UINTN   Offset;
  UINT16  MaxPacket;

  Buf    = mDma->Ep0Buf;
  Length = mConfigs[Index].Length;
  CopyMem (Buf, mConfigs[Index].Blob, Length);
  Buf[1]    = Type;
  MaxPacket = BulkMaxPacket (Speed);

  for (Offset = 0; Offset + 2 <= Length && Buf[Offset] >= 2; Offset += Buf[Offset]) {
    if ((Buf[Offset + 1] == USB_DESC_TYPE_ENDPOINT) && (Offset + sizeof (USB_ENDPOINT_DESCRIPTOR) <= Length)) {
      WriteUnaligned16 ((UINT16 *)&Buf[Offset + 4], MaxPacket);
    }
  }

  return Length;
}

STATIC
VOID
HandleGetDescriptor (
  VOID
  )
{
  UINT8                  Type;
  UINT8                  Index;
  USB_DEVICE_DESCRIPTOR  Device;
  CONST CHAR16           *String;
  UINTN                  Length;
  UINT8                  *Buf;
  EFI_USB_BUS_SPEED      Other;

  Type  = (UINT8)(mSetup.Value >> 8);
  Index = (UINT8)mSetup.Value;
  Buf   = mDma->Ep0Buf;
  Other = (mSpeed == UsbBusSpeedFull) ? UsbBusSpeedHigh : UsbBusSpeedFull;

  switch (Type) {
    case USB_DESC_TYPE_DEVICE:
      CopyMem (&Device, &mDeviceDesc, sizeof (Device));
      Device.Length         = sizeof (Device);
      Device.DescriptorType = USB_DESC_TYPE_DEVICE;
      Device.MaxPacketSize0 = (UINT8)((mEp0MaxPacket == 512) ? 9 : mEp0MaxPacket);
      //
      // No BOS descriptor and no LPM: never claim more than USB 2.0.
      //
      if (Device.BcdUSB > DWC3_USB_BCD_USB20) {
        Device.BcdUSB = DWC3_USB_BCD_USB20;
      }

      Ep0Reply (&Device, sizeof (Device));
      return;

    case USB_DESC_TYPE_CONFIG:
      if (Index < mNumConfigs) {
        Length = BuildConfigDescriptor (Index, USB_DESC_TYPE_CONFIG, mSpeed);
        Ep0Reply (Buf, Length);
        return;
      }

      break;

    case DWC3_USB_DESC_OTHER_SPEED_CONFIG:
      if ((Index < mNumConfigs) && (mSpeed != UsbBusSpeedSuper) && (mSpeed != UsbBusSpeedLow)) {
        Length = BuildConfigDescriptor (Index, DWC3_USB_DESC_OTHER_SPEED_CONFIG, Other);
        Ep0Reply (Buf, Length);
        return;
      }

      break;

    case USB_DESC_TYPE_STRING:
      if (Index == 0) {
        Buf[0] = 4;
        Buf[1] = USB_DESC_TYPE_STRING;
        WriteUnaligned16 ((UINT16 *)&Buf[2], DWC3_USB_LANGID_EN_US);
        Ep0Reply (Buf, 4);
        return;
      }

      String = StringForIndex (Index);
      if (String != NULL) {
        Length = StrLen (String);
        Buf[0] = (UINT8)(2 + Length * sizeof (CHAR16));
        Buf[1] = USB_DESC_TYPE_STRING;
        CopyMem (&Buf[2], String, Length * sizeof (CHAR16));
        Ep0Reply (Buf, Buf[0]);
        return;
      }

      break;

    case DWC3_USB_DESC_DEVICE_QUALIFIER:
      if ((mSpeed == UsbBusSpeedSuper) || (mSpeed == UsbBusSpeedLow)) {
        break;
      }

      Buf[0] = 10;
      Buf[1] = DWC3_USB_DESC_DEVICE_QUALIFIER;
      WriteUnaligned16 ((UINT16 *)&Buf[2], MIN (mDeviceDesc.BcdUSB, (UINT16)DWC3_USB_BCD_USB20));
      Buf[4] = mDeviceDesc.DeviceClass;
      Buf[5] = mDeviceDesc.DeviceSubClass;
      Buf[6] = mDeviceDesc.DeviceProtocol;
      Buf[7] = 64;
      Buf[8] = (UINT8)mNumConfigs;
      Buf[9] = 0;
      Ep0Reply (Buf, 10);
      return;

    default:
      break;
  }

  Ep0StallAndRestart ();
}

/**
  USB 2.0 chapter 9 requests.

  @retval TRUE   The request was answered or stalled.
  @retval FALSE  The request is for the caller (interface GET_DESCRIPTOR).
**/
STATIC
BOOLEAN
HandleStandardRequest (
  VOID
  )
{
  UINT8    Recipient;
  UINT8    Buffer[2];
  UINTN    Index;
  UINT8    Phys;
  BOOLEAN  NoData;

  Recipient = mSetup.RequestType & DWC3_USB_RECIPIENT_MASK;
  NoData    = (BOOLEAN)(!mEp0DataIn && (mSetup.Length == 0));

  switch (mSetup.Request) {
    case USB_REQ_GET_DESCRIPTOR:
      if (!mEp0DataIn) {
        break;
      }

      if (Recipient == USB_TARGET_INTERFACE) {
        return FALSE;
      }

      if (Recipient == USB_TARGET_DEVICE) {
        HandleGetDescriptor ();
        return TRUE;
      }

      break;

    case USB_REQ_SET_ADDRESS:
      if (!NoData || (Recipient != USB_TARGET_DEVICE) || (mSetup.Value > 127)) {
        break;
      }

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
      return TRUE;

    case USB_REQ_SET_CONFIG:
      if (!NoData || (Recipient != USB_TARGET_DEVICE)) {
        break;
      }

      if ((mSetup.Value & 0xFF) == 0) {
        if (mConfigured) {
          Deconfigure (TRUE);
        }

        Ep0Ack ();
        return TRUE;
      }

      for (Index = 0; Index < mNumConfigs; Index++) {
        if (mConfigs[Index].Value == (UINT8)mSetup.Value) {
          if (!EFI_ERROR (Configure (Index))) {
            Ep0Ack ();
            return TRUE;
          }

          break;
        }
      }

      break;

    case USB_REQ_GET_CONFIG:
      if (!mEp0DataIn || (Recipient != USB_TARGET_DEVICE)) {
        break;
      }

      Buffer[0] = mConfigValue;
      Ep0Reply (Buffer, 1);
      return TRUE;

    case USB_REQ_GET_STATUS:
      if (!mEp0DataIn) {
        break;
      }

      Buffer[0] = 0;
      Buffer[1] = 0;
      if (Recipient == USB_TARGET_DEVICE) {
        Index = mConfigured ? mConfigIndex : 0;
        if ((mNumConfigs != 0) && ((mConfigs[Index].Attributes & BIT6) != 0)) {
          Buffer[0] |= BIT0;     // self-powered
        }

        if (mRemoteWakeup) {
          Buffer[0] |= BIT1;
        }
      } else if (Recipient == USB_TARGET_ENDPOINT) {
        if ((mSetup.Index & 0x0F) != 0) {
          Phys = PhysFromAddress ((UINT8)mSetup.Index);
          if (!mEp[Phys].Enabled) {
            break;
          }

          Buffer[0] = mEp[Phys].Stalled ? BIT0 : 0;
        }
      } else if ((Recipient != USB_TARGET_INTERFACE) || !mConfigured) {
        break;
      }

      Ep0Reply (Buffer, 2);
      return TRUE;

    case USB_REQ_CLEAR_FEATURE:
    case USB_REQ_SET_FEATURE:
      if (!NoData) {
        break;
      }

      if ((Recipient == USB_TARGET_ENDPOINT) && (mSetup.Value == USB_FEATURE_ENDPOINT_HALT)) {
        if ((mSetup.Index & 0x0F) == 0) {
          //
          // A halt of the default pipe clears itself on the next SETUP.
          //
          Ep0Ack ();
          return TRUE;
        }

        Phys = PhysFromAddress ((UINT8)mSetup.Index);
        if (mEp[Phys].Enabled &&
            !EFI_ERROR (BulkSetHalt (Phys, (BOOLEAN)(mSetup.Request == USB_REQ_SET_FEATURE))))
        {
          Ep0Ack ();
          return TRUE;
        }
      } else if ((Recipient == USB_TARGET_DEVICE) && (mSetup.Value == DWC3_USB_FEATURE_REMOTE_WAKEUP)) {
        mRemoteWakeup = (BOOLEAN)(mSetup.Request == USB_REQ_SET_FEATURE);
        Ep0Ack ();
        return TRUE;
      }

      break;

    case USB_REQ_GET_INTERFACE:
      if (!mEp0DataIn || (Recipient != USB_TARGET_INTERFACE) || !mConfigured ||
          (mSetup.Index >= mConfigs[mConfigIndex].NumInterfaces))
      {
        break;
      }

      Buffer[0] = 0;
      Ep0Reply (Buffer, 1);
      return TRUE;

    case USB_REQ_SET_INTERFACE:
      if (!NoData || (Recipient != USB_TARGET_INTERFACE) || !mConfigured || (mSetup.Value != 0) ||
          (mSetup.Index >= mConfigs[mConfigIndex].NumInterfaces))
      {
        break;
      }

      Ep0Ack ();
      return TRUE;

    default:
      break;
  }

  Ep0StallAndRestart ();
  return TRUE;
}

STATIC
VOID
HandleSetup (
  VOID
  )
{
  MemoryFence ();
  CopyMem (&mSetup, mDma->Setup, sizeof (mSetup));
  mEp0Stalled      = FALSE;
  mEp0Delegated    = FALSE;
  mEp0StatusNotify = FALSE;
  mEp0DataIn       = (BOOLEAN)((mSetup.RequestType & USB_ENDPOINT_DIR_IN) != 0);
  mEp0ThreeStage   = (BOOLEAN)(mSetup.Length != 0);

  if (((mSetup.RequestType & DWC3_USB_REQ_TYPE_MASK) == USB_REQ_TYPE_STANDARD) &&
      HandleStandardRequest ())
  {
    return;
  }

  //
  // Class, vendor (or interface GET_DESCRIPTOR): the caller answers.
  //
  mEp0Delegated        = TRUE;
  mEp0CompatRxAllowed  = FALSE;
  mEp0CompatStatusDone = FALSE;
  mEp0State            = Ep0StateDelegated;
  QueueMessage (EfiUsbMsgSetupPacket, &mSetup, sizeof (mSetup));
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
        Ep0DataDone ();
        break;

      case Ep0StateStatus:
        Ep0StatusDone ();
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
      // The host wants a data stage the request does not have, or in the
      // other direction: stall.
      //
      if (((mEp0State == Ep0StateData) && (Phys != mEp0DataPhys)) ||
          ((mEp0State == Ep0StateDelegated) && (!mEp0ThreeStage || (Phys != (mEp0DataIn ? 1 : 0)))))
      {
        DEBUG ((DEBUG_WARN, "Dwc3Dev: unexpected EP0 data stage on EP%u\n", Phys));
        Ep0StallAndRestart ();
      }

      break;

    case DWC3_DEPEVT_STATUS_CONTROL_STATUS:
      if (mEp0State == Ep0StateWaitStatus) {
        Ep0StartStatus (Phys);
      } else if ((mEp0State == Ep0StateData) || (mEp0State == Ep0StateDelegated) ||
                 (mEp0State == Ep0StateDelegatedStatus))
      {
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
  } else if (Type == DWC3_DEPEVT_XFERCOMPLETE) {
    BulkXferComplete (Phys, DWC3_DEPEVT_STATUS (Event));
  }
}

/**
  USB reset or disconnect: drop the configuration and the address, get EP0
  back to the SETUP phase. Running transfers are reported as aborted.
**/
STATIC
VOID
HandleBusReset (
  VOID
  )
{
  if (mConfigured) {
    Deconfigure (TRUE);
  }

  Wr (DWC3_DCFG, Rd (DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
  mRemoteWakeup        = FALSE;
  mEp0StatusNotify     = FALSE;
  mEp0CompatRxAllowed  = FALSE;
  mEp0CompatStatusDone = FALSE;
  mEp0Stalled          = FALSE;

  //
  // Abort an unfinished control transfer and re-arm SETUP (keep an already
  // armed SETUP TRB).
  //
  if ((mEp0State != Ep0StateSetup) || !mEp0Active[0]) {
    Ep0EndActive ();
    Ep0StartSetup ();
  }

  mEp0Delegated = FALSE;
}

STATIC
VOID
HandleConnectDone (
  VOID
  )
{
  UINT32  Speed;

  Speed = Rd (DWC3_DSTS) & DWC3_DSTS_CONNECTSPD;
  switch (Speed) {
    case DWC3_DSTS_HIGHSPEED:
      mSpeed        = UsbBusSpeedHigh;
      mEp0MaxPacket = 64;
      break;
    case DWC3_DSTS_FULLSPEED:
    case DWC3_DSTS_FULLSPEED_48:
      mSpeed        = UsbBusSpeedFull;
      mEp0MaxPacket = 64;
      break;
    case DWC3_DSTS_LOWSPEED:
      mSpeed        = UsbBusSpeedLow;
      mEp0MaxPacket = 8;
      break;
    default:
      mSpeed        = UsbBusSpeedSuper;
      mEp0MaxPacket = 512;
      break;
  }

  DEBUG ((DEBUG_INFO, "Dwc3Dev: connected, DSTS speed %u, EP0 MPS %u\n", Speed, mEp0MaxPacket));

  EpConfigure (0, DWC3_EP_TYPE_CONTROL, mEp0MaxPacket, DWC3_DEPCFG_ACTION_MODIFY);
  EpConfigure (1, DWC3_EP_TYPE_CONTROL, mEp0MaxPacket, DWC3_DEPCFG_ACTION_MODIFY);
  QueueMessage (EfiUsbMsgBusEventSpeed, &mSpeed, sizeof (mSpeed));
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
      if (mAttached) {
        mAttached = FALSE;
        QueueMessage (EfiUsbMsgBusEventDetach, NULL, 0);
      }

      mSuspended = FALSE;
      mSawReset  = FALSE;
      mSpeed     = UsbBusSpeedUnknown;
      HandleBusReset ();
      break;

    case DWC3_DEVT_RESET:
      DEBUG ((DEBUG_INFO, "Dwc3Dev: bus reset\n"));
      if (!mAttached) {
        mAttached = TRUE;
        QueueMessage (EfiUsbMsgBusEventAttach, NULL, 0);
      }

      mSawReset  = TRUE;
      mSuspended = FALSE;
      QueueMessage (EfiUsbMsgBusEventReset, NULL, 0);
      HandleBusReset ();
      break;

    case DWC3_DEVT_CONNECT_DONE:
      HandleConnectDone ();
      break;

    case DWC3_DEVT_SUSPEND:
      if (((DWC3_DEVT_INFO (Event) & 0xF) == DWC3_LINK_STATE_U3) && !mSuspended) {
        mSuspended = TRUE;
        QueueMessage (EfiUsbMsgBusEventSuspend, NULL, 0);
      }

      break;

    case DWC3_DEVT_WAKEUP:
      if (mSuspended) {
        mSuspended = FALSE;
        QueueMessage (EfiUsbMsgBusEventResume, NULL, 0);
      }

      break;

    case DWC3_DEVT_OVERFLOW:
      DEBUG ((DEBUG_ERROR, "Dwc3Dev: event buffer overflow\n"));
      break;

    default:
      break;
  }
}

/**
  Consume hardware events while the message queue has room for what one
  event can produce.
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
  MemoryFence ();
  for (Done = 0; Done < Count; Done += sizeof (UINT32)) {
    if (DWC3_DEV_MSG_QUEUE - mMsgCount < DWC3_DEV_MSG_HEADROOM) {
      break;
    }

    Event        = ((volatile UINT32 *)mDma->Events)[mEventOffset / sizeof (UINT32)];
    mEventOffset = (mEventOffset + sizeof (UINT32)) % DWC3_DEV_EVENT_BUF_BYTES;

    if ((Event & DWC3_EVENT_IS_DEVSPEC) == 0) {
      HandleEndpointEvent (Event);
    } else if (DWC3_EVENT_DEV_SPECIFIC (Event) == 0) {
      HandleDeviceEvent (Event);
    }
  }

  if (Done != 0) {
    Wr (DWC3_GEVNTCOUNT (0), Done);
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
  UINT32  HwParams3;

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

  HwParams3   = Rd (DWC3_GHWPARAMS3);
  mNumPhysEps = DWC3_GHWPARAMS3_NUM_EPS (HwParams3);
  mNumInEps   = DWC3_GHWPARAMS3_NUM_IN_EPS (HwParams3);
  if ((mNumPhysEps < 4) || (mNumPhysEps > DWC3_DEV_PHYS_EPS)) {
    mNumPhysEps = DWC3_DEV_PHYS_EPS;
  }

  if ((mNumInEps < 2) || (mNumInEps > DWC3_DEV_PHYS_EPS / 2)) {
    mNumInEps = DWC3_DEV_PHYS_EPS / 2;
  }

  DEBUG ((
    DEBUG_INFO,
    "Dwc3Dev: GSNPSID 0x%08x release 0x%08x, %u endpoints (%u IN)\n",
    SnpsId,
    mRevision,
    mNumPhysEps,
    mNumInEps
    ));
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
  Stop whatever the previous owner (ABL, or an earlier StartController())
  left running and detach all event buffers.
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

/**
  Reset all software state of the endpoints, keeping the policies and the
  descriptor bookkeeping.
**/
STATIC
VOID
ResetEndpointState (
  VOID
  )
{
  UINT8  Phys;

  for (Phys = 0; Phys < DWC3_DEV_PHYS_EPS; Phys++) {
    mEp[Phys].Enabled = FALSE;
    mEp[Phys].Stalled = FALSE;
    mEp[Phys].Busy    = FALSE;
    mEp[Phys].Started = FALSE;
    mEp[Phys].Mapping = NULL;
  }

  mEp0Active[0]        = FALSE;
  mEp0Active[1]        = FALSE;
  mEp0Delegated        = FALSE;
  mEp0StatusNotify     = FALSE;
  mEp0CompatRxAllowed  = FALSE;
  mEp0CompatStatusDone = FALSE;
  mEp0Stalled          = FALSE;
  mEp0StatusPending    = FALSE;
  mEp0State            = Ep0StateSetup;
  mEp0MaxPacket        = 64;
  mConfigured          = FALSE;
  mConfigValue         = 0;
  mConfigIndex         = 0;
  mSpeed               = UsbBusSpeedUnknown;
  mAttached            = FALSE;
  mSawReset            = FALSE;
  mSuspended           = FALSE;
  mRemoteWakeup        = FALSE;
  mMsgHead             = 0;
  mMsgCount            = 0;
}

/**
  StartController(): reset and program the controller and EP0, without
  connecting to the bus.
**/
STATIC
EFI_STATUS
ControllerInit (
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

  ResetEndpointState ();
  ZeroMem (mDma, sizeof (*mDma));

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

  mInitialized = TRUE;
  return EFI_SUCCESS;
}

/**
  Arm SETUP, enable device events and connect (D+ pull-up).
**/
STATIC
VOID
ControllerConnect (
  VOID
  )
{
  UINT32  Devten;

  Ep0StartSetup ();

  Devten = DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN |
           DWC3_DEVTEN_WKUPEVTEN | DWC3_DEVTEN_EVNTOVERFLOWEN;
  //
  // Before DWC_usb3 2.30a bit 6 is End Of Periodic Frame, not Suspend.
  //
  if ((mIp != DWC3_IP_DWC3) || (mRevision >= DWC3_REVISION_230A)) {
    Devten |= DWC3_DEVTEN_U3L2L1SUSPEN;
  }

  Wr (DWC3_DEVTEN, Devten);

  DctlWrite ((Rd (DWC3_DCTL) & ~DWC3_DCTL_CSFTRST) | DWC3_DCTL_RUN_STOP);
  if (!Poll (DWC3_DSTS, DWC3_DSTS_DEVCTRLHLT, 0, DWC3_DEV_HALT_TIMEOUT_US)) {
    DEBUG ((DEBUG_WARN, "Dwc3Dev: controller still halted after RUN_STOP\n"));
  }

  mRunning = TRUE;
  DEBUG ((DEBUG_INFO, "Dwc3Dev: running, DCFG 0x%08x DSTS 0x%08x\n", Rd (DWC3_DCFG), Rd (DWC3_DSTS)));
}

STATIC
VOID
FreeDescriptors (
  VOID
  )
{
  UINTN  Index;
  UINT8  Phys;

  for (Index = 0; Index < DWC3_DEV_MAX_CONFIGS; Index++) {
    if (mConfigs[Index].Blob != NULL) {
      FreePool (mConfigs[Index].Blob);
    }
  }

  ZeroMem (mConfigs, sizeof (mConfigs));
  ZeroMem (&mDeviceDesc, sizeof (mDeviceDesc));
  mNumConfigs = 0;
  for (Phys = 0; Phys < DWC3_DEV_PHYS_EPS; Phys++) {
    mEp[Phys].Defined = FALSE;
  }

  mHaveDescriptors = FALSE;
}

/**
  Disconnect from the bus and stop the controller. Accepted transfers are
  dropped without a message.

  @param[in] Release  FALSE at ExitBootServices: touch the hardware only,
                      no memory services.
**/
STATIC
VOID
ControllerStop (
  IN BOOLEAN  Release
  )
{
  UINT8  Phys;

  for (Phys = 2; Phys < DWC3_DEV_PHYS_EPS; Phys++) {
    if (mEp[Phys].Started) {
      EndTransfer (Phys, mEp[Phys].RscIdx);
      mEp[Phys].Started = FALSE;
    }

    if (Release && (mEp[Phys].Mapping != NULL)) {
      DmaUnmap (mEp[Phys].Mapping);
      mEp[Phys].Mapping = NULL;
    }

    mEp[Phys].Busy    = FALSE;
    mEp[Phys].Enabled = FALSE;
  }

  Ep0EndActive ();
  HaltController ();
  Wr (DWC3_DEVTEN, 0);
  Wr (DWC3_DALEPENA, 0);
  Wr (DWC3_GEVNTSIZ (0), DWC3_GEVNTSIZ_INTMASK);
  Wr (DWC3_GEVNTADRLO (0), 0);
  Wr (DWC3_GEVNTADRHI (0), 0);
  mRunning     = FALSE;
  mInitialized = FALSE;
  mConfigured  = FALSE;
  mMsgHead     = 0;
  mMsgCount    = 0;

  if (Release) {
    FreeDescriptors ();
  }
}

/**
  Copy the caller's descriptor tree: one serialized configuration
  descriptor per configuration (interfaces in table order, each followed by
  its endpoints), plus the endpoints of alternate setting 0.
**/
STATIC
EFI_STATUS
ParseDeviceInfo (
  IN EFI_USB_DEVICE_INFO  *Info
  )
{
  UINTN                         ConfigIdx;
  UINTN                         IfIdx;
  UINTN                         EpIdx;
  UINTN                         Total;
  UINTN                         Offset;
  EFI_USB_CONFIG_INFO           *Cfg;
  EFI_USB_INTERFACE_INFO        *If;
  EFI_USB_ENDPOINT_DESCRIPTOR   *EpDesc;
  DWC3_CONFIG                   *Config;
  UINT8                         *Blob;
  UINT8                         Number;
  UINT8                         Phys;
  UINTN                         Check;

  if ((Info->DeviceDescriptor == NULL) || (Info->ConfigInfoTable == NULL) ||
      (Info->DeviceDescriptor->NumConfigurations == 0) ||
      (Info->DeviceDescriptor->NumConfigurations > DWC3_DEV_MAX_CONFIGS))
  {
    return EFI_INVALID_PARAMETER;
  }

  FreeDescriptors ();
  CopyMem (&mDeviceDesc, Info->DeviceDescriptor, sizeof (mDeviceDesc));

  for (ConfigIdx = 0; ConfigIdx < mDeviceDesc.NumConfigurations; ConfigIdx++) {
    Cfg = Info->ConfigInfoTable[ConfigIdx];
    if ((Cfg == NULL) || (Cfg->ConfigDescriptor == NULL) || (Cfg->ConfigDescriptor->ConfigurationValue == 0) ||
        ((Cfg->ConfigDescriptor->NumInterfaces != 0) && (Cfg->InterfaceInfoTable == NULL)))
    {
      goto Invalid;
    }

    Total = sizeof (USB_CONFIG_DESCRIPTOR);
    for (IfIdx = 0; IfIdx < Cfg->ConfigDescriptor->NumInterfaces; IfIdx++) {
      If = Cfg->InterfaceInfoTable[IfIdx];
      if ((If == NULL) || (If->InterfaceDescriptor == NULL) ||
          ((If->InterfaceDescriptor->NumEndpoints != 0) && (If->EndpointDescriptorTable == NULL)))
      {
        goto Invalid;
      }

      Total += sizeof (USB_INTERFACE_DESCRIPTOR) +
               If->InterfaceDescriptor->NumEndpoints * sizeof (USB_ENDPOINT_DESCRIPTOR);
    }

    if (Total > DWC3_DEV_EP0_BUF_BYTES) {
      goto Invalid;
    }

    Blob = AllocateZeroPool (Total);
    if (Blob == NULL) {
      FreeDescriptors ();
      return EFI_OUT_OF_RESOURCES;
    }

    Config                = &mConfigs[ConfigIdx];
    Config->Blob          = Blob;
    Config->Length        = (UINT16)Total;
    Config->Value         = Cfg->ConfigDescriptor->ConfigurationValue;
    Config->NumInterfaces = Cfg->ConfigDescriptor->NumInterfaces;
    Config->Attributes    = Cfg->ConfigDescriptor->Attributes;
    mNumConfigs           = ConfigIdx + 1;

    CopyMem (Blob, Cfg->ConfigDescriptor, sizeof (USB_CONFIG_DESCRIPTOR));
    Blob[0] = sizeof (USB_CONFIG_DESCRIPTOR);
    Blob[1] = USB_DESC_TYPE_CONFIG;
    WriteUnaligned16 ((UINT16 *)&Blob[2], (UINT16)Total);
    Offset = sizeof (USB_CONFIG_DESCRIPTOR);

    for (IfIdx = 0; IfIdx < Config->NumInterfaces; IfIdx++) {
      If = Cfg->InterfaceInfoTable[IfIdx];
      CopyMem (&Blob[Offset], If->InterfaceDescriptor, sizeof (USB_INTERFACE_DESCRIPTOR));
      Blob[Offset]     = sizeof (USB_INTERFACE_DESCRIPTOR);
      Blob[Offset + 1] = USB_DESC_TYPE_INTERFACE;
      Offset          += sizeof (USB_INTERFACE_DESCRIPTOR);

      for (EpIdx = 0; EpIdx < If->InterfaceDescriptor->NumEndpoints; EpIdx++) {
        EpDesc = If->EndpointDescriptorTable[EpIdx];
        if (EpDesc == NULL) {
          goto Invalid;
        }

        //
        // This protocol (and this driver) only does bulk.
        //
        if ((EpDesc->Attributes & USB_ENDPOINT_TYPE_MASK) != USB_ENDPOINT_BULK) {
          DEBUG ((DEBUG_ERROR, "Dwc3Dev: endpoint 0x%02x is not bulk\n", EpDesc->EndpointAddress));
          FreeDescriptors ();
          return EFI_UNSUPPORTED;
        }

        Number = EpDesc->EndpointAddress & 0x0F;
        Phys   = PhysFromAddress (EpDesc->EndpointAddress);
        if ((Number == 0) || ((EpDesc->EndpointAddress & 0x70) != 0) || (Phys >= mNumPhysEps) ||
            (((EpDesc->EndpointAddress & USB_ENDPOINT_DIR_IN) != 0) && (Number >= mNumInEps)))
        {
          DEBUG ((DEBUG_ERROR, "Dwc3Dev: endpoint 0x%02x not available\n", EpDesc->EndpointAddress));
          goto Invalid;
        }

        CopyMem (&Blob[Offset], EpDesc, sizeof (USB_ENDPOINT_DESCRIPTOR));
        Blob[Offset]     = sizeof (USB_ENDPOINT_DESCRIPTOR);
        Blob[Offset + 1] = USB_DESC_TYPE_ENDPOINT;
        Offset          += sizeof (USB_ENDPOINT_DESCRIPTOR);

        if (If->InterfaceDescriptor->AlternateSetting != 0) {
          continue;
        }

        for (Check = 0; Check < Config->NumEps; Check++) {
          if (Config->EpAddress[Check] == EpDesc->EndpointAddress) {
            goto Invalid;
          }
        }

        Config->EpAddress[Config->NumEps++] = EpDesc->EndpointAddress;
        mEp[Phys].Defined                   = TRUE;
      }
    }
  }

  mHaveDescriptors = TRUE;
  return EFI_SUCCESS;

Invalid:
  FreeDescriptors ();
  return EFI_INVALID_PARAMETER;
}

/**
  Stable serial number: the root "serial-number" property of the DTB the
  boot loader passed (gFdtHobGuid), else a fixed string.
**/
STATIC
VOID
InitSerialNumber (
  VOID
  )
{
  VOID         *Hob;
  CONST VOID   *Fdt;
  CONST CHAR8  *Prop;
  INT32        Len;
  UINTN        Index;
  UINTN        Out;

  StrCpyS (mSerial, ARRAY_SIZE (mSerial), DWC3_DEV_SERIAL_FALLBACK);

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64))) {
    return;
  }

  Fdt = (CONST VOID *)(UINTN)ReadUnaligned64 (GET_GUID_HOB_DATA (Hob));
  if ((Fdt == NULL) || (FdtCheckHeader (Fdt) != 0)) {
    return;
  }

  Prop = FdtGetProp (Fdt, 0, "serial-number", &Len);
  if ((Prop == NULL) || (Len <= 1)) {
    return;
  }

  Out = 0;
  for (Index = 0; (Index < (UINTN)Len) && (Prop[Index] != '\0') && (Out < DWC3_DEV_SERIAL_MAX_CHARS); Index++) {
    if ((Prop[Index] >= 0x20) && (Prop[Index] <= 0x7E)) {
      mSerial[Out++] = (CHAR16)Prop[Index];
    }
  }

  if (Out == 0) {
    StrCpyS (mSerial, ARRAY_SIZE (mSerial), DWC3_DEV_SERIAL_FALLBACK);
    return;
  }

  mSerial[Out] = L'\0';
}

// ---------------------------------------------------------------------------
// EFI_USBFN_IO_PROTOCOL
// ---------------------------------------------------------------------------

STATIC
BOOLEAN
ValidDirection (
  IN EFI_USBFN_ENDPOINT_DIRECTION  Direction
  )
{
  return (BOOLEAN)((Direction == EfiUsbEndpointDirectionDeviceTx) ||
                   (Direction == EfiUsbEndpointDirectionDeviceRx));
}

STATIC
EFI_STATUS
EFIAPI
Dwc3DetectPort (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  OUT EFI_USBFN_PORT_TYPE    *PortType
  )
{
  if ((This == NULL) || (PortType == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // BC1.2 charger detection belongs to the charger IC (MAX77759) and is not
  // reachable from here. A host that resets the bus is at least a standard
  // downstream port (a CDP cannot be told apart).
  //
  if (mRunning && mSawReset) {
    *PortType = EfiUsbStandardDownstreamPort;
    return EFI_SUCCESS;
  }

  *PortType = EfiUsbUnknownPort;
  return EFI_NOT_READY;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3ConfigureEnableEndpoints (
  IN     EFI_USBFN_IO_PROTOCOL  *This,
  OUT    EFI_USB_DEVICE_INFO    *DeviceInfo
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;

  if ((This == NULL) || (DeviceInfo == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();

  if (mRunning) {
    ControllerStop (TRUE);
  }

  //
  // Callers of protocol revision 0x00010000 have no StartController().
  //
  if (!mInitialized) {
    Status = ControllerInit ();
    if (EFI_ERROR (Status)) {
      Unlock (OldTpl);
      return EFI_DEVICE_ERROR;
    }
  }

  Status = ParseDeviceInfo (DeviceInfo);
  if (!EFI_ERROR (Status)) {
    ControllerConnect ();
  }

  Unlock (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetEndpointMaxPacketSize (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  IN  EFI_USB_ENDPOINT_TYPE  EndpointType,
  IN  EFI_USB_BUS_SPEED      BusSpeed,
  OUT UINT16                 *MaxPacketSize
  )
{
  if ((This == NULL) || (MaxPacketSize == NULL) || (BusSpeed > UsbBusSpeedMaximum)) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Unknown: the fastest speed this driver runs at.
  //
  if (BusSpeed == UsbBusSpeedUnknown) {
    BusSpeed = UsbBusSpeedHigh;
  }

  switch (EndpointType) {
    case UsbEndpointControl:
      *MaxPacketSize = (BusSpeed == UsbBusSpeedSuper) ? 512 : ((BusSpeed == UsbBusSpeedLow) ? 8 : 64);
      return EFI_SUCCESS;

    case UsbEndpointBulk:
      if (BusSpeed == UsbBusSpeedLow) {
        return EFI_INVALID_PARAMETER;
      }

      *MaxPacketSize = BulkMaxPacket (BusSpeed);
      return EFI_SUCCESS;

    default:
      return EFI_INVALID_PARAMETER;
  }
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetDeviceInfo (
  IN     EFI_USBFN_IO_PROTOCOL     *This,
  IN     EFI_USBFN_DEVICE_INFO_ID  Id,
  IN OUT UINTN                     *BufferSize,
  OUT    VOID                      *Buffer OPTIONAL
  )
{
  CONST CHAR16  *String;
  UINTN         Size;

  if ((This == NULL) || (BufferSize == NULL) || ((*BufferSize != 0) && (Buffer == NULL))) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Id) {
    case EfiUsbDeviceInfoSerialNumber:
      String = mSerial;
      break;
    case EfiUsbDeviceInfoManufacturerName:
      String = DWC3_DEV_MANUFACTURER;
      break;
    case EfiUsbDeviceInfoProductName:
      String = DWC3_DEV_PRODUCT;
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }

  Size = StrSize (String);
  if ((Buffer == NULL) || (*BufferSize < Size)) {
    *BufferSize = Size;
    return EFI_BUFFER_TOO_SMALL;
  }

  CopyMem (Buffer, String, Size);
  *BufferSize = Size;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetVendorIdProductId (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  OUT UINT16                 *Vid,
  OUT UINT16                 *Pid
  )
{
  if ((This == NULL) || (Vid == NULL) || (Pid == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *Vid = DWC3_DEV_VENDOR_ID;
  *Pid = DWC3_DEV_PRODUCT_ID;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3AbortTransfer (
  IN  EFI_USBFN_IO_PROTOCOL         *This,
  IN  UINT8                         EndpointIndex,
  IN  EFI_USBFN_ENDPOINT_DIRECTION  Direction
  )
{
  EFI_TPL  OldTpl;
  UINT8    Phys;

  if ((This == NULL) || !ValidDirection (Direction)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();

  if (EndpointIndex == 0) {
    //
    // A control transfer cannot be resumed: end it with a protocol stall.
    //
    if (mRunning && mEp0Delegated) {
      Ep0StallAndRestart ();
    }

    Unlock (OldTpl);
    return EFI_SUCCESS;
  }

  Phys = FindEp (EndpointIndex, Direction);
  if (Phys == 0) {
    Unlock (OldTpl);
    return EFI_INVALID_PARAMETER;
  }

  //
  // The caller gets its buffer back now; no completion message follows.
  //
  BulkStop (Phys, TRUE, FALSE);
  Unlock (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetEndpointStallState (
  IN     EFI_USBFN_IO_PROTOCOL         *This,
  IN     UINT8                         EndpointIndex,
  IN     EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN OUT BOOLEAN                       *State
  )
{
  UINT8  Phys;

  if ((This == NULL) || (State == NULL) || !ValidDirection (Direction)) {
    return EFI_INVALID_PARAMETER;
  }

  if (EndpointIndex == 0) {
    *State = mEp0Stalled;
    return EFI_SUCCESS;
  }

  Phys = FindEp (EndpointIndex, Direction);
  if (Phys == 0) {
    return EFI_INVALID_PARAMETER;
  }

  *State = mEp[Phys].Stalled;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3SetEndpointStallState (
  IN     EFI_USBFN_IO_PROTOCOL         *This,
  IN     UINT8                         EndpointIndex,
  IN     EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN OUT BOOLEAN                       *State
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;
  UINT8       Phys;

  if ((This == NULL) || (State == NULL) || !ValidDirection (Direction)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();
  if (!mRunning) {
    Unlock (OldTpl);
    return EFI_NOT_READY;
  }

  if (EndpointIndex == 0) {
    //
    // Protocol stall of the current control transfer (the caller's way to
    // reject a class/vendor request). It clears itself on the next SETUP,
    // so clearing it explicitly is a no-op.
    //
    if (*State) {
      Ep0StallAndRestart ();
    }

    Unlock (OldTpl);
    return EFI_SUCCESS;
  }

  Phys = FindEp (EndpointIndex, Direction);
  if (Phys == 0) {
    Unlock (OldTpl);
    return EFI_INVALID_PARAMETER;
  }

  Status = BulkSetHalt (Phys, *State);
  Unlock (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3EventHandler (
  IN     EFI_USBFN_IO_PROTOCOL      *This,
  OUT    EFI_USBFN_MESSAGE          *Message,
  IN OUT UINTN                      *PayloadSize,
  OUT    EFI_USBFN_MESSAGE_PAYLOAD  *Payload
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;
  DWC3_MSG    *Msg;

  if ((This == NULL) || (Message == NULL) || (PayloadSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();

  if (mRunning) {
    ProcessEvents ();
  }

  if (mMsgCount == 0) {
    *Message     = EfiUsbMsgNone;
    *PayloadSize = 0;
    Unlock (OldTpl);
    return mInitialized ? EFI_SUCCESS : EFI_NOT_READY;
  }

  Msg      = &mMsgQueue[mMsgHead];
  *Message = Msg->Message;
  if ((Msg->PayloadSize != 0) && ((Payload == NULL) || (*PayloadSize < Msg->PayloadSize))) {
    *PayloadSize = Msg->PayloadSize;
    Status       = EFI_BUFFER_TOO_SMALL;
  } else {
    if (Msg->PayloadSize != 0) {
      CopyMem (Payload, &Msg->Payload, Msg->PayloadSize);
    }

    *PayloadSize = Msg->PayloadSize;
    mMsgHead     = (mMsgHead + 1) % DWC3_DEV_MSG_QUEUE;
    mMsgCount--;
    Status = EFI_SUCCESS;
  }

  Unlock (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3Transfer (
  IN     EFI_USBFN_IO_PROTOCOL         *This,
  IN     UINT8                         EndpointIndex,
  IN     EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN OUT UINTN                         *BufferSize,
  IN OUT VOID                          *Buffer
  )
{
  EFI_STATUS        Status;
  EFI_TPL           OldTpl;
  UINT8             Phys;
  DWC3_EP           *Ep;
  UINTN             Length;
  UINTN             Mapped;
  DWC3_XFER_BUFFER  *Known;

  if ((This == NULL) || (BufferSize == NULL) || !ValidDirection (Direction)) {
    return EFI_INVALID_PARAMETER;
  }

  Length = *BufferSize;
  if ((Length > DWC3_DEV_MAX_TRANSFER_BYTES) || ((Length != 0) && (Buffer == NULL))) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();
  if (!mRunning) {
    Unlock (OldTpl);
    return EFI_NOT_READY;
  }

  if (EndpointIndex == 0) {
    Status = Ep0UserTransfer (Direction, Length, Buffer);
    Unlock (OldTpl);
    return Status;
  }

  Phys = FindEp (EndpointIndex, Direction);
  if (Phys == 0) {
    Unlock (OldTpl);
    return EFI_INVALID_PARAMETER;
  }

  Ep = &mEp[Phys];
  if (Ep->Busy) {
    Unlock (OldTpl);
    return EFI_NOT_READY;
  }

  //
  // Device address of the buffer: direct for AllocateTransferBuffer()
  // memory (uncached), through DmaMap() (cache maintenance or bounce
  // buffer) for anything else.
  //
  Ep->Mapping = NULL;
  if (Length == 0) {
    Ep->DevAddr = DmaDev (mDma->Scratch);
  } else {
    Known = FindXferBuffer (Buffer, Length);
    if (Known != NULL) {
      Ep->DevAddr = Known->Dev + ((UINTN)Buffer - (UINTN)Known->Host);
    } else {
      Mapped = Length;
      Status = DmaMap (
                 (Direction == EfiUsbEndpointDirectionDeviceTx) ? MapOperationBusMasterRead : MapOperationBusMasterWrite,
                 Buffer,
                 &Mapped,
                 &Ep->DevAddr,
                 &Ep->Mapping
                 );
      if (EFI_ERROR (Status) || (Mapped < Length)) {
        if (!EFI_ERROR (Status)) {
          DmaUnmap (Ep->Mapping);
        }

        Ep->Mapping = NULL;
        Unlock (OldTpl);
        return EFI_OUT_OF_RESOURCES;
      }
    }
  }

  Ep->Buffer  = Buffer;
  Ep->Length  = Length;
  Ep->Busy    = TRUE;
  Ep->Started = FALSE;

  //
  // Runs now if the host has selected a configuration with this endpoint
  // and it is not halted; otherwise it waits for that.
  //
  Status = BulkKick (Phys);
  if (EFI_ERROR (Status)) {
    BulkFinish (Phys, UsbTransferStatusAborted, 0, FALSE);
    Status = EFI_DEVICE_ERROR;
  }

  Unlock (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetMaxTransferSize (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  OUT UINTN                  *MaxTransferSize
  )
{
  if ((This == NULL) || (MaxTransferSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *MaxTransferSize = DWC3_DEV_MAX_TRANSFER_BYTES;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3AllocateTransferBuffer (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  IN  UINTN                  Size,
  OUT VOID                   **Buffer
  )
{
  EFI_STATUS        Status;
  EFI_TPL           OldTpl;
  DWC3_XFER_BUFFER  *Entry;
  UINTN             Bytes;

  if ((This == NULL) || (Buffer == NULL) || (Size == 0) || (Size > MAX_UINTN - EFI_PAGE_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }

  Entry = AllocateZeroPool (sizeof (*Entry));
  if (Entry == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Entry->Size  = Size;
  Entry->Pages = EFI_SIZE_TO_PAGES (Size);
  Status       = DmaAllocateBuffer (EfiBootServicesData, Entry->Pages, &Entry->Host);
  if (EFI_ERROR (Status)) {
    FreePool (Entry);
    return EFI_OUT_OF_RESOURCES;
  }

  Bytes  = EFI_PAGES_TO_SIZE (Entry->Pages);
  Status = DmaMap (MapOperationBusMasterCommonBuffer, Entry->Host, &Bytes, &Entry->Dev, &Entry->Mapping);
  if (EFI_ERROR (Status)) {
    DmaFreeBuffer (Entry->Pages, Entry->Host);
    FreePool (Entry);
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Entry->Host, EFI_PAGES_TO_SIZE (Entry->Pages));

  OldTpl = Lock ();
  InsertTailList (&mXferBuffers, &Entry->Link);
  Unlock (OldTpl);

  *Buffer = Entry->Host;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3FreeTransferBuffer (
  IN  EFI_USBFN_IO_PROTOCOL  *This,
  IN  VOID                   *Buffer
  )
{
  EFI_TPL           OldTpl;
  LIST_ENTRY        *Link;
  DWC3_XFER_BUFFER  *Entry;
  DWC3_XFER_BUFFER  *Found;

  if ((This == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Found  = NULL;
  OldTpl = Lock ();
  for (Link = GetFirstNode (&mXferBuffers); !IsNull (&mXferBuffers, Link); Link = GetNextNode (&mXferBuffers, Link)) {
    Entry = BASE_CR (Link, DWC3_XFER_BUFFER, Link);
    if (Entry->Host == Buffer) {
      Found = Entry;
      RemoveEntryList (&Entry->Link);
      break;
    }
  }

  Unlock (OldTpl);

  if (Found == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  DmaUnmap (Found->Mapping);
  DmaFreeBuffer (Found->Pages, Found->Host);
  FreePool (Found);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3StartController (
  IN  EFI_USBFN_IO_PROTOCOL  *This
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();
  if (mInitialized) {
    ControllerStop (TRUE);
  }

  Status = ControllerInit ();
  Unlock (OldTpl);
  return EFI_ERROR (Status) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3StopController (
  IN  EFI_USBFN_IO_PROTOCOL  *This
  )
{
  EFI_TPL  OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = Lock ();
  if (mInitialized) {
    ControllerStop (TRUE);
  }

  Unlock (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Dwc3SetEndpointPolicy (
  IN  EFI_USBFN_IO_PROTOCOL         *This,
  IN  UINT8                         EndpointIndex,
  IN  EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN  EFI_USBFN_POLICY_TYPE         PolicyType,
  IN  UINTN                         BufferSize,
  IN  VOID                          *Buffer
  )
{
  EFI_TPL  OldTpl;
  UINT8    Phys;

  if ((This == NULL) || (EndpointIndex == 0) || (EndpointIndex > 15) || !ValidDirection (Direction)) {
    return EFI_INVALID_PARAMETER;
  }

  switch (PolicyType) {
    case EfiUsbPolicyZeroLengthTermination:
      if ((Buffer == NULL) || (BufferSize < sizeof (BOOLEAN))) {
        return EFI_INVALID_PARAMETER;
      }

      //
      // The policy is applied to each Transfer() when it is accepted, so it
      // may change at any time (the specification only allows it while the
      // controller is stopped).
      //
      Phys   = (UINT8)((EndpointIndex << 1) | ((Direction == EfiUsbEndpointDirectionDeviceTx) ? 1 : 0));
      OldTpl = Lock ();
      mEp[Phys].Zlt = (BOOLEAN)(*(BOOLEAN *)Buffer != FALSE);
      Unlock (OldTpl);
      return EFI_SUCCESS;

    case EfiUsbPolicyMaxTransactionSize:
    case EfiUsbPolicyZeroLengthTerminationSupport:
      //
      // Read-only.
      //
      return EFI_UNSUPPORTED;

    case EfiUsbPolicyUndefined:
      return EFI_INVALID_PARAMETER;

    default:
      return EFI_UNSUPPORTED;
  }
}

STATIC
EFI_STATUS
EFIAPI
Dwc3GetEndpointPolicy (
  IN     EFI_USBFN_IO_PROTOCOL         *This,
  IN     UINT8                         EndpointIndex,
  IN     EFI_USBFN_ENDPOINT_DIRECTION  Direction,
  IN     EFI_USBFN_POLICY_TYPE         PolicyType,
  IN OUT UINTN                         *BufferSize,
  IN OUT VOID                          *Buffer
  )
{
  UINTN  Needed;
  UINT8  Phys;

  if ((This == NULL) || (BufferSize == NULL) || (EndpointIndex == 0) || (EndpointIndex > 15) ||
      !ValidDirection (Direction))
  {
    return EFI_INVALID_PARAMETER;
  }

  switch (PolicyType) {
    case EfiUsbPolicyMaxTransactionSize:
      Needed = sizeof (UINT32);
      break;
    case EfiUsbPolicyZeroLengthTerminationSupport:
    case EfiUsbPolicyZeroLengthTermination:
      Needed = sizeof (BOOLEAN);
      break;
    case EfiUsbPolicyUndefined:
      return EFI_INVALID_PARAMETER;
    default:
      return EFI_UNSUPPORTED;
  }

  if ((Buffer == NULL) || (*BufferSize < Needed)) {
    *BufferSize = Needed;
    return EFI_BUFFER_TOO_SMALL;
  }

  Phys = (UINT8)((EndpointIndex << 1) | ((Direction == EfiUsbEndpointDirectionDeviceTx) ? 1 : 0));
  switch (PolicyType) {
    case EfiUsbPolicyMaxTransactionSize:
      WriteUnaligned32 ((UINT32 *)Buffer, DWC3_DEV_MAX_TRANSFER_BYTES);
      break;
    case EfiUsbPolicyZeroLengthTerminationSupport:
      *(BOOLEAN *)Buffer = TRUE;
      break;
    default:
      *(BOOLEAN *)Buffer = mEp[Phys].Zlt;
      break;
  }

  *BufferSize = Needed;
  return EFI_SUCCESS;
}

STATIC EFI_USBFN_IO_PROTOCOL  mUsbFnIo = {
  EFI_USBFN_IO_PROTOCOL_REVISION,
  Dwc3DetectPort,
  Dwc3ConfigureEnableEndpoints,
  Dwc3GetEndpointMaxPacketSize,
  Dwc3GetDeviceInfo,
  Dwc3GetVendorIdProductId,
  Dwc3AbortTransfer,
  Dwc3GetEndpointStallState,
  Dwc3SetEndpointStallState,
  Dwc3EventHandler,
  Dwc3Transfer,
  Dwc3GetMaxTransferSize,
  Dwc3AllocateTransferBuffer,
  Dwc3FreeTransferBuffer,
  Dwc3StartController,
  Dwc3StopController,
  Dwc3SetEndpointPolicy,
  Dwc3GetEndpointPolicy
};

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  //
  // Hardware only: memory services must not be used here.
  //
  if (mInitialized) {
    ControllerStop (FALSE);
  }
}

/**
  Driver entry point: stop the controller the boot loader left running and
  install EFI_USBFN_IO_PROTOCOL. The port is activated by
  ConfigureEnableEndpoints().
**/
EFI_STATUS
EFIAPI
Dwc3UsbDeviceDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *Buffer;
  UINTN       Bytes;
  VOID        *Mapping;
  EFI_HANDLE  Handle;

  mBase   = (UINTN)DWC3_DEV_BASE;
  mPhyCon = (UINTN)DWC3_DEV_PHYCON_BASE;

  Status = IdentifyCore ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // ABL's fastboot left the device controller running with event buffers
  // in boot loader memory: stop it now, before that memory gets reused.
  //
  Status = QuiesceController ();
  if (EFI_ERROR (Status)) {
    return Status;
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

  mDma = Buffer;
  ZeroMem (mDma, sizeof (*mDma));
  ZeroMem (mEp, sizeof (mEp));
  ResetEndpointState ();
  InitSerialNumber ();

  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &mExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    DmaUnmap (Mapping);
    DmaFreeBuffer (EFI_SIZE_TO_PAGES (sizeof (DWC3_DMA_AREA)), Buffer);
    mDma = NULL;
    return Status;
  }

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiUsbFunctionIoProtocolGuid,
                  &mUsbFnIo,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mExitBootServicesEvent);
    DmaUnmap (Mapping);
    DmaFreeBuffer (EFI_SIZE_TO_PAGES (sizeof (DWC3_DMA_AREA)), Buffer);
    mDma = NULL;
  }

  return Status;
}
