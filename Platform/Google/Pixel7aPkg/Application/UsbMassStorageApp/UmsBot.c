/** @file
  USB Mass Storage Class, Bulk-Only Transport 1.0 device state machine on
  top of EFI_USBFN_IO_PROTOCOL.

  The state machine is event driven: UmsPoll() performs the pending action
  of the current state (queue a CBW receive, queue a CSW, keep the pipes
  halted after an invalid CBW) and then handles one message returned by
  EFI_USBFN_IO_PROTOCOL.EventHandler(). Data stages are double buffered:
  while one buffer is on the bus, the other one is read from (IN) or
  written to (OUT) the LUN's BlockIo.

  Host/device data length and direction mismatches follow BOT 1.0 section
  6.7 ("the thirteen cases"); see UmsStartCommand() and
  UmsFinishDataStage().

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>

#include "UmsInternal.h"

//
// Standard requests and features (USB 2.0 chapter 9).
//
#define UMS_REQ_TYPE_MASK        0x60
#define UMS_REQ_TYPE_STANDARD    0x00
#define UMS_REQ_TYPE_CLASS       0x20
#define UMS_REQ_RECIPIENT_MASK   0x1F
#define UMS_REQ_RECIPIENT_IFACE  0x01
#define UMS_REQ_RECIPIENT_EP     0x02
#define UMS_REQ_DIR_IN           0x80
#define UMS_REQ_CLEAR_FEATURE    0x01
#define UMS_FEATURE_EP_HALT      0x00

//
// Descriptors handed to ConfigureEnableEndpoints(). Per the protocol, the
// USB function driver ignores bMaxPacketSize0 and wMaxPacketSize and uses
// the values right for the negotiated speed, so one set covers full and
// high speed.
//
STATIC EFI_USB_DEVICE_DESCRIPTOR  mDeviceDescriptor = {
  sizeof (EFI_USB_DEVICE_DESCRIPTOR),   // Length
  USB_DESC_TYPE_DEVICE,                 // DescriptorType
  0x0200,                               // BcdUSB
  0x00,                                 // DeviceClass: per interface
  0x00,                                 // DeviceSubClass
  0x00,                                 // DeviceProtocol
  64,                                   // MaxPacketSize0
  0,                                    // IdVendor (set at run time)
  0,                                    // IdProduct (set at run time)
  0x0100,                               // BcdDevice
  1,                                    // StrManufacturer
  2,                                    // StrProduct
  3,                                    // StrSerialNumber (BOT 4.1.1)
  1                                     // NumConfigurations
};

STATIC EFI_USB_CONFIG_DESCRIPTOR  mConfigDescriptor = {
  sizeof (EFI_USB_CONFIG_DESCRIPTOR),   // Length
  USB_DESC_TYPE_CONFIG,                 // DescriptorType
  sizeof (EFI_USB_CONFIG_DESCRIPTOR) +  // TotalLength
  sizeof (EFI_USB_INTERFACE_DESCRIPTOR) +
  2 * sizeof (EFI_USB_ENDPOINT_DESCRIPTOR),
  1,                                    // NumInterfaces
  1,                                    // ConfigurationValue
  0,                                    // Configuration
  0xC0,                                 // Attributes: self-powered
  0x32                                  // MaxPower: 100 mA
};

STATIC EFI_USB_INTERFACE_DESCRIPTOR  mInterfaceDescriptor = {
  sizeof (EFI_USB_INTERFACE_DESCRIPTOR), // Length
  USB_DESC_TYPE_INTERFACE,               // DescriptorType
  0,                                     // InterfaceNumber
  0,                                     // AlternateSetting
  2,                                     // NumEndpoints
  0x08,                                  // InterfaceClass: Mass Storage
  0x06,                                  // InterfaceSubClass: SCSI transparent
  0x50,                                  // InterfaceProtocol: Bulk-Only
  0                                      // Interface
};

STATIC EFI_USB_ENDPOINT_DESCRIPTOR  mBulkInDescriptor = {
  sizeof (EFI_USB_ENDPOINT_DESCRIPTOR), // Length
  USB_DESC_TYPE_ENDPOINT,               // DescriptorType
  0x80 | UMS_BULK_EP,                   // EndpointAddress: IN
  0x02,                                 // Attributes: bulk
  512,                                  // MaxPacketSize (high speed)
  0                                     // Interval
};

STATIC EFI_USB_ENDPOINT_DESCRIPTOR  mBulkOutDescriptor = {
  sizeof (EFI_USB_ENDPOINT_DESCRIPTOR), // Length
  USB_DESC_TYPE_ENDPOINT,               // DescriptorType
  UMS_BULK_EP,                          // EndpointAddress: OUT
  0x02,                                 // Attributes: bulk
  512,                                  // MaxPacketSize (high speed)
  0                                     // Interval
};

STATIC EFI_USB_ENDPOINT_DESCRIPTOR  *mEndpointTable[2] = {
  &mBulkInDescriptor,
  &mBulkOutDescriptor
};

STATIC EFI_USB_INTERFACE_INFO  mInterfaceInfo = {
  &mInterfaceDescriptor,
  mEndpointTable
};

STATIC EFI_USB_INTERFACE_INFO  *mInterfaceInfoTable[1] = {
  &mInterfaceInfo
};

STATIC EFI_USB_CONFIG_INFO  mConfigInfo = {
  &mConfigDescriptor,
  mInterfaceInfoTable
};

STATIC EFI_USB_CONFIG_INFO  *mConfigInfoTable[1] = {
  &mConfigInfo
};

STATIC EFI_USB_DEVICE_INFO  mDeviceInfo = {
  &mDeviceDescriptor,
  mConfigInfoTable
};

STATIC
VOID
UmsPutLe32 (
  OUT UINT8   *Buffer,
  IN  UINT32  Value
  )
{
  Buffer[0] = (UINT8)Value;
  Buffer[1] = (UINT8)(Value >> 8);
  Buffer[2] = (UINT8)(Value >> 16);
  Buffer[3] = (UINT8)(Value >> 24);
}

STATIC
UINT32
UmsGetLe32 (
  IN CONST UINT8  *Buffer
  )
{
  return (UINT32)Buffer[0] | ((UINT32)Buffer[1] << 8) |
         ((UINT32)Buffer[2] << 16) | ((UINT32)Buffer[3] << 24);
}

/**
  TRUE if the bulk endpoint in direction Dir is halted. A USB function
  driver that cannot report it is treated as "not halted".
**/
STATIC
BOOLEAN
UmsIsHalted (
  IN UMS_DEVICE                    *Dev,
  IN EFI_USBFN_ENDPOINT_DIRECTION  Dir
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Halted;

  Halted = FALSE;
  Status = Dev->UsbFn->GetEndpointStallState (Dev->UsbFn, UMS_BULK_EP, Dir, &Halted);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  return Halted;
}

STATIC
VOID
UmsSetHalt (
  IN UMS_DEVICE                    *Dev,
  IN EFI_USBFN_ENDPOINT_DIRECTION  Dir,
  IN BOOLEAN                       Halt
  )
{
  EFI_STATUS  Status;
  BOOLEAN     State;

  State  = Halt;
  Status = Dev->UsbFn->SetEndpointStallState (Dev->UsbFn, UMS_BULK_EP, Dir, &State);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Ums: SetEndpointStallState(%d, %d): %r\n", Dir, Halt, Status));
  }
}

STATIC
VOID
UmsStallEp0 (
  IN UMS_DEVICE                    *Dev,
  IN EFI_USBFN_ENDPOINT_DIRECTION  Dir
  )
{
  BOOLEAN  State;

  State = TRUE;
  Dev->UsbFn->SetEndpointStallState (Dev->UsbFn, 0, Dir, &State);
}

/**
  Status stage of a control request without data stage.
**/
STATIC
VOID
UmsAckEp0 (
  IN UMS_DEVICE  *Dev
  )
{
  UINTN  Size;

  if (Dev->Ep0ZlpForNoData) {
    Size = 0;
    Dev->UsbFn->Transfer (Dev->UsbFn, 0, EfiUsbEndpointDirectionDeviceTx, &Size, Dev->Ep0Buf);
  }
}

STATIC
BOOLEAN
UmsQueueTx (
  IN UMS_DEVICE  *Dev,
  IN UINT8       *Buffer,
  IN UINTN       Length
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  Size   = Length;
  Status = Dev->UsbFn->Transfer (Dev->UsbFn, UMS_BULK_EP, EfiUsbEndpointDirectionDeviceTx, &Size, Buffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Ums: Tx %u bytes: %r\n", (UINT32)Length, Status));
    Dev->Errors++;
    return FALSE;
  }

  Dev->TxPending = TRUE;
  Dev->TxBuffer  = Buffer;
  Dev->TxLength  = Length;
  return TRUE;
}

STATIC
BOOLEAN
UmsQueueRx (
  IN UMS_DEVICE  *Dev,
  IN UINT8       *Buffer,
  IN UINTN       Length
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  Size   = Length;
  Status = Dev->UsbFn->Transfer (Dev->UsbFn, UMS_BULK_EP, EfiUsbEndpointDirectionDeviceRx, &Size, Buffer);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Dev->RxPending = TRUE;
  Dev->RxBuffer  = Buffer;
  Dev->RxLength  = Length;
  return TRUE;
}

VOID
UmsAbortAll (
  IN OUT UMS_DEVICE  *Dev
  )
{
  if (Dev->TxPending) {
    Dev->UsbFn->AbortTransfer (Dev->UsbFn, UMS_BULK_EP, EfiUsbEndpointDirectionDeviceTx);
    Dev->TxAbortsOwed++;
  }

  if (Dev->RxPending) {
    Dev->UsbFn->AbortTransfer (Dev->UsbFn, UMS_BULK_EP, EfiUsbEndpointDirectionDeviceRx);
    Dev->RxAbortsOwed++;
  }

  Dev->TxPending = FALSE;
  Dev->RxPending = FALSE;
  Dev->State     = UmsStateArmCbw;
}

/**
  A bulk transfer could not be queued in the middle of a command: drop the
  command. The host times out and performs reset recovery.
**/
STATIC
VOID
UmsTransportFailure (
  IN UMS_DEVICE  *Dev
  )
{
  DEBUG ((DEBUG_ERROR, "Ums: transport failure in state %d, dropping command\n", Dev->State));
  UmsAbortAll (Dev);
}

/**
  Invalid or not meaningful CBW (BOT 6.6.1): halt both pipes until the host
  performs reset recovery.
**/
STATIC
VOID
UmsEnterWaitReset (
  IN UMS_DEVICE  *Dev
  )
{
  UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceTx, TRUE);
  UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceRx, TRUE);
  Dev->State = UmsStateWaitReset;
}

/**
  Prepare the CSW; it is sent by UmsPump() once bulk IN is not halted.
**/
STATIC
VOID
UmsCsw (
  IN UMS_DEVICE  *Dev,
  IN UINT8       Status,
  IN UINT32      Residue
  )
{
  Dev->CswStatus  = Status;
  Dev->CswResidue = Residue;
  Dev->State      = UmsStateSendCsw;
}

/**
  Fill buffer Index with the next IN chunk.

  @retval TRUE   *Length bytes are ready in Dev->DataBuf[Index].
  @retval FALSE  Nothing more to send (end of stage or read error).
**/
STATIC
BOOLEAN
UmsProduceIn (
  IN  UMS_DEVICE  *Dev,
  IN  UINT8       Index,
  OUT UINT32      *Length
  )
{
  EFI_STATUS  Status;
  UMS_LUN     *Lun;
  UINT32      Bytes;
  UINTN       ReadBytes;
  UINT32      BlockSize;

  if (Dev->DataError || (Dev->Produced >= Dev->StageTotal)) {
    return FALSE;
  }

  Bytes = Dev->StageTotal - Dev->Produced;
  if (Bytes > Dev->DataBufSize) {
    Bytes = (UINT32)Dev->DataBufSize;
  }

  if (Dev->Plan.BlockData) {
    Lun       = &Dev->Luns[Dev->Lun];
    BlockSize = Lun->BlockIo->Media->BlockSize;
    //
    // DataBufSize is a multiple of BlockSize, so rounding up still fits.
    //
    ReadBytes = ((Bytes + BlockSize - 1) / BlockSize) * BlockSize;
    Status    = Lun->BlockIo->ReadBlocks (
                                Lun->BlockIo,
                                Lun->BlockIo->Media->MediaId,
                                Dev->NextLba,
                                ReadBytes,
                                Dev->DataBuf[Index]
                                );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Ums: LUN %u read LBA 0x%lx: %r\n", Dev->Lun, Dev->NextLba, Status));
      Dev->DataError = TRUE;
      UmsSetSense (Lun, UMS_SK_MEDIUM_ERROR, 0x11, 0x00); // UNRECOVERED READ ERROR
      return FALSE;
    }

    Dev->NextLba   += ReadBytes / BlockSize;
    Lun->BytesRead += Bytes;
  } else if (Index != 0) {
    //
    // Small responses are built in DataBuf[0] and always fit one chunk.
    //
    return FALSE;
  }

  Dev->Produced += Bytes;
  *Length        = Bytes;
  return TRUE;
}

/**
  Write a received OUT chunk to the LUN.
**/
STATIC
VOID
UmsConsumeOut (
  IN UMS_DEVICE  *Dev,
  IN UINT8       Index,
  IN UINT32      Length
  )
{
  EFI_STATUS  Status;
  UMS_LUN     *Lun;
  UINT32      BlockSize;
  UINTN       Blocks;

  if (Dev->Discard || Dev->DataError || !Dev->Plan.BlockData) {
    return;
  }

  Lun       = &Dev->Luns[Dev->Lun];
  BlockSize = Lun->BlockIo->Media->BlockSize;
  Blocks    = Length / BlockSize;
  if (Blocks != 0) {
    Status = Lun->BlockIo->WriteBlocks (
                             Lun->BlockIo,
                             Lun->BlockIo->Media->MediaId,
                             Dev->NextLba,
                             Blocks * BlockSize,
                             Dev->DataBuf[Index]
                             );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Ums: LUN %u write LBA 0x%lx: %r\n", Dev->Lun, Dev->NextLba, Status));
      Dev->DataError = TRUE;
      UmsSetSense (Lun, UMS_SK_MEDIUM_ERROR, 0x0C, 0x00); // WRITE ERROR
      return;
    }

    Dev->NextLba      += Blocks;
    Lun->BytesWritten += Blocks * BlockSize;
    Dev->Produced     += (UINT32)(Blocks * BlockSize); // bytes written OK
  }

  if ((Length % BlockSize) != 0) {
    //
    // Only possible when the host ended the data stage early.
    //
    Dev->DataError = TRUE;
    UmsSetSense (Lun, UMS_SK_MEDIUM_ERROR, 0x0C, 0x00);
  }
}

/**
  End of the data stage: residue, pipe halts and CSW (BOT 6.7).
**/
STATIC
VOID
UmsFinishDataStage (
  IN UMS_DEVICE  *Dev
  )
{
  UINT32  Processed;
  UINT8   Status;

  //
  // Halt the pipe if the host still expects data in it (cases 5, 11 and
  // data errors); the host then clears the halt and reads the CSW.
  //
  if (Dev->Transferred < Dev->HostLength) {
    UmsSetHalt (
      Dev,
      (Dev->HostDir == UmsDirIn) ? EfiUsbEndpointDirectionDeviceTx : EfiUsbEndpointDirectionDeviceRx,
      TRUE
      );
  }

  if (Dev->PhaseError) {
    UmsCsw (Dev, UMS_CSW_PHASE_ERROR, Dev->HostLength - Dev->Transferred);
    return;
  }

  Processed = Dev->Transferred;
  if ((Dev->HostDir == UmsDirOut) && Dev->DataError) {
    Processed = Dev->Produced; // bytes actually written
  }

  Status = (Dev->DataError || (Dev->Plan.Status != UMS_SCSI_GOOD)) ? UMS_CSW_FAILED : UMS_CSW_PASSED;
  UmsCsw (Dev, Status, Dev->HostLength - Processed);
}

STATIC
VOID
UmsStartDataIn (
  IN UMS_DEVICE  *Dev
  )
{
  UINT32  Length;

  Dev->State        = UmsStateDataIn;
  Dev->CurBuf       = 0;
  Dev->Prefetched   = FALSE;
  Dev->InFlightDone = 0;

  if (!UmsProduceIn (Dev, 0, &Length)) {
    UmsFinishDataStage (Dev);
    return;
  }

  Dev->InFlight = Length;
  if (!UmsQueueTx (Dev, Dev->DataBuf[0], Length)) {
    UmsTransportFailure (Dev);
    return;
  }

  //
  // Read the next chunk while this one is on the bus.
  //
  Dev->Prefetched = UmsProduceIn (Dev, 1, &Dev->PrefetchLen);
}

STATIC
VOID
UmsDataInDone (
  IN UMS_DEVICE  *Dev,
  IN UINT32      Bytes
  )
{
  Dev->Transferred  += Bytes;
  Dev->InFlightDone += Bytes;
  if (Dev->InFlightDone < Dev->InFlight) {
    //
    // Partial completion: send the rest of the buffer.
    //
    if (!UmsQueueTx (Dev, Dev->DataBuf[Dev->CurBuf] + Dev->InFlightDone, Dev->InFlight - Dev->InFlightDone)) {
      UmsTransportFailure (Dev);
    }

    return;
  }

  if (Dev->Prefetched) {
    Dev->CurBuf      ^= 1;
    Dev->InFlight     = Dev->PrefetchLen;
    Dev->InFlightDone = 0;
    Dev->Prefetched   = FALSE;
    if (!UmsQueueTx (Dev, Dev->DataBuf[Dev->CurBuf], Dev->InFlight)) {
      UmsTransportFailure (Dev);
      return;
    }

    Dev->Prefetched = UmsProduceIn (Dev, Dev->CurBuf ^ 1, &Dev->PrefetchLen);
    return;
  }

  UmsFinishDataStage (Dev);
}

STATIC
BOOLEAN
UmsQueueRxChunk (
  IN UMS_DEVICE  *Dev,
  IN UINT8       Index
  )
{
  UINT32  Length;

  Length = Dev->StageTotal - Dev->Requested;
  if (Length > Dev->DataBufSize) {
    Length = (UINT32)Dev->DataBufSize;
  }

  Dev->CurBuf       = Index;
  Dev->InFlight     = Length;
  Dev->InFlightDone = 0;
  Dev->Requested   += Length;
  if (!UmsQueueRx (Dev, Dev->DataBuf[Index], Length)) {
    Dev->Errors++;
    UmsTransportFailure (Dev);
    return FALSE;
  }

  return TRUE;
}

STATIC
VOID
UmsStartDataOut (
  IN UMS_DEVICE  *Dev
  )
{
  Dev->State = UmsStateDataOut;
  UmsQueueRxChunk (Dev, 0);
}

STATIC
VOID
UmsDataOutDone (
  IN UMS_DEVICE  *Dev,
  IN UINT32      Bytes
  )
{
  BOOLEAN  Short;
  UINT8    Done;
  UINT32   Got;

  Dev->InFlightDone += Bytes;
  if ((Dev->InFlightDone < Dev->InFlight) && (Bytes != 0) && ((Bytes % Dev->MaxPacket) == 0)) {
    //
    // Partial completion without a short packet: more data is coming.
    //
    if (!UmsQueueRx (Dev, Dev->DataBuf[Dev->CurBuf] + Dev->InFlightDone, Dev->InFlight - Dev->InFlightDone)) {
      Dev->Errors++;
      UmsTransportFailure (Dev);
    }

    return;
  }

  Short             = (BOOLEAN)(Dev->InFlightDone < Dev->InFlight);
  Done              = Dev->CurBuf;
  Got               = Dev->InFlightDone;
  Dev->Transferred += Got;

  //
  // Queue the next receive before writing this chunk, so the bus and the
  // storage work in parallel.
  //
  if (!Short && (Dev->Requested < Dev->StageTotal)) {
    if (!UmsQueueRxChunk (Dev, Done ^ 1)) {
      return;
    }
  }

  UmsConsumeOut (Dev, Done, Got);

  if (Short || (Dev->Transferred >= Dev->StageTotal)) {
    UmsFinishDataStage (Dev);
  }
}

/**
  Valid and meaningful CBW received: decide the BOT case and start the
  data stage or go straight to the CSW.
**/
STATIC
VOID
UmsStartCommand (
  IN UMS_DEVICE  *Dev
  )
{
  UMS_DIR  DevDir;
  UINT8    PlanCsw;

  Dev->Commands++;
  Dev->LastOpcode = Dev->Cb[0];

  ZeroMem (&Dev->Plan, sizeof (Dev->Plan));
  UmsScsiDecode (Dev, &Dev->Plan);

  Dev->Transferred = 0;
  Dev->Produced    = 0;
  Dev->Requested   = 0;
  Dev->StageTotal  = 0;
  Dev->PhaseError  = FALSE;
  Dev->Discard     = FALSE;
  Dev->DataError   = FALSE;
  Dev->Prefetched  = FALSE;
  Dev->NextLba     = Dev->Plan.Lba;

  DevDir  = (Dev->Plan.Length == 0) ? UmsDirNone : Dev->Plan.Dir;
  PlanCsw = (Dev->Plan.Status == UMS_SCSI_GOOD) ? UMS_CSW_PASSED : UMS_CSW_FAILED;

  switch (Dev->HostDir) {
    case UmsDirNone:
      if (DevDir == UmsDirNone) {
        UmsCsw (Dev, PlanCsw, 0);                       // case 1
      } else {
        UmsCsw (Dev, UMS_CSW_PHASE_ERROR, 0);           // cases 2, 3
      }

      break;

    case UmsDirIn:
      if (DevDir == UmsDirNone) {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceTx, TRUE);
        UmsCsw (Dev, PlanCsw, Dev->HostLength);         // case 4
      } else if (DevDir == UmsDirIn) {
        //
        // Cases 5 (Hi > Di), 6 (Hi = Di), 7 (Hi < Di: phase error).
        //
        Dev->StageTotal = (UINT32)MIN ((UINT64)Dev->HostLength, Dev->Plan.Length);
        Dev->PhaseError = (BOOLEAN)(Dev->Plan.Length > Dev->HostLength);
        UmsStartDataIn (Dev);
      } else {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceTx, TRUE);
        UmsCsw (Dev, UMS_CSW_PHASE_ERROR, Dev->HostLength); // case 8
      }

      break;

    case UmsDirOut:
      if (DevDir == UmsDirNone) {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceRx, TRUE);
        UmsCsw (Dev, PlanCsw, Dev->HostLength);         // case 9
      } else if (DevDir == UmsDirIn) {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceRx, TRUE);
        UmsCsw (Dev, UMS_CSW_PHASE_ERROR, Dev->HostLength); // case 10
      } else {
        //
        // Cases 11 (Ho > Do), 12 (Ho = Do), 13 (Ho < Do: phase error, the
        // partial data is received and dropped).
        //
        Dev->StageTotal = (UINT32)MIN ((UINT64)Dev->HostLength, Dev->Plan.Length);
        if (Dev->Plan.Length > Dev->HostLength) {
          Dev->PhaseError = TRUE;
          Dev->Discard    = TRUE;
        }

        UmsStartDataOut (Dev);
      }

      break;
  }
}

STATIC
VOID
UmsCbwReceived (
  IN UMS_DEVICE  *Dev,
  IN UINTN       Bytes
  )
{
  CONST UINT8  *Cbw;
  UINT8        Flags;
  UINT8        Lun;
  UINT8        CbLength;

  Cbw = Dev->CmdBuf;

  //
  // Valid CBW (BOT 6.2.1): 31 bytes and the right signature.
  //
  if ((Bytes != UMS_CBW_SIZE) || (UmsGetLe32 (Cbw) != UMS_CBW_SIGNATURE)) {
    DEBUG ((DEBUG_WARN, "Ums: invalid CBW (%u bytes)\n", (UINT32)Bytes));
    UmsEnterWaitReset (Dev);
    return;
  }

  Flags    = Cbw[12];
  Lun      = Cbw[13];
  CbLength = Cbw[14];

  //
  // Meaningful CBW: reserved bits clear, LUN addressable, CB length 1..16.
  //
  if (((Flags & ~UMS_CBW_FLAG_IN) != 0) || ((Lun & 0xF0) != 0) ||
      ((CbLength & 0xE0) != 0) || (CbLength == 0) || (CbLength > 16))
  {
    DEBUG ((DEBUG_WARN, "Ums: CBW not meaningful (flags 0x%x lun 0x%x len %u)\n", Flags, Lun, CbLength));
    UmsEnterWaitReset (Dev);
    return;
  }

  Dev->Tag        = UmsGetLe32 (Cbw + 4);
  Dev->HostLength = UmsGetLe32 (Cbw + 8);
  Dev->Lun        = Lun;
  Dev->CbLength   = CbLength;
  ZeroMem (Dev->Cb, sizeof (Dev->Cb));
  CopyMem (Dev->Cb, Cbw + 15, CbLength);

  if (Dev->HostLength == 0) {
    Dev->HostDir = UmsDirNone;
  } else if ((Flags & UMS_CBW_FLAG_IN) != 0) {
    Dev->HostDir = UmsDirIn;
  } else {
    Dev->HostDir = UmsDirOut;
  }

  UmsStartCommand (Dev);
}

/**
  Actions that do not wait for an event.
**/
STATIC
VOID
UmsPump (
  IN UMS_DEVICE  *Dev
  )
{
  UINT8  *Csw;

  switch (Dev->State) {
    case UmsStateArmCbw:
      if (!Dev->RxPending && !UmsIsHalted (Dev, EfiUsbEndpointDirectionDeviceRx)) {
        if (UmsQueueRx (Dev, Dev->CmdBuf, UMS_CMD_BUFFER_SIZE)) {
          Dev->State = UmsStateWaitCbw;
        }
      }

      break;

    case UmsStateSendCsw:
      if (!Dev->TxPending && !UmsIsHalted (Dev, EfiUsbEndpointDirectionDeviceTx)) {
        Csw = Dev->CmdBuf;
        UmsPutLe32 (Csw, UMS_CSW_SIGNATURE);
        UmsPutLe32 (Csw + 4, Dev->Tag);
        UmsPutLe32 (Csw + 8, Dev->CswResidue);
        Csw[12] = Dev->CswStatus;
        if (UmsQueueTx (Dev, Csw, UMS_CSW_SIZE)) {
          Dev->InFlight     = UMS_CSW_SIZE;
          Dev->InFlightDone = 0;
          Dev->State        = UmsStateWaitCsw;
        } else {
          UmsTransportFailure (Dev);
        }
      }

      break;

    case UmsStateWaitReset:
      //
      // BOT 6.6.1: keep both pipes halted until reset recovery, even if the
      // host clears the halts first.
      //
      if (!UmsIsHalted (Dev, EfiUsbEndpointDirectionDeviceTx)) {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceTx, TRUE);
      }

      if (!UmsIsHalted (Dev, EfiUsbEndpointDirectionDeviceRx)) {
        UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceRx, TRUE);
      }

      break;

    default:
      break;
  }
}

STATIC
VOID
UmsTxDone (
  IN UMS_DEVICE                 *Dev,
  IN EFI_USBFN_TRANSFER_RESULT  *Result
  )
{
  UINT32  Bytes;

  if (Result->TransferStatus != UsbTransferStatusComplete) {
    if (Dev->TxAbortsOwed != 0) {
      Dev->TxAbortsOwed--;
      return;
    }

    //
    // Aborted by the USB function driver: drop the command.
    //
    if (Dev->TxPending) {
      Dev->TxPending = FALSE;
      if ((Dev->State == UmsStateDataIn) || (Dev->State == UmsStateWaitCsw)) {
        UmsTransportFailure (Dev);
      }
    }

    return;
  }

  if (!Dev->TxPending) {
    return;
  }

  Dev->TxPending = FALSE;

  Bytes = (UINT32)MIN (Result->BytesTransferred, Dev->TxLength);
  if ((Bytes == 0) && (Dev->TxLength != 0)) {
    UmsTransportFailure (Dev);
    return;
  }

  switch (Dev->State) {
    case UmsStateDataIn:
      UmsDataInDone (Dev, Bytes);
      break;

    case UmsStateWaitCsw:
      Dev->InFlightDone += Bytes;
      if (Dev->InFlightDone < UMS_CSW_SIZE) {
        if (!UmsQueueTx (Dev, Dev->CmdBuf + Dev->InFlightDone, UMS_CSW_SIZE - Dev->InFlightDone)) {
          UmsTransportFailure (Dev);
        }

        return;
      }

      Dev->State = UmsStateArmCbw;
      break;

    default:
      break;
  }
}

STATIC
VOID
UmsRxDone (
  IN UMS_DEVICE                 *Dev,
  IN EFI_USBFN_TRANSFER_RESULT  *Result
  )
{
  UINT32  Bytes;

  if (Result->TransferStatus != UsbTransferStatusComplete) {
    if (Dev->RxAbortsOwed != 0) {
      Dev->RxAbortsOwed--;
      return;
    }

    //
    // Aborted by the USB function driver: re-arm the CBW receive, or drop
    // the command.
    //
    if (Dev->RxPending) {
      Dev->RxPending = FALSE;
      if (Dev->State == UmsStateWaitCbw) {
        Dev->State = UmsStateArmCbw;
      } else if (Dev->State == UmsStateDataOut) {
        UmsTransportFailure (Dev);
      }
    }

    return;
  }

  if (!Dev->RxPending) {
    return;
  }

  Dev->RxPending = FALSE;

  Bytes = (UINT32)MIN (Result->BytesTransferred, Dev->RxLength);
  switch (Dev->State) {
    case UmsStateWaitCbw:
      UmsCbwReceived (Dev, Bytes);
      break;

    case UmsStateDataOut:
      UmsDataOutDone (Dev, Bytes);
      break;

    default:
      break;
  }
}

/**
  SETUP packets the USB function driver passes up: the two BOT class
  requests, and CLEAR_FEATURE(ENDPOINT_HALT) in case the driver forwards it.
**/
STATIC
VOID
UmsHandleSetup (
  IN UMS_DEVICE              *Dev,
  IN EFI_USB_DEVICE_REQUEST  *Request
  )
{
  EFI_STATUS                    Status;
  UINTN                         Size;
  EFI_USBFN_ENDPOINT_DIRECTION  Dir;
  BOOLEAN                       State;

  Dir = ((Request->RequestType & UMS_REQ_DIR_IN) != 0) ?
        EfiUsbEndpointDirectionDeviceTx : EfiUsbEndpointDirectionDeviceRx;

  if (((Request->RequestType & UMS_REQ_TYPE_MASK) == UMS_REQ_TYPE_CLASS) &&
      ((Request->RequestType & UMS_REQ_RECIPIENT_MASK) == UMS_REQ_RECIPIENT_IFACE) &&
      (Request->Index == 0))
  {
    if ((Request->Request == UMS_REQ_BOT_RESET) && (Request->RequestType == 0x21) &&
        (Request->Value == 0) && (Request->Length == 0))
    {
      //
      // Bulk-Only Mass Storage Reset (BOT 3.1): back to waiting for a CBW.
      // Halts and data toggles are preserved; the host clears the halts.
      //
      DEBUG ((DEBUG_INFO, "Ums: Bulk-Only Mass Storage Reset\n"));
      Dev->BotResets++;
      UmsAbortAll (Dev);
      UmsAckEp0 (Dev);
      return;
    }

    if ((Request->Request == UMS_REQ_GET_MAX_LUN) && (Request->RequestType == 0xA1) &&
        (Request->Value == 0) && (Request->Length >= 1))
    {
      Dev->Ep0Buf[0] = (UINT8)(Dev->LunCount - 1);
      Size           = 1;
      Status         = Dev->UsbFn->Transfer (Dev->UsbFn, 0, EfiUsbEndpointDirectionDeviceTx, &Size, Dev->Ep0Buf);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Ums: Get Max LUN reply: %r\n", Status));
      }

      return;
    }
  }

  if (((Request->RequestType & UMS_REQ_TYPE_MASK) == UMS_REQ_TYPE_STANDARD) &&
      ((Request->RequestType & UMS_REQ_RECIPIENT_MASK) == UMS_REQ_RECIPIENT_EP) &&
      (Request->Request == UMS_REQ_CLEAR_FEATURE) &&
      (Request->Value == UMS_FEATURE_EP_HALT) && (Request->Length == 0))
  {
    if (((Request->Index & 0x0F) == UMS_BULK_EP) && (Dev->State != UmsStateWaitReset)) {
      State = FALSE;
      Dev->UsbFn->SetEndpointStallState (
                    Dev->UsbFn,
                    UMS_BULK_EP,
                    ((Request->Index & 0x80) != 0) ? EfiUsbEndpointDirectionDeviceTx : EfiUsbEndpointDirectionDeviceRx,
                    &State
                    );
    }

    UmsAckEp0 (Dev);
    return;
  }

  DEBUG ((
    DEBUG_INFO,
    "Ums: unsupported request %02x/%02x, stalling EP0\n",
    Request->RequestType,
    Request->Request
    ));
  UmsStallEp0 (Dev, Dir);
}

EFI_STATUS
UmsConfigure (
  IN OUT UMS_DEVICE  *Dev,
  IN     UINT16      Vid,
  IN     UINT16      Pid
  )
{
  if ((Dev->UsbFn == NULL) || (Dev->LunCount == 0) || (Dev->LunCount > UMS_MAX_LUNS) ||
      (Dev->DataBuf[0] == NULL) || (Dev->DataBuf[1] == NULL) || (Dev->CmdBuf == NULL) ||
      (Dev->Ep0Buf == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  mDeviceDescriptor.IdVendor  = Vid;
  mDeviceDescriptor.IdProduct = Pid;

  Dev->State     = UmsStateArmCbw;
  Dev->MaxPacket = 512;
  Dev->Speed     = UsbBusSpeedUnknown;
  Dev->TxPending    = FALSE;
  Dev->RxPending    = FALSE;
  Dev->TxAbortsOwed = 0;
  Dev->RxAbortsOwed = 0;

  return Dev->UsbFn->ConfigureEnableEndpoints (Dev->UsbFn, &mDeviceInfo);
}

BOOLEAN
UmsIsIdle (
  IN UMS_DEVICE  *Dev
  )
{
  return (BOOLEAN)((Dev->State == UmsStateArmCbw) || (Dev->State == UmsStateWaitCbw) ||
                   (Dev->State == UmsStateWaitReset));
}

VOID
UmsPoll (
  IN OUT UMS_DEVICE  *Dev
  )
{
  EFI_STATUS                 Status;
  EFI_USBFN_MESSAGE          Message;
  EFI_USBFN_MESSAGE_PAYLOAD  Payload;
  UINTN                      PayloadSize;

  UmsPump (Dev);

  Message     = EfiUsbMsgNone;
  PayloadSize = sizeof (Payload);
  ZeroMem (&Payload, sizeof (Payload));
  Status = Dev->UsbFn->EventHandler (Dev->UsbFn, &Message, &PayloadSize, &Payload);
  if (EFI_ERROR (Status)) {
    return;
  }

  switch (Message) {
    case EfiUsbMsgSetupPacket:
      UmsHandleSetup (Dev, &Payload.udr);
      break;

    case EfiUsbMsgEndpointStatusChangedRx:
      if (Payload.utr.EndpointIndex == UMS_BULK_EP) {
        UmsRxDone (Dev, &Payload.utr);
      }

      break;

    case EfiUsbMsgEndpointStatusChangedTx:
      if (Payload.utr.EndpointIndex == UMS_BULK_EP) {
        UmsTxDone (Dev, &Payload.utr);
      }

      break;

    case EfiUsbMsgBusEventReset:
      //
      // A bus reset clears the halts and ends any transfer.
      //
      Dev->BusResets++;
      Dev->Attached  = TRUE;
      Dev->Suspended = FALSE;
      UmsAbortAll (Dev);
      UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceTx, FALSE);
      UmsSetHalt (Dev, EfiUsbEndpointDirectionDeviceRx, FALSE);
      break;

    case EfiUsbMsgBusEventDetach:
      Dev->Attached = FALSE;
      UmsAbortAll (Dev);
      break;

    case EfiUsbMsgBusEventAttach:
      Dev->Attached = TRUE;
      break;

    case EfiUsbMsgBusEventSuspend:
      Dev->Suspended = TRUE;
      break;

    case EfiUsbMsgBusEventResume:
      Dev->Suspended = FALSE;
      break;

    case EfiUsbMsgBusEventSpeed:
      Dev->Speed     = Payload.ubs;
      Dev->MaxPacket = (Payload.ubs >= UsbBusSpeedHigh) ? 512 : 64;
      Dev->Attached  = TRUE;
      break;

    default:
      break;
  }

  UmsPump (Dev);
}
