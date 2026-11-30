/** @file
  Default write policy for the UFS LUNs, decided from the partition names in
  each LUN's own GPT.

  Google Tensor G2 (gs201) phones keep the boot chain on the two UFS boot
  logical units (BootControl.cpp in AOSP device/google/gs-common bootctrl
  switches between them with the bBootLunEn attribute) and device-unique
  data on a small separate LUN. On the Pixel Fold (felix, gs201) the LUNs
  are: LUN 0 ~256 GB with the 31-entry main GPT (persist ... super,
  userdata), LUN 1 and LUN 2 32 MiB each (bl1/pbl/bl2/dram_train/abl/bl31/
  tzsw/gsa/ldfw/dpm _a and _b), LUN 3 4 MiB (devinfo, pinfo, blenv,
  mfg_data). The Pixel 7a (lynx) is expected to match but this has not been
  verified, so the policy does not hard-code LUN numbers: a LUN is writable
  by default only if its GPT is valid, contains "userdata" or "super" and
  contains none of the firmware/device-data names below.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>

#include <Uefi/UefiGpt.h>

#include "UmsInternal.h"

#define UMS_GPT_MAX_ENTRIES  256

//
// Boot chain and secure-world firmware (with or without _a/_b).
//
STATIC CONST CHAR8  *CONST  mBootNames[] = {
  "bl1",   "pbl",  "bl2",     "bl31",       "abl",  "tzsw",
  "gsa",   "ldfw", "gsa_bl1", "dram_train", "dpm",  "gcf",
  "trusty", "bootloader"
};

//
// Device-unique data that lives on its own small LUN on gs201.
//
STATIC CONST CHAR8  *CONST  mDeviceDataNames[] = {
  "devinfo", "pinfo", "blenv", "mfg_data"
};

//
// Partitions written to only by the device itself, holding per-device data
// that no factory image restores. On a writable LUN their blocks stay
// write-protected (unless -rw-all). Sources: gs201-sepolicy file_contexts
// gives each of these its own block-device type (efs_block_device,
// persist_block_device, frp_block_device, fips_block_device,
// modem_userdata_block_device, mfg_data_block_device, devinfo_block_device);
// fstab.modem / fstab.persist mount efs, efs_backup, modem_userdata and
// persist as formattable per-device file systems; none of them is in the
// Pixel factory images. userdata, super, metadata, misc, klog and the A/B
// images stay writable.
//
STATIC CONST CHAR8  *CONST  mRangeProtectNames[] = {
  "efs",     "efs_backup", "efs_config", "modem_userdata", "persist",
  "frp",     "fips",       "mfg_data",   "devinfo",        "pinfo",
  "blenv"
};

STATIC UINT32   mCrcTable[256];
STATIC BOOLEAN  mCrcTableReady = FALSE;

/**
  IEEE 802.3 CRC32, as used by GPT.
**/
STATIC
UINT32
UmsCrc32 (
  IN CONST VOID  *Data,
  IN UINTN       Length
  )
{
  CONST UINT8  *Byte;
  UINT32       Crc;
  UINT32       Index;
  UINT32       Bit;
  UINT32       Value;

  if (!mCrcTableReady) {
    for (Index = 0; Index < 256; Index++) {
      Value = Index;
      for (Bit = 0; Bit < 8; Bit++) {
        Value = ((Value & 1) != 0) ? ((Value >> 1) ^ 0xEDB88320U) : (Value >> 1);
      }

      mCrcTable[Index] = Value;
    }

    mCrcTableReady = TRUE;
  }

  Byte = Data;
  Crc  = 0xFFFFFFFFU;
  while (Length-- != 0) {
    Crc = mCrcTable[(Crc ^ *Byte++) & 0xFF] ^ (Crc >> 8);
  }

  return ~Crc;
}

/**
  TRUE if Name equals Base, Base_a or Base_b.
**/
STATIC
BOOLEAN
UmsNameMatches (
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Base
  )
{
  UINTN  BaseLen;
  UINTN  NameLen;

  BaseLen = AsciiStrLen (Base);
  NameLen = AsciiStrLen (Name);
  if (AsciiStrnCmp (Name, Base, BaseLen) != 0) {
    return FALSE;
  }

  if (NameLen == BaseLen) {
    return TRUE;
  }

  return (BOOLEAN)((NameLen == BaseLen + 2) && (Name[BaseLen] == '_') &&
                   ((Name[BaseLen + 1] == 'a') || (Name[BaseLen + 1] == 'b')));
}

STATIC
BOOLEAN
UmsNameInList (
  IN CONST CHAR8         *Name,
  IN CONST CHAR8 *CONST  *List,
  IN UINTN               Count
  )
{
  UINTN  Index;

  for (Index = 0; Index < Count; Index++) {
    if (UmsNameMatches (Name, List[Index])) {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Append Name to the comma-separated summary, if it fits.
**/
STATIC
VOID
UmsAddToSummary (
  IN OUT UMS_LUN      *Lun,
  IN     CONST CHAR8  *Name
  )
{
  UINTN  Used;
  UINTN  NameLen;

  Used    = AsciiStrLen (Lun->Summary);
  NameLen = AsciiStrLen (Name);
  if (Used + NameLen + 2 >= sizeof (Lun->Summary)) {
    if ((Used + 4 < sizeof (Lun->Summary)) && ((Used < 3) || (Lun->Summary[Used - 1] != '.'))) {
      CopyMem (&Lun->Summary[Used], "...", 4);
    }

    return;
  }

  if (Used != 0) {
    Lun->Summary[Used++] = ',';
  }

  CopyMem (&Lun->Summary[Used], Name, NameLen + 1);
}

/**
  Add an inclusive LBA range to the LUN's write-protected list.

  @retval FALSE  The list is full.
**/
STATIC
BOOLEAN
UmsAddProtected (
  IN OUT UMS_LUN      *Lun,
  IN     EFI_LBA      Start,
  IN     EFI_LBA      End,
  IN     CONST CHAR8  *Name OPTIONAL
  )
{
  UINTN  Used;
  UINTN  NameLen;

  if (Lun->ProtectedCount == UMS_MAX_PROTECTED_RANGES) {
    return FALSE;
  }

  Lun->Protected[Lun->ProtectedCount].Start = Start;
  Lun->Protected[Lun->ProtectedCount].End   = End;
  Lun->ProtectedCount++;

  if (Name != NULL) {
    Used    = AsciiStrLen (Lun->ProtectedNames);
    NameLen = AsciiStrLen (Name);
    if (Used + NameLen + 2 < sizeof (Lun->ProtectedNames)) {
      if (Used != 0) {
        Lun->ProtectedNames[Used++] = ',';
      }

      CopyMem (&Lun->ProtectedNames[Used], Name, NameLen + 1);
    }
  }

  return TRUE;
}

BOOLEAN
UmsLunClassIsProtected (
  IN UMS_LUN_CLASS  Class
  )
{
  return (BOOLEAN)(Class != UmsLunClassData);
}

VOID
UmsClassifyLun (
  IN     EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN     VOID                   *Scratch,
  IN     UINTN                  ScratchSize,
  IN OUT UMS_LUN                *Lun
  )
{
  EFI_STATUS                  Status;
  EFI_BLOCK_IO_MEDIA          *Media;
  EFI_PARTITION_TABLE_HEADER  *Header;
  EFI_PARTITION_ENTRY         *Entry;
  UINT32                      HeaderCrc;
  UINT32                      EntrySize;
  UINT32                      EntryCount;
  UINTN                       ArraySize;
  UINTN                       ReadSize;
  UINT32                      Index;
  UINTN                       Char;
  CHAR8                       Name[37];
  BOOLEAN                     HasBoot;
  BOOLEAN                     HasDeviceData;
  BOOLEAN                     HasData;
  BOOLEAN                     RangesOk;
  EFI_LBA                     EntryLba;
  EFI_LBA                     FirstUsable;
  EFI_LBA                     LastUsable;
  EFI_LBA                     Alternate;
  EFI_LBA                     EntryBlocks;
  EFI_LBA                     PrimaryEnd;
  EFI_LBA                     BackupStart;

  Lun->Class             = UmsLunClassUnknown;
  Lun->PartitionCount    = 0;
  Lun->Summary[0]        = '\0';
  Lun->ProtectedCount    = 0;
  Lun->ProtectedNames[0] = '\0';

  Media = BlockIo->Media;
  if (!Media->MediaPresent || (Media->BlockSize < 512) || (ScratchSize < 2 * Media->BlockSize) ||
      (Media->LastBlock < 2))
  {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(no medium)");
    return;
  }

  //
  // Primary GPT header at LBA 1.
  //
  Status = BlockIo->ReadBlocks (BlockIo, Media->MediaId, 1, Media->BlockSize, Scratch);
  if (EFI_ERROR (Status)) {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(read error)");
    return;
  }

  Header = Scratch;
  if ((Header->Header.Signature != EFI_PTAB_HEADER_ID) || (Header->MyLBA != 1) ||
      (Header->Header.HeaderSize < sizeof (EFI_PARTITION_TABLE_HEADER)) ||
      (Header->Header.HeaderSize > Media->BlockSize))
  {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(no GPT)");
    return;
  }

  HeaderCrc            = Header->Header.CRC32;
  Header->Header.CRC32 = 0;
  if (UmsCrc32 (Header, Header->Header.HeaderSize) != HeaderCrc) {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(bad GPT CRC)");
    return;
  }

  EntrySize  = Header->SizeOfPartitionEntry;
  EntryCount = Header->NumberOfPartitionEntries;
  if ((EntrySize < sizeof (EFI_PARTITION_ENTRY)) || ((EntrySize % 8) != 0) ||
      (EntryCount == 0) || (EntryCount > UMS_GPT_MAX_ENTRIES) ||
      (Header->PartitionEntryLBA < 2) || (Header->PartitionEntryLBA > Media->LastBlock))
  {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(bad GPT)");
    return;
  }

  ArraySize = (UINTN)EntrySize * EntryCount;
  ReadSize  = ((ArraySize + Media->BlockSize - 1) / Media->BlockSize) * Media->BlockSize;
  if ((ReadSize > ScratchSize) ||
      (Header->PartitionEntryLBA + ReadSize / Media->BlockSize - 1 > Media->LastBlock))
  {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(bad GPT)");
    return;
  }

  //
  // Keep what we need from the header: Scratch is reused for the entries.
  //
  EntryLba    = Header->PartitionEntryLBA;
  FirstUsable = Header->FirstUsableLBA;
  LastUsable  = Header->LastUsableLBA;
  Alternate   = Header->AlternateLBA;
  EntryBlocks = ReadSize / Media->BlockSize;

  HeaderCrc = Header->PartitionEntryArrayCRC32;
  Status    = BlockIo->ReadBlocks (BlockIo, Media->MediaId, EntryLba, ReadSize, Scratch);
  if (EFI_ERROR (Status) || (UmsCrc32 (Scratch, ArraySize) != HeaderCrc)) {
    AsciiStrCpyS (Lun->Summary, sizeof (Lun->Summary), "(bad GPT entries)");
    return;
  }

  //
  // Write-protect both GPT areas. Primary: LBA 0 (protective MBR) up to the
  // end of the entry array, or up to FirstUsableLBA - 1 if that is further.
  // Backup: from the standard backup entry array (or LastUsableLBA + 1 if
  // lower) to the end of the LUN, plus the area at AlternateLBA if the
  // header points elsewhere.
  //
  RangesOk   = TRUE;
  PrimaryEnd = EntryLba + EntryBlocks - 1;
  if ((FirstUsable > PrimaryEnd + 1) && (FirstUsable <= Media->LastBlock)) {
    PrimaryEnd = FirstUsable - 1;
  }

  RangesOk    = (BOOLEAN)(RangesOk && UmsAddProtected (Lun, 0, PrimaryEnd, "GPT"));
  BackupStart = (Media->LastBlock > EntryBlocks + PrimaryEnd) ? Media->LastBlock - EntryBlocks : PrimaryEnd + 1;
  if ((LastUsable >= FirstUsable) && (LastUsable > PrimaryEnd) && (LastUsable < BackupStart)) {
    BackupStart = LastUsable + 1;
  }

  RangesOk = (BOOLEAN)(RangesOk && UmsAddProtected (Lun, BackupStart, Media->LastBlock, NULL));
  if ((Alternate < BackupStart) && (Alternate > PrimaryEnd + EntryBlocks)) {
    RangesOk = (BOOLEAN)(RangesOk && UmsAddProtected (Lun, Alternate - EntryBlocks, Alternate, NULL));
  }

  HasBoot       = FALSE;
  HasDeviceData = FALSE;
  HasData       = FALSE;
  for (Index = 0; Index < EntryCount; Index++) {
    Entry = (EFI_PARTITION_ENTRY *)((UINT8 *)Scratch + (UINTN)Index * EntrySize);
    if (IsZeroGuid (&Entry->PartitionTypeGUID)) {
      continue;
    }

    for (Char = 0; Char < 36; Char++) {
      if (Entry->PartitionName[Char] == 0) {
        break;
      }

      Name[Char] = ((Entry->PartitionName[Char] >= 0x20) && (Entry->PartitionName[Char] < 0x7F)) ?
                   (CHAR8)Entry->PartitionName[Char] : '?';
    }

    Name[Char] = '\0';
    Lun->PartitionCount++;
    UmsAddToSummary (Lun, Name);

    if (UmsNameInList (Name, mBootNames, ARRAY_SIZE (mBootNames))) {
      HasBoot = TRUE;
    } else if (UmsNameInList (Name, mDeviceDataNames, ARRAY_SIZE (mDeviceDataNames))) {
      HasDeviceData = TRUE;
    } else if ((AsciiStrCmp (Name, "userdata") == 0) || (AsciiStrCmp (Name, "super") == 0)) {
      HasData = TRUE;
    }

    if (UmsNameInList (Name, mRangeProtectNames, ARRAY_SIZE (mRangeProtectNames))) {
      if ((Entry->StartingLBA > Entry->EndingLBA) || (Entry->EndingLBA > Media->LastBlock)) {
        RangesOk = FALSE;               // cannot protect it precisely
      } else {
        RangesOk = (BOOLEAN)(RangesOk && UmsAddProtected (Lun, Entry->StartingLBA, Entry->EndingLBA, Name));
      }
    }
  }

  if (!RangesOk) {
    //
    // A range could not be recorded: protect the whole LUN instead.
    //
    HasDeviceData = TRUE;
  }

  if (HasBoot) {
    Lun->Class = UmsLunClassBoot;
  } else if (HasDeviceData) {
    Lun->Class = UmsLunClassDeviceData;
  } else if (HasData) {
    Lun->Class = UmsLunClassData;
  } else {
    Lun->Class = UmsLunClassUnknown;
  }
}
