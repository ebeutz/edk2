/** @file
  SCSI command set (SPC-4 / SBC-3 subset) for the USB mass storage device.

  Commands without a data stage are executed here; READ and WRITE only
  return a plan (LBA, length, direction) that UmsBot.c streams through the
  LUN's BlockIo. Small responses are built in Dev->DataBuf[0].

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>

#include "UmsInternal.h"

//
// Operation codes.
//
#define SCSI_TEST_UNIT_READY        0x00
#define SCSI_REQUEST_SENSE          0x03
#define SCSI_READ6                  0x08
#define SCSI_WRITE6                 0x0A
#define SCSI_INQUIRY                0x12
#define SCSI_MODE_SENSE6            0x1A
#define SCSI_START_STOP_UNIT        0x1B
#define SCSI_PREVENT_ALLOW          0x1E
#define SCSI_READ_FORMAT_CAPACITIES 0x23
#define SCSI_READ_CAPACITY10        0x25
#define SCSI_READ10                 0x28
#define SCSI_WRITE10                0x2A
#define SCSI_VERIFY10               0x2F
#define SCSI_SYNCHRONIZE_CACHE10    0x35
#define SCSI_MODE_SENSE10           0x5A
#define SCSI_READ16                 0x88
#define SCSI_WRITE16                0x8A
#define SCSI_VERIFY16               0x8F
#define SCSI_SYNCHRONIZE_CACHE16    0x91
#define SCSI_SERVICE_ACTION_IN16    0x9E
#define SCSI_READ12                 0xA8
#define SCSI_WRITE12                0xAA

#define SCSI_SAI_READ_CAPACITY16    0x10

//
// Additional sense codes (ASC, ASCQ).
//
#define ASC_INVALID_OPCODE          0x20, 0x00
#define ASC_LBA_OUT_OF_RANGE        0x21, 0x00
#define ASC_INVALID_FIELD_IN_CDB    0x24, 0x00
#define ASC_LUN_NOT_SUPPORTED       0x25, 0x00
#define ASC_WRITE_PROTECTED         0x27, 0x00
#define ASC_SAVING_NOT_SUPPORTED    0x39, 0x00
#define ASC_MEDIUM_NOT_PRESENT      0x3A, 0x00
#define ASC_REMOVAL_PREVENTED       0x53, 0x02
#define ASC_WRITE_ERROR             0x0C, 0x00

#define MODE_PAGE_CACHING           0x08
#define MODE_PAGE_ALL               0x3F
#define MODE_CACHING_PAGE_LENGTH    20

//
// INQUIRY strings, space padded to their field sizes.
//
#define UMS_T10_VENDOR   "EDK II  "            // 8
#define UMS_PRODUCT      "Pixel 7a UFS LUN"    // 16
#define UMS_REVISION     "0001"                // 4

STATIC
VOID
PutBe16 (
  OUT UINT8   *Buffer,
  IN  UINT16  Value
  )
{
  Buffer[0] = (UINT8)(Value >> 8);
  Buffer[1] = (UINT8)Value;
}

STATIC
VOID
PutBe32 (
  OUT UINT8   *Buffer,
  IN  UINT32  Value
  )
{
  Buffer[0] = (UINT8)(Value >> 24);
  Buffer[1] = (UINT8)(Value >> 16);
  Buffer[2] = (UINT8)(Value >> 8);
  Buffer[3] = (UINT8)Value;
}

STATIC
VOID
PutBe64 (
  OUT UINT8   *Buffer,
  IN  UINT64  Value
  )
{
  PutBe32 (Buffer, (UINT32)(Value >> 32));
  PutBe32 (Buffer + 4, (UINT32)Value);
}

STATIC
UINT16
GetBe16 (
  IN CONST UINT8  *Buffer
  )
{
  return (UINT16)(((UINT16)Buffer[0] << 8) | Buffer[1]);
}

STATIC
UINT32
GetBe32 (
  IN CONST UINT8  *Buffer
  )
{
  return ((UINT32)Buffer[0] << 24) | ((UINT32)Buffer[1] << 16) |
         ((UINT32)Buffer[2] << 8) | Buffer[3];
}

STATIC
UINT64
GetBe64 (
  IN CONST UINT8  *Buffer
  )
{
  return LShiftU64 (GetBe32 (Buffer), 32) | GetBe32 (Buffer + 4);
}

VOID
UmsSetSense (
  IN OUT UMS_LUN  *Lun,
  IN     UINT8    Key,
  IN     UINT8    Asc,
  IN     UINT8    Ascq
  )
{
  Lun->SenseKey = Key;
  Lun->Asc      = Asc;
  Lun->Ascq     = Ascq;
}

CONST CHAR8 *
UmsScsiOpName (
  IN UINT8  Opcode
  )
{
  switch (Opcode) {
    case SCSI_TEST_UNIT_READY:        return "TEST UNIT READY";
    case SCSI_REQUEST_SENSE:          return "REQUEST SENSE";
    case SCSI_READ6:                  return "READ(6)";
    case SCSI_WRITE6:                 return "WRITE(6)";
    case SCSI_INQUIRY:                return "INQUIRY";
    case SCSI_MODE_SENSE6:            return "MODE SENSE(6)";
    case SCSI_START_STOP_UNIT:        return "START STOP UNIT";
    case SCSI_PREVENT_ALLOW:          return "PREVENT ALLOW";
    case SCSI_READ_FORMAT_CAPACITIES: return "READ FORMAT CAP";
    case SCSI_READ_CAPACITY10:        return "READ CAPACITY(10)";
    case SCSI_READ10:                 return "READ(10)";
    case SCSI_WRITE10:                return "WRITE(10)";
    case SCSI_VERIFY10:               return "VERIFY(10)";
    case SCSI_SYNCHRONIZE_CACHE10:    return "SYNC CACHE(10)";
    case SCSI_MODE_SENSE10:           return "MODE SENSE(10)";
    case SCSI_READ16:                 return "READ(16)";
    case SCSI_WRITE16:                return "WRITE(16)";
    case SCSI_VERIFY16:               return "VERIFY(16)";
    case SCSI_SYNCHRONIZE_CACHE16:    return "SYNC CACHE(16)";
    case SCSI_SERVICE_ACTION_IN16:    return "READ CAPACITY(16)";
    case SCSI_READ12:                 return "READ(12)";
    case SCSI_WRITE12:                return "WRITE(12)";
    default:                          return "other";
  }
}

/**
  Fail the command with CHECK CONDITION and the given sense.
**/
STATIC
VOID
UmsFail (
  IN OUT UMS_LUN        *Lun OPTIONAL,
  OUT    UMS_SCSI_PLAN  *Plan,
  IN     UINT8          Key,
  IN     UINT8          Asc,
  IN     UINT8          Ascq
  )
{
  if (Lun != NULL) {
    UmsSetSense (Lun, Key, Asc, Ascq);
  }

  Plan->Status = UMS_SCSI_CHECK_CONDITION;
  Plan->Dir    = UmsDirNone;
  Plan->Length = 0;
}

/**
  Data-in response of Available bytes already in DataBuf[0], truncated to
  the CDB allocation length.
**/
STATIC
VOID
UmsReply (
  OUT UMS_SCSI_PLAN  *Plan,
  IN  UINT32         Available,
  IN  UINT32         AllocationLength
  )
{
  Plan->Status = UMS_SCSI_GOOD;
  Plan->Dir    = UmsDirIn;
  Plan->Length = MIN (Available, AllocationLength);
}

STATIC
BOOLEAN
UmsMediumReady (
  IN UMS_LUN  *Lun
  )
{
  return (BOOLEAN)(!Lun->Ejected && Lun->BlockIo->Media->MediaPresent);
}

STATIC
UINT64
UmsBlockCount (
  IN UMS_LUN  *Lun
  )
{
  return Lun->BlockIo->Media->LastBlock + 1;
}

STATIC
VOID
UmsInquiry (
  IN     UMS_DEVICE     *Dev,
  IN     UMS_LUN        *Lun OPTIONAL,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINT8   *Buf;
  UINT32  Alloc;
  UINT8   Page;
  UINTN   Len;
  CHAR8   Serial[20];
  UINTN   SerialLen;
  UINT8   UfsLun;

  Buf   = Dev->DataBuf[0];
  Alloc = GetBe16 (&Dev->Cb[3]);
  Page  = Dev->Cb[2];
  ZeroMem (Buf, 256);

  UfsLun = (Lun != NULL) ? Lun->UfsLun : 0;

  //
  // "PIXEL7A-UFS-LUNnn"
  //
  CopyMem (Serial, "PIXEL7A-UFS-LUN", 15);
  Serial[15] = (CHAR8)('0' + (UfsLun / 10) % 10);
  Serial[16] = (CHAR8)('0' + UfsLun % 10);
  SerialLen  = 17;

  if ((Dev->Cb[1] & 0x01) == 0) {
    //
    // Standard INQUIRY data.
    //
    if (Page != 0) {
      UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
      return;
    }

    Buf[0] = (Lun != NULL) ? 0x00 : 0x7F; // direct access / LUN not present
    Buf[1] = 0x80;                        // RMB: the host may "eject" it
    Buf[2] = 0x06;                        // SPC-4
    Buf[3] = 0x02;                        // response data format
    Buf[4] = 36 - 5;                      // additional length
    CopyMem (&Buf[8], UMS_T10_VENDOR, 8);
    CopyMem (&Buf[16], UMS_PRODUCT, 16);
    CopyMem (&Buf[32], UMS_REVISION, 4);
    UmsReply (Plan, 36, Alloc);
    return;
  }

  if (Lun == NULL) {
    UmsFail (NULL, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_LUN_NOT_SUPPORTED);
    return;
  }

  Buf[1] = Page;
  switch (Page) {
    case 0x00:                            // supported VPD pages
      Buf[3] = 3;
      Buf[4] = 0x00;
      Buf[5] = 0x80;
      Buf[6] = 0x83;
      Len    = 4 + 3;
      break;

    case 0x80:                            // unit serial number
      Buf[3] = (UINT8)SerialLen;
      CopyMem (&Buf[4], Serial, SerialLen);
      Len = 4 + SerialLen;
      break;

    case 0x83:                            // device identification
      //
      // One T10 vendor ID based designator: vendor + serial.
      //
      Buf[4] = 0x02;                      // code set: ASCII
      Buf[5] = 0x01;                      // association LU, type T10 vendor ID
      Buf[7] = (UINT8)(8 + SerialLen);
      CopyMem (&Buf[8], UMS_T10_VENDOR, 8);
      CopyMem (&Buf[16], Serial, SerialLen);
      Len = 8 + 8 + SerialLen;
      PutBe16 (&Buf[2], (UINT16)(Len - 4));
      break;

    default:
      UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
      return;
  }

  UmsReply (Plan, (UINT32)Len, Alloc);
}

STATIC
VOID
UmsRequestSense (
  IN     UMS_DEVICE     *Dev,
  IN OUT UMS_LUN        *Lun OPTIONAL,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINT8  *Buf;

  Buf = Dev->DataBuf[0];
  ZeroMem (Buf, 18);
  Buf[0] = 0x70;                          // current error, fixed format
  Buf[7] = 18 - 8;                        // additional sense length
  if (Lun == NULL) {
    Buf[2]  = UMS_SK_ILLEGAL_REQUEST;
    Buf[12] = 0x25;                       // LOGICAL UNIT NOT SUPPORTED
  } else {
    Buf[2]  = Lun->SenseKey;
    Buf[12] = Lun->Asc;
    Buf[13] = Lun->Ascq;
    UmsSetSense (Lun, UMS_SK_NO_SENSE, 0, 0);
  }

  UmsReply (Plan, 18, Dev->Cb[4]);
}

STATIC
VOID
UmsModeSense (
  IN     UMS_DEVICE     *Dev,
  IN     UMS_LUN        *Lun,
  IN     BOOLEAN        Ten,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINT8   *Buf;
  UINT8   Pc;
  UINT8   PageCode;
  UINT8   SubPage;
  UINT32  Alloc;
  UINT32  Header;
  UINT32  Len;
  UINT8   *Page;

  Buf      = Dev->DataBuf[0];
  Pc       = Dev->Cb[2] >> 6;
  PageCode = Dev->Cb[2] & 0x3F;
  SubPage  = Dev->Cb[3];
  Alloc    = Ten ? GetBe16 (&Dev->Cb[7]) : Dev->Cb[4];
  Header   = Ten ? 8 : 4;

  if (Pc == 3) {
    UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_SAVING_NOT_SUPPORTED);
    return;
  }

  if (!(((PageCode == MODE_PAGE_CACHING) && (SubPage == 0)) ||
        ((PageCode == MODE_PAGE_ALL) && ((SubPage == 0) || (SubPage == 0xFF)))))
  {
    UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
    return;
  }

  ZeroMem (Buf, 64);

  //
  // Caching mode page: write cache enabled (so hosts send SYNCHRONIZE
  // CACHE, which flushes the LUN). Nothing is changeable (PC = 1).
  //
  Page    = Buf + Header;
  Page[0] = MODE_PAGE_CACHING;
  Page[1] = MODE_CACHING_PAGE_LENGTH - 2;
  if (Pc != 1) {
    Page[2] = 0x04;                       // WCE
  }

  Len = Header + MODE_CACHING_PAGE_LENGTH;

  //
  // Header, no block descriptors.
  //
  if (Ten) {
    PutBe16 (&Buf[0], (UINT16)(Len - 2));
    Buf[3] = Lun->ReadOnly ? 0x80 : 0x00; // WP
  } else {
    Buf[0] = (UINT8)(Len - 1);
    Buf[2] = Lun->ReadOnly ? 0x80 : 0x00; // WP
  }

  UmsReply (Plan, Len, Alloc);
}

/**
  Common checks and plan for READ/WRITE(6/10/12/16).
**/
STATIC
VOID
UmsReadWrite (
  IN     UMS_DEVICE     *Dev,
  IN OUT UMS_LUN        *Lun,
  IN     BOOLEAN        Write,
  IN     UINT64         Lba,
  IN     UINT32         Blocks,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINTN  Index;

  if (!UmsMediumReady (Lun)) {
    UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
    return;
  }

  if ((Lba > UmsBlockCount (Lun)) || (Blocks > UmsBlockCount (Lun) - Lba)) {
    UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE);
    return;
  }

  if (Write && Lun->ReadOnly) {
    UmsFail (Lun, Plan, UMS_SK_DATA_PROTECT, ASC_WRITE_PROTECTED);
    return;
  }

  //
  // Partially read-only LUN: refuse any write touching a protected range
  // (GPT areas, device-unique partitions). The data stage is then refused
  // by the BOT layer (bulk OUT halted, residue = host length).
  //
  if (Write && (Blocks != 0)) {
    for (Index = 0; Index < Lun->ProtectedCount; Index++) {
      if ((Lba <= Lun->Protected[Index].End) && (Lba + Blocks - 1 >= Lun->Protected[Index].Start)) {
        UmsFail (Lun, Plan, UMS_SK_DATA_PROTECT, ASC_WRITE_PROTECTED);
        return;
      }
    }
  }

  Plan->Status    = UMS_SCSI_GOOD;
  Plan->Dir       = Write ? UmsDirOut : UmsDirIn;
  Plan->Length    = MultU64x32 (Blocks, Lun->BlockIo->Media->BlockSize);
  Plan->BlockData = TRUE;
  Plan->Lba       = Lba;
}

STATIC
VOID
UmsSynchronizeCache (
  IN OUT UMS_LUN        *Lun,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  EFI_STATUS  Status;

  if (!UmsMediumReady (Lun)) {
    UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
    return;
  }

  Status = Lun->BlockIo->FlushBlocks (Lun->BlockIo);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Ums: LUN %u flush: %r\n", Lun->UfsLun, Status));
    UmsFail (Lun, Plan, UMS_SK_MEDIUM_ERROR, ASC_WRITE_ERROR);
    return;
  }

  Plan->Status = UMS_SCSI_GOOD;
}

STATIC
VOID
UmsStartStopUnit (
  IN     UMS_DEVICE     *Dev,
  IN OUT UMS_LUN        *Lun,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINT8  Flags;

  Flags        = Dev->Cb[4];
  Plan->Status = UMS_SCSI_GOOD;

  if (((Flags & 0xF0) != 0) || ((Flags & 0x02) == 0)) {
    //
    // Power condition change or no LoEj: nothing to do.
    //
    return;
  }

  if ((Flags & 0x01) != 0) {
    Lun->Ejected = FALSE;                 // load
    return;
  }

  if (Lun->PreventRemoval) {
    UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_REMOVAL_PREVENTED);
    return;
  }

  Lun->BlockIo->FlushBlocks (Lun->BlockIo);
  Lun->Ejected = TRUE;                    // eject
}

STATIC
VOID
UmsReadFormatCapacities (
  IN     UMS_DEVICE     *Dev,
  IN     UMS_LUN        *Lun,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UINT8   *Buf;
  UINT64  Blocks;

  Buf    = Dev->DataBuf[0];
  Blocks = UmsBlockCount (Lun);
  ZeroMem (Buf, 12);
  Buf[3] = 8;                             // capacity list length
  PutBe32 (&Buf[4], (Blocks > MAX_UINT32) ? MAX_UINT32 : (UINT32)Blocks);
  Buf[8] = UmsMediumReady (Lun) ? 0x02 : 0x03; // formatted / no media
  Buf[9] = (UINT8)(Lun->BlockIo->Media->BlockSize >> 16);
  Buf[10] = (UINT8)(Lun->BlockIo->Media->BlockSize >> 8);
  Buf[11] = (UINT8)Lun->BlockIo->Media->BlockSize;
  UmsReply (Plan, 12, GetBe16 (&Dev->Cb[7]));
}

VOID
UmsScsiDecode (
  IN OUT UMS_DEVICE     *Dev,
  OUT    UMS_SCSI_PLAN  *Plan
  )
{
  UMS_LUN  *Lun;
  UINT8    *Cb;
  UINT8    *Buf;
  UINT64   Last;
  UINT32   Blocks;
  UINT64   Lba;

  Cb  = Dev->Cb;
  Buf = Dev->DataBuf[0];
  Lun = (Dev->Lun < Dev->LunCount) ? &Dev->Luns[Dev->Lun] : NULL;

  Plan->Status    = UMS_SCSI_GOOD;
  Plan->Dir       = UmsDirNone;
  Plan->Length    = 0;
  Plan->BlockData = FALSE;
  Plan->Lba       = 0;

  //
  // Sense data describes the last command only (except for REQUEST SENSE).
  //
  if ((Lun != NULL) && (Cb[0] != SCSI_REQUEST_SENSE)) {
    UmsSetSense (Lun, UMS_SK_NO_SENSE, 0, 0);
  }

  //
  // LUNs above Get Max LUN: only INQUIRY and REQUEST SENSE answer.
  //
  if (Lun == NULL) {
    if (Cb[0] == SCSI_INQUIRY) {
      UmsInquiry (Dev, NULL, Plan);
    } else if (Cb[0] == SCSI_REQUEST_SENSE) {
      UmsRequestSense (Dev, NULL, Plan);
    } else {
      UmsFail (NULL, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_LUN_NOT_SUPPORTED);
    }

    return;
  }

  switch (Cb[0]) {
    case SCSI_TEST_UNIT_READY:
      if (!UmsMediumReady (Lun)) {
        UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
      }

      break;

    case SCSI_REQUEST_SENSE:
      UmsRequestSense (Dev, Lun, Plan);
      break;

    case SCSI_INQUIRY:
      UmsInquiry (Dev, Lun, Plan);
      break;

    case SCSI_MODE_SENSE6:
      UmsModeSense (Dev, Lun, FALSE, Plan);
      break;

    case SCSI_MODE_SENSE10:
      UmsModeSense (Dev, Lun, TRUE, Plan);
      break;

    case SCSI_PREVENT_ALLOW:
      Lun->PreventRemoval = (BOOLEAN)((Cb[4] & 0x03) != 0);
      break;

    case SCSI_START_STOP_UNIT:
      UmsStartStopUnit (Dev, Lun, Plan);
      break;

    case SCSI_READ_FORMAT_CAPACITIES:
      UmsReadFormatCapacities (Dev, Lun, Plan);
      break;

    case SCSI_READ_CAPACITY10:
      if (!UmsMediumReady (Lun)) {
        UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
        break;
      }

      Last = UmsBlockCount (Lun) - 1;
      PutBe32 (&Buf[0], (Last > MAX_UINT32) ? MAX_UINT32 : (UINT32)Last);
      PutBe32 (&Buf[4], Lun->BlockIo->Media->BlockSize);
      UmsReply (Plan, 8, 8);
      break;

    case SCSI_SERVICE_ACTION_IN16:
      if ((Cb[1] & 0x1F) != SCSI_SAI_READ_CAPACITY16) {
        UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
        break;
      }

      if (!UmsMediumReady (Lun)) {
        UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
        break;
      }

      ZeroMem (Buf, 32);
      PutBe64 (&Buf[0], UmsBlockCount (Lun) - 1);
      PutBe32 (&Buf[8], Lun->BlockIo->Media->BlockSize);
      UmsReply (Plan, 32, GetBe32 (&Cb[10]));
      break;

    case SCSI_READ6:
    case SCSI_WRITE6:
      Lba    = ((UINT32)(Cb[1] & 0x1F) << 16) | GetBe16 (&Cb[2]);
      Blocks = (Cb[4] == 0) ? 256 : Cb[4];
      UmsReadWrite (Dev, Lun, (BOOLEAN)(Cb[0] == SCSI_WRITE6), Lba, Blocks, Plan);
      break;

    case SCSI_READ10:
    case SCSI_WRITE10:
      UmsReadWrite (Dev, Lun, (BOOLEAN)(Cb[0] == SCSI_WRITE10), GetBe32 (&Cb[2]), GetBe16 (&Cb[7]), Plan);
      break;

    case SCSI_READ12:
    case SCSI_WRITE12:
      UmsReadWrite (Dev, Lun, (BOOLEAN)(Cb[0] == SCSI_WRITE12), GetBe32 (&Cb[2]), GetBe32 (&Cb[6]), Plan);
      break;

    case SCSI_READ16:
    case SCSI_WRITE16:
      UmsReadWrite (Dev, Lun, (BOOLEAN)(Cb[0] == SCSI_WRITE16), GetBe64 (&Cb[2]), GetBe32 (&Cb[10]), Plan);
      break;

    case SCSI_VERIFY10:
    case SCSI_VERIFY16:
      //
      // BYTCHK would add a data-out stage comparing data: not supported.
      // Without it the medium is simply reported as verified.
      //
      if ((Cb[1] & 0x06) != 0) {
        UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
        break;
      }

      if (!UmsMediumReady (Lun)) {
        UmsFail (Lun, Plan, UMS_SK_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
        break;
      }

      if (Cb[0] == SCSI_VERIFY10) {
        Lba    = GetBe32 (&Cb[2]);
        Blocks = GetBe16 (&Cb[7]);
      } else {
        Lba    = GetBe64 (&Cb[2]);
        Blocks = GetBe32 (&Cb[10]);
      }

      if ((Lba > UmsBlockCount (Lun)) || (Blocks > UmsBlockCount (Lun) - Lba)) {
        UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE);
      }

      break;

    case SCSI_SYNCHRONIZE_CACHE10:
    case SCSI_SYNCHRONIZE_CACHE16:
      UmsSynchronizeCache (Lun, Plan);
      break;

    default:
      UmsFail (Lun, Plan, UMS_SK_ILLEGAL_REQUEST, ASC_INVALID_OPCODE);
      break;
  }
}
