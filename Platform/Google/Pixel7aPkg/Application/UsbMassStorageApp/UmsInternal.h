/** @file
  USB Mass Storage (Bulk-Only Transport, SCSI transparent command set)
  device on top of EFI_USBFN_IO_PROTOCOL: definitions shared between the
  application, the BOT state machine, the SCSI command set and the LUN
  policy.

  UmsBot.c, UmsScsi.c and UmsLunPolicy.c only use MdePkg headers,
  BaseMemoryLib and DebugLib, so they also build on the development host
  for unit testing (see README.md).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef UMS_INTERNAL_H_
#define UMS_INTERNAL_H_

#include <Uefi.h>

#include <Protocol/BlockIo.h>
#include <Protocol/UsbFunctionIo.h>

//
// Limits and endpoints.
//
#define UMS_MAX_LUNS         16           ///< bCBWLUN is 4 bits
#define UMS_BULK_EP          1            ///< Bulk IN 0x81 and bulk OUT 0x01
#define UMS_CMD_BUFFER_SIZE  512          ///< CBW receive / CSW send buffer
#define UMS_EP0_BUFFER_SIZE  64
#define UMS_MAX_DATA_BUFFER  SIZE_1MB     ///< Per USB transfer, double-buffered
#define UMS_BUFFER_ALIGN     SIZE_4KB     ///< >= any BlockIo IoAlign we accept
#define UMS_MAX_PROTECTED_RANGES  16      ///< Write-protected LBA ranges per LUN

//
// Bulk-Only Transport, USB Mass Storage Class BOT 1.0.
//
#define UMS_CBW_SIGNATURE        0x43425355U  ///< "USBC"
#define UMS_CSW_SIGNATURE        0x53425355U  ///< "USBS"
#define UMS_CBW_SIZE             31
#define UMS_CSW_SIZE             13
#define UMS_CBW_FLAG_IN          0x80
#define UMS_CSW_PASSED           0
#define UMS_CSW_FAILED           1
#define UMS_CSW_PHASE_ERROR      2

#define UMS_REQ_BOT_RESET        0xFF    ///< Bulk-Only Mass Storage Reset
#define UMS_REQ_GET_MAX_LUN      0xFE

//
// SCSI status and sense keys.
//
#define UMS_SCSI_GOOD             0x00
#define UMS_SCSI_CHECK_CONDITION  0x02

#define UMS_SK_NO_SENSE           0x00
#define UMS_SK_NOT_READY          0x02
#define UMS_SK_MEDIUM_ERROR       0x03
#define UMS_SK_ILLEGAL_REQUEST    0x05
#define UMS_SK_DATA_PROTECT       0x07

typedef enum {
  UmsDirNone = 0,
  UmsDirIn,      ///< Device to host
  UmsDirOut      ///< Host to device
} UMS_DIR;

typedef enum {
  UmsLunClassUnknown = 0, ///< No valid GPT or nothing recognised: protected
  UmsLunClassData,        ///< Holds userdata/super and no firmware: writable
  UmsLunClassBoot,        ///< Holds boot-chain firmware (bl1, abl, ...): protected
  UmsLunClassDeviceData   ///< Holds device-unique data (devinfo, ...): protected
} UMS_LUN_CLASS;

///
/// Inclusive range of blocks that a read-write LUN refuses to write.
///
typedef struct {
  EFI_LBA    Start;
  EFI_LBA    End;
} UMS_LBA_RANGE;

typedef struct {
  //
  // Set up by the application.
  //
  EFI_HANDLE               Handle;
  EFI_BLOCK_IO_PROTOCOL    *BlockIo;
  UINT8                    UfsLun;         ///< LUN number on the UFS device
  BOOLEAN                  ReadOnly;       ///< Exposed write-protected
  UMS_LUN_CLASS            Class;
  BOOLEAN                  Exclusive;      ///< UEFI drivers detached
  CHAR8                    Summary[48];    ///< Partition names, for display
  UINTN                    PartitionCount;
  ///
  /// Write-protected ranges of an otherwise writable LUN: both GPT areas
  /// and the device-unique partitions. Cleared by the application for
  /// -rw-all. Checked by every WRITE command.
  ///
  UMS_LBA_RANGE            Protected[UMS_MAX_PROTECTED_RANGES];
  UINTN                    ProtectedCount;
  CHAR8                    ProtectedNames[64]; ///< For display
  //
  // Runtime state.
  //
  BOOLEAN                  Ejected;        ///< START STOP UNIT LoEj by the host
  BOOLEAN                  PreventRemoval;
  UINT8                    SenseKey;
  UINT8                    Asc;
  UINT8                    Ascq;
  UINT64                   BytesRead;
  UINT64                   BytesWritten;
} UMS_LUN;

///
/// What the SCSI layer decided for one command (BOT "device intent").
///
typedef struct {
  UMS_DIR    Dir;          ///< Direction of the data the device intends
  UINT64     Length;       ///< Bytes the device intends to transfer (Di/Do)
  UINT8      Status;       ///< UMS_SCSI_GOOD or UMS_SCSI_CHECK_CONDITION
  BOOLEAN    BlockData;    ///< Data streams from/to the LUN's BlockIo
  UINT64     Lba;          ///< First block for BlockData
} UMS_SCSI_PLAN;

typedef enum {
  UmsStateArmCbw = 0,    ///< Queue a CBW receive once bulk OUT is not halted
  UmsStateWaitCbw,       ///< CBW receive queued
  UmsStateDataIn,        ///< Data stage, device to host
  UmsStateDataOut,       ///< Data stage, host to device
  UmsStateSendCsw,       ///< Queue the CSW once bulk IN is not halted
  UmsStateWaitCsw,       ///< CSW queued
  UmsStateWaitReset      ///< Invalid CBW: both pipes halted until reset recovery
} UMS_STATE;

typedef struct {
  //
  // Set up by UmsInit().
  //
  EFI_USBFN_IO_PROTOCOL    *UsbFn;
  UMS_LUN                  *Luns;
  UINTN                    LunCount;
  UINT8                    *DataBuf[2];    ///< UMS_BUFFER_ALIGN aligned
  UINTN                    DataBufSize;    ///< Multiple of every LUN block size
  UINT8                    *CmdBuf;        ///< UMS_CMD_BUFFER_SIZE
  UINT8                    *Ep0Buf;        ///< UMS_EP0_BUFFER_SIZE
  UINT16                   MaxPacket;      ///< Bulk max packet size
  ///
  /// TRUE: complete the status stage of a no-data class request (BOT reset)
  /// with a zero-length transfer on EP0 IN. See README.md.
  ///
  BOOLEAN                  Ep0ZlpForNoData;
  //
  // USB state.
  //
  BOOLEAN                  Attached;
  BOOLEAN                  Suspended;
  EFI_USB_BUS_SPEED        Speed;
  UINT32                   BusResets;
  UINT32                   BotResets;
  //
  // BOT state.
  //
  UMS_STATE                State;
  BOOLEAN                  TxPending;
  BOOLEAN                  RxPending;
  UINT8                    *TxBuffer;
  UINTN                    TxLength;
  UINT8                    *RxBuffer;
  UINTN                    RxLength;
  ///
  /// Transfers we aborted ourselves. If the USB function driver reports
  /// them with an "aborted" completion, that completion is swallowed so it
  /// is not mistaken for the transfer queued after it.
  ///
  UINT8                    TxAbortsOwed;
  UINT8                    RxAbortsOwed;
  //
  // Current command.
  //
  UINT32                   Tag;
  UINT32                   HostLength;     ///< dCBWDataTransferLength
  UMS_DIR                  HostDir;
  UINT8                    Lun;
  UINT8                    CbLength;
  UINT8                    Cb[16];
  UMS_SCSI_PLAN            Plan;
  UINT8                    CswStatus;
  UINT32                   CswResidue;
  //
  // Data stage.
  //
  UINT32                   StageTotal;     ///< Bytes to move this data stage
  UINT32                   Transferred;    ///< Bytes moved so far
  UINT32                   Produced;       ///< IN: bytes read into buffers
  UINT32                   Requested;      ///< OUT: bytes asked of the host
  UINT8                    CurBuf;         ///< Buffer of the transfer in flight
  UINT32                   InFlight;       ///< Bytes of the transfer in flight
  UINT32                   InFlightDone;   ///< ... of which completed (partial)
  BOOLEAN                  Prefetched;     ///< IN: other buffer is ready
  UINT32                   PrefetchLen;
  BOOLEAN                  PhaseError;     ///< Cases 7 and 13
  BOOLEAN                  Discard;        ///< OUT data dropped (case 13)
  BOOLEAN                  DataError;      ///< BlockIo error in data stage
  UINT64                   NextLba;
  //
  // Statistics.
  //
  UINT64                   Commands;
  UINT32                   Errors;         ///< USB transfer errors
  UINT8                    LastOpcode;
} UMS_DEVICE;

//
// UmsBot.c
//

/**
  Initialise Dev (whose UsbFn, Luns, LunCount, DataBuf, DataBufSize, CmdBuf
  and Ep0Buf the caller has set) and configure the USB function with the
  mass storage descriptors. The caller has already called StartController.

  @param[in,out] Dev  Device.
  @param[in]     Vid  idVendor for the device descriptor.
  @param[in]     Pid  idProduct for the device descriptor.
**/
EFI_STATUS
UmsConfigure (
  IN OUT UMS_DEVICE  *Dev,
  IN     UINT16      Vid,
  IN     UINT16      Pid
  );

/**
  Run the state machine once: perform pending actions, then fetch and
  handle at most one EFI_USBFN_IO_PROTOCOL event. Call it in a loop.
**/
VOID
UmsPoll (
  IN OUT UMS_DEVICE  *Dev
  );

/**
  TRUE when no command is being processed (safe point to exit).
**/
BOOLEAN
UmsIsIdle (
  IN UMS_DEVICE  *Dev
  );

/**
  Abort the bulk transfers and reset the BOT state machine.
**/
VOID
UmsAbortAll (
  IN OUT UMS_DEVICE  *Dev
  );

//
// UmsScsi.c
//

/**
  Decode and, for commands without a data stage, execute the SCSI command
  in Dev->Cb for Dev->Lun. Small responses are placed in Dev->DataBuf[0].
**/
VOID
UmsScsiDecode (
  IN OUT UMS_DEVICE     *Dev,
  OUT    UMS_SCSI_PLAN  *Plan
  );

/**
  Record sense data for a LUN.
**/
VOID
UmsSetSense (
  IN OUT UMS_LUN  *Lun,
  IN     UINT8    Key,
  IN     UINT8    Asc,
  IN     UINT8    Ascq
  );

/**
  Short name of a SCSI operation code, for the status screen.
**/
CONST CHAR8 *
UmsScsiOpName (
  IN UINT8  Opcode
  );

//
// UmsLunPolicy.c
//

/**
  Classify a UFS LUN from the partition names in its GPT.

  @param[in]  BlockIo      LUN.
  @param[in]  Scratch      Buffer of at least ScratchSize bytes, aligned for
                           BlockIo.
  @param[in]  ScratchSize  >= 2 blocks.
  @param[out] Lun          Class, Summary and PartitionCount are set.
**/
VOID
UmsClassifyLun (
  IN     EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN     VOID                   *Scratch,
  IN     UINTN                  ScratchSize,
  IN OUT UMS_LUN                *Lun
  );

/**
  TRUE if the class is protected (exposed read-only by default).
**/
BOOLEAN
UmsLunClassIsProtected (
  IN UMS_LUN_CLASS  Class
  );

#endif // UMS_INTERNAL_H_
