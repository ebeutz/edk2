/** @file
  SMBIOS tables for the Google Pixel 7a.

  Static identification data (vendor, product, SoC) is compiled in. The
  dynamic parts are discovered at boot:
    - DRAM size and banks: /memory nodes of the DTB copy published by PrePi
      (gFdtHobGuid), i.e. what the boot loader reported;
    - CPU count: /cpus nodes of the same DTB;
    - cache geometry: CLIDR_EL1 / CCSIDR_EL1 of the boot CPU (the other core
      types of this big.LITTLE SoC may have different caches);
    - processor ID: MIDR_EL1 of the boot CPU;
    - system serial number: the DT root "serial-number" property, if any.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Guid/FdtHob.h>
#include <IndustryStandard/SmBios.h>
#include <Protocol/Smbios.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define MAX_STRINGS       8
#define MAX_DRAM_BANKS    16
#define MAX_CACHE_LEVELS  3

//
// Nominal figures for Google Tensor G2 (gs201) / Pixel 7a. Not measured.
//
#define CPU_MAX_SPEED_MHZ  2850       // Cortex-X1 cores
#define CPU_EXT_CLOCK_MHZ  0          // unknown

STATIC EFI_SMBIOS_PROTOCOL  *mSmbios;
STATIC CONST VOID           *mFdt;

/**
  Add one SMBIOS record followed by its string set.

  @param[in]  Record   Formatted area (Hdr.Length bytes).
  @param[in]  Strings  NULL terminated array of ASCII strings (may be NULL).
  @param[out] Handle   Assigned handle (optional).

  @return  Status of EFI_SMBIOS_PROTOCOL.Add().
**/
STATIC
EFI_STATUS
AddRecord (
  IN  SMBIOS_STRUCTURE  *Record,
  IN  CONST CHAR8       **Strings  OPTIONAL,
  OUT SMBIOS_HANDLE     *Handle    OPTIONAL
  )
{
  UINTN          Size;
  UINTN          Index;
  UINTN          Len;
  UINT8          *Buffer;
  UINT8          *Ptr;
  SMBIOS_HANDLE  NewHandle;
  EFI_STATUS     Status;

  Size = Record->Length;
  for (Index = 0; Strings != NULL && Strings[Index] != NULL; Index++) {
    Size += AsciiStrLen (Strings[Index]) + 1;
  }

  Size  += (Index == 0) ? 2 : 1;
  Buffer = AllocateZeroPool (Size);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (Buffer, Record, Record->Length);
  Ptr = Buffer + Record->Length;
  for (Index = 0; Strings != NULL && Strings[Index] != NULL; Index++) {
    Len = AsciiStrLen (Strings[Index]) + 1;
    CopyMem (Ptr, Strings[Index], Len);
    Ptr += Len;
  }

  NewHandle = SMBIOS_HANDLE_PI_RESERVED;
  Status    = mSmbios->Add (mSmbios, NULL, &NewHandle, (EFI_SMBIOS_TABLE_HEADER *)Buffer);
  FreePool (Buffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: type %u: %r\n", __func__, Record->Type, Status));
  } else if (Handle != NULL) {
    *Handle = NewHandle;
  }

  return Status;
}

/**
  Read the DRAM banks from the DTB /memory nodes.

  @param[out] Base   Bank bases.
  @param[out] Size   Bank sizes.

  @return  Number of banks.
**/
STATIC
UINTN
GetDramBanks (
  OUT UINT64  *Base,
  OUT UINT64  *Size
  )
{
  INT32         Node;
  INT32         Len;
  INT32         Ac;
  INT32         Sc;
  INT32         Offset;
  INT32         Cell;
  CONST UINT32  *Reg;
  CONST CHAR8   *Type;
  UINTN         Count;
  UINT64        Value[2];

  Count = 0;
  if (mFdt == NULL) {
    return 0;
  }

  Ac = FdtAddressCells (mFdt, 0);
  Sc = FdtSizeCells (mFdt, 0);
  if ((Ac < 1) || (Ac > 2) || (Sc < 1) || (Sc > 2)) {
    return 0;
  }

  FdtForEachSubnode (Node, mFdt, 0) {
    Type = FdtGetProp (mFdt, Node, "device_type", &Len);
    if ((Type == NULL) || (AsciiStrCmp (Type, "memory") != 0)) {
      continue;
    }

    Reg = FdtGetProp (mFdt, Node, "reg", &Len);
    if (Reg == NULL) {
      continue;
    }

    for (Offset = 0;
         ((Offset + Ac + Sc) * (INT32)sizeof (UINT32) <= Len) && (Count < MAX_DRAM_BANKS);
         Offset += Ac + Sc)
    {
      Value[0] = 0;
      Value[1] = 0;
      for (Cell = 0; Cell < Ac; Cell++) {
        Value[0] = LShiftU64 (Value[0], 32) | Fdt32ToCpu (Reg[Offset + Cell]);
      }

      for (Cell = 0; Cell < Sc; Cell++) {
        Value[1] = LShiftU64 (Value[1], 32) | Fdt32ToCpu (Reg[Offset + Ac + Cell]);
      }

      if (Value[1] != 0) {
        Base[Count] = Value[0];
        Size[Count] = Value[1];
        Count++;
      }
    }
  }

  return Count;
}

/**
  Count the enabled CPUs in the DTB.

  @return  Number of CPUs (at least 1).
**/
STATIC
UINT16
GetCpuCount (
  VOID
  )
{
  INT32        Cpus;
  INT32        Node;
  INT32        Len;
  CONST CHAR8  *Prop;
  UINT16       Count;

  Count = 0;
  if (mFdt != NULL) {
    Cpus = FdtPathOffset (mFdt, "/cpus");
    if (Cpus >= 0) {
      FdtForEachSubnode (Node, mFdt, Cpus) {
        Prop = FdtGetProp (mFdt, Node, "device_type", &Len);
        if ((Prop == NULL) || (AsciiStrCmp (Prop, "cpu") != 0)) {
          continue;
        }

        Prop = FdtGetProp (mFdt, Node, "status", &Len);
        if ((Prop != NULL) && (Len > 0) &&
            (AsciiStrCmp (Prop, "okay") != 0) && (AsciiStrCmp (Prop, "ok") != 0))
        {
          continue;
        }

        Count++;
      }
    }
  }

  return (Count == 0) ? 1 : Count;
}

/**
  Type 0: BIOS information.
**/
STATIC
VOID
AddType0 (
  VOID
  )
{
  SMBIOS_TABLE_TYPE0  Rec;
  CHAR8               Vendor[64];
  CHAR8               Version[64];
  CONST CHAR8         *Strings[MAX_STRINGS];

  ZeroMem (&Rec, sizeof (Rec));
  Rec.Hdr.Type                                = EFI_SMBIOS_TYPE_BIOS_INFORMATION;
  Rec.Hdr.Length                              = sizeof (Rec);
  Rec.Vendor                                  = 1;
  Rec.BiosVersion                             = 2;
  Rec.BiosReleaseDate                         = 3;
  Rec.BiosSegment                             = 0;
  Rec.BiosSize                                = (UINT8)((FixedPcdGet32 (PcdFdSize) / SIZE_64KB) - 1);
  Rec.BiosCharacteristics.BiosCharacteristicsNotSupported = 0;
  Rec.BiosCharacteristics.SelectableBootIsSupported       = 1;
  Rec.BIOSCharacteristicsExtensionBytes[1]    = BIT3;   // UEFI is supported
  Rec.SystemBiosMajorRelease                  = 0;
  Rec.SystemBiosMinorRelease                  = 1;
  Rec.EmbeddedControllerFirmwareMajorRelease  = 0xFF;
  Rec.EmbeddedControllerFirmwareMinorRelease  = 0xFF;

  UnicodeStrToAsciiStrS ((CHAR16 *)FixedPcdGetPtr (PcdFirmwareVendor), Vendor, sizeof (Vendor));
  UnicodeStrToAsciiStrS ((CHAR16 *)FixedPcdGetPtr (PcdFirmwareVersionString), Version, sizeof (Version));
  Strings[0] = Vendor;
  Strings[1] = Version;
  Strings[2] = __DATE__;
  Strings[3] = NULL;
  AddRecord (&Rec.Hdr, Strings, NULL);
}

/**
  Types 1, 2, 3: system, baseboard, chassis.
**/
STATIC
VOID
AddSystemTypes (
  VOID
  )
{
  SMBIOS_TABLE_TYPE1  Rec1;
  SMBIOS_TABLE_TYPE2  Rec2;
  SMBIOS_TABLE_TYPE3  Rec3;
  SMBIOS_HANDLE       Chassis;
  CONST CHAR8         *Strings[MAX_STRINGS];
  CONST CHAR8         *Serial;
  INT32               Len;

  Serial = NULL;
  if (mFdt != NULL) {
    Serial = FdtGetProp (mFdt, 0, "serial-number", &Len);
    if ((Serial != NULL) && ((Len <= 1) || (Serial[Len - 1] != '\0'))) {
      Serial = NULL;
    }
  }

  if (Serial == NULL) {
    Serial = "Not Specified";
  }

  ZeroMem (&Rec3, sizeof (Rec3));
  Rec3.Hdr.Type          = EFI_SMBIOS_TYPE_SYSTEM_ENCLOSURE;
  Rec3.Hdr.Length        = OFFSET_OF (SMBIOS_TABLE_TYPE3, ContainedElements) + 1;   // + SKU string
  Rec3.Manufacturer      = 1;
  Rec3.Type              = MiscChassisTypeHandHeld;
  Rec3.Version           = 2;
  Rec3.SerialNumber      = 3;
  Rec3.AssetTag          = 0;
  Rec3.BootupState       = ChassisStateSafe;
  Rec3.PowerSupplyState  = ChassisStateSafe;
  Rec3.ThermalState      = ChassisStateSafe;
  Rec3.SecurityStatus    = ChassisSecurityStatusNone;
  Strings[0]             = "Google";
  Strings[1]             = "lynx";
  Strings[2]             = Serial;
  Strings[3]             = NULL;
  Chassis                = 0xFFFF;
  AddRecord (&Rec3.Hdr, Strings, &Chassis);

  ZeroMem (&Rec1, sizeof (Rec1));
  Rec1.Hdr.Type     = EFI_SMBIOS_TYPE_SYSTEM_INFORMATION;
  Rec1.Hdr.Length   = sizeof (Rec1);
  Rec1.Manufacturer = 1;
  Rec1.ProductName  = 2;
  Rec1.Version      = 3;
  Rec1.SerialNumber = 4;
  Rec1.WakeUpType   = SystemWakeupTypePowerSwitch;
  Rec1.SKUNumber    = 5;
  Rec1.Family       = 6;
  Strings[0]        = "Google";
  Strings[1]        = "Pixel 7a";
  Strings[2]        = "lynx";
  Strings[3]        = Serial;
  Strings[4]        = "lynx";
  Strings[5]        = "Pixel";
  Strings[6]        = NULL;
  AddRecord (&Rec1.Hdr, Strings, NULL);

  ZeroMem (&Rec2, sizeof (Rec2));
  Rec2.Hdr.Type                       = EFI_SMBIOS_TYPE_BASEBOARD_INFORMATION;
  Rec2.Hdr.Length                     = OFFSET_OF (SMBIOS_TABLE_TYPE2, ContainedObjectHandles);
  Rec2.Manufacturer                   = 1;
  Rec2.ProductName                    = 2;
  Rec2.Version                        = 3;
  Rec2.SerialNumber                   = 4;
  Rec2.FeatureFlag.Motherboard        = 1;
  Rec2.ChassisHandle                  = Chassis;
  Rec2.BoardType                      = BaseBoardTypeMotherBoard;
  Strings[0]                          = "Google";
  Strings[1]                          = "lynx";
  Strings[2]                          = "Tensor G2 (gs201)";
  Strings[3]                          = Serial;
  Strings[4]                          = NULL;
  AddRecord (&Rec2.Hdr, Strings, NULL);
}

/**
  Add a type 7 record for one cache level of the boot CPU.

  @param[in]  Level       Cache level (1-based).
  @param[in]  CacheType   CLIDR Ctype field for this level.
  @param[out] Handle      Assigned handle.
**/
STATIC
VOID
AddCacheLevel (
  IN  UINT32         Level,
  IN  UINT32         CacheType,
  OUT SMBIOS_HANDLE  *Handle
  )
{
  SMBIOS_TABLE_TYPE7  Rec;
  UINT64              Ccsidr;
  UINT64              LineSize;
  UINT64              Ways;
  UINT64              Sets;
  UINT64              SizeKb;
  UINT32              Selector;
  UINT32              Pass;
  UINT32              Passes;
  CHAR8               Name[16];
  CONST CHAR8         *Strings[2];

  //
  // Separate I/D caches (Ctype 3) are reported as one record per side.
  //
  Passes = (CacheType == 3) ? 2 : 1;
  SizeKb = 0;
  Ways   = 0;
  for (Pass = 0; Pass < Passes; Pass++) {
    Selector = ((Level - 1) << 1) |
               (((CacheType == 1) || ((CacheType == 3) && (Pass == 1))) ? 1 : 0);
    Ccsidr   = ReadCCSIDR (Selector);
    LineSize = LShiftU64 (1, (UINTN)(Ccsidr & 0x7) + 4);
    if (ArmHasCcidx ()) {
      Ways = ((Ccsidr >> 3) & 0x1FFFFF) + 1;
      Sets = ((Ccsidr >> 32) & 0xFFFFFF) + 1;
    } else {
      Ways = ((Ccsidr >> 3) & 0x3FF) + 1;
      Sets = ((Ccsidr >> 13) & 0x7FFF) + 1;
    }

    SizeKb += DivU64x32 (MultU64x64 (MultU64x64 (LineSize, Ways), Sets), 1024);
  }

  ZeroMem (&Rec, sizeof (Rec));
  Rec.Hdr.Type             = EFI_SMBIOS_TYPE_CACHE_INFORMATION;
  Rec.Hdr.Length           = sizeof (Rec);
  Rec.SocketDesignation    = 1;
  Rec.CacheConfiguration   = (UINT16)((Level - 1) | BIT7 | (1 << 8));   // enabled, write back
  if (SizeKb <= SMBIOS_CACHE_SIZE_MAX_SIZE_1K_GRANULARITY) {
    Rec.MaximumCacheSize.Size = (UINT16)SizeKb;
  } else {
    Rec.MaximumCacheSize.Size           = (UINT16)MIN (SizeKb / 64, SMBIOS_CACHE_SIZE_MAX_SIZE_1K_GRANULARITY);
    Rec.MaximumCacheSize.Granularity64K = 1;
  }

  Rec.InstalledSize          = Rec.MaximumCacheSize;
  Rec.MaximumCacheSize2.Size = (UINT32)SizeKb;
  Rec.InstalledSize2         = Rec.MaximumCacheSize2;
  Rec.SupportedSRAMType.Unknown = 1;
  Rec.CurrentSRAMType.Unknown   = 1;
  Rec.CacheSpeed           = 0;
  Rec.ErrorCorrectionType  = CacheErrorUnknown;
  Rec.SystemCacheType      = (CacheType == 1) ? CacheTypeInstruction :
                             (CacheType == 2) ? CacheTypeData :
                             (CacheType == 3) ? CacheTypeUnified : CacheTypeUnified;
  switch (Ways) {
    case 1:  Rec.Associativity = CacheAssociativityDirectMapped;
      break;
    case 2:  Rec.Associativity = CacheAssociativity2Way;
      break;
    case 4:  Rec.Associativity = CacheAssociativity4Way;
      break;
    case 8:  Rec.Associativity = CacheAssociativity8Way;
      break;
    case 12: Rec.Associativity = CacheAssociativity12Way;
      break;
    case 16: Rec.Associativity = CacheAssociativity16Way;
      break;
    default: Rec.Associativity = CacheAssociativityOther;
      break;
  }

  if (CacheType == 3) {
    //
    // Split I+D reported as a single record with the combined size.
    //
    Rec.SystemCacheType = CacheTypeOther;
  }

  AsciiSPrint (Name, sizeof (Name), "L%u Cache", Level);
  Strings[0] = Name;
  Strings[1] = NULL;
  AddRecord (&Rec.Hdr, Strings, Handle);
}

/**
  Types 4 and 7: processor and caches.
**/
STATIC
VOID
AddProcessor (
  VOID
  )
{
  SMBIOS_TABLE_TYPE4  Rec;
  SMBIOS_HANDLE       Cache[MAX_CACHE_LEVELS];
  UINT32              Clidr;
  UINT32              Level;
  UINT32              CacheType;
  UINT16              Cpus;
  UINT64              Midr;
  CONST CHAR8         *Strings[MAX_STRINGS];

  Cache[0] = 0xFFFF;
  Cache[1] = 0xFFFF;
  Cache[2] = 0xFFFF;
  Clidr    = ReadCLIDR ();
  for (Level = 1; Level <= MAX_CACHE_LEVELS; Level++) {
    CacheType = (Clidr >> ((Level - 1) * 3)) & 0x7;
    if ((CacheType == 0) || (CacheType > 4)) {
      break;
    }

    AddCacheLevel (Level, CacheType, &Cache[Level - 1]);
  }

  Cpus = GetCpuCount ();
  Midr = ArmReadMidr ();

  ZeroMem (&Rec, sizeof (Rec));
  Rec.Hdr.Type                  = EFI_SMBIOS_TYPE_PROCESSOR_INFORMATION;
  Rec.Hdr.Length                = sizeof (Rec);
  Rec.Socket                    = 1;
  Rec.ProcessorType             = CentralProcessor;
  Rec.ProcessorFamily           = ProcessorFamilyIndicatorFamily2;
  Rec.ProcessorFamily2          = ProcessorFamilyARMv8;
  Rec.ProcessorManufacturer     = 2;
  CopyMem (&Rec.ProcessorId, &Midr, sizeof (UINT32));
  Rec.ProcessorVersion          = 3;
  Rec.Voltage.ProcessorVoltageIndicateLegacy = 0;
  Rec.ExternalClock             = CPU_EXT_CLOCK_MHZ;
  Rec.MaxSpeed                  = CPU_MAX_SPEED_MHZ;
  Rec.CurrentSpeed              = CPU_MAX_SPEED_MHZ;
  Rec.Status                    = 0x41;   // socket populated, CPU enabled
  Rec.ProcessorUpgrade          = ProcessorUpgradeNone;
  Rec.L1CacheHandle             = Cache[0];
  Rec.L2CacheHandle             = Cache[1];
  Rec.L3CacheHandle             = Cache[2];
  Rec.CoreCount                 = (UINT8)MIN (Cpus, 0xFF);
  Rec.EnabledCoreCount          = Rec.CoreCount;
  Rec.ThreadCount               = Rec.CoreCount;
  Rec.CoreCount2                = Cpus;
  Rec.EnabledCoreCount2         = Cpus;
  Rec.ThreadCount2              = Cpus;
  Rec.ThreadEnabled             = Cpus;
  Rec.ProcessorCharacteristics  = BIT2 | BIT3 | BIT5 | BIT6 | BIT7;  // 64-bit, multi-core, exec protect, enh. virt, power/perf ctl
  Strings[0]                    = "SoC";
  Strings[1]                    = "Google";
  Strings[2]                    = "Tensor G2 (gs201): 2x Cortex-X1, 2x Cortex-A78, 4x Cortex-A55";
  Strings[3]                    = NULL;
  AddRecord (&Rec.Hdr, Strings, NULL);
}

/**
  Types 16, 17, 19: memory.
**/
STATIC
VOID
AddMemory (
  VOID
  )
{
  SMBIOS_TABLE_TYPE16  Rec16;
  SMBIOS_TABLE_TYPE17  Rec17;
  SMBIOS_TABLE_TYPE19  Rec19;
  SMBIOS_HANDLE        Array;
  UINT64               Base[MAX_DRAM_BANKS];
  UINT64               Size[MAX_DRAM_BANKS];
  UINT64               Total;
  UINT64               TotalMb;
  UINTN                Count;
  UINTN                Index;
  CONST CHAR8          *Strings[MAX_STRINGS];

  Count = GetDramBanks (Base, Size);
  Total = 0;
  for (Index = 0; Index < Count; Index++) {
    Total += Size[Index];
  }

  TotalMb = RShiftU64 (Total, 20);

  ZeroMem (&Rec16, sizeof (Rec16));
  Rec16.Hdr.Type              = EFI_SMBIOS_TYPE_PHYSICAL_MEMORY_ARRAY;
  Rec16.Hdr.Length            = sizeof (Rec16);
  Rec16.Location              = MemoryArrayLocationSystemBoard;
  Rec16.Use                   = MemoryArrayUseSystemMemory;
  Rec16.MemoryErrorCorrection = MemoryErrorCorrectionNone;
  Rec16.MemoryErrorInformationHandle = 0xFFFE;
  Rec16.NumberOfMemoryDevices = 1;
  if (RShiftU64 (Total, 10) < 0x80000000ULL) {
    Rec16.MaximumCapacity = (UINT32)RShiftU64 (Total, 10);
  } else {
    Rec16.MaximumCapacity         = 0x80000000;
    Rec16.ExtendedMaximumCapacity = Total;
  }

  Array = 0xFFFF;
  AddRecord (&Rec16.Hdr, NULL, &Array);

  ZeroMem (&Rec17, sizeof (Rec17));
  Rec17.Hdr.Type                    = EFI_SMBIOS_TYPE_MEMORY_DEVICE;
  Rec17.Hdr.Length                  = sizeof (Rec17);
  Rec17.MemoryArrayHandle           = Array;
  Rec17.MemoryErrorInformationHandle = 0xFFFE;
  Rec17.TotalWidth                  = 64;
  Rec17.DataWidth                   = 64;
  if (TotalMb < 0x7FFF) {
    Rec17.Size = (UINT16)TotalMb;
  } else {
    Rec17.Size         = 0x7FFF;
    Rec17.ExtendedSize = (UINT32)TotalMb;
  }

  Rec17.FormFactor                  = MemoryFormFactorRowOfChips;
  Rec17.DeviceLocator               = 1;
  Rec17.BankLocator                 = 2;
  Rec17.MemoryType                  = MemoryTypeLpddr5;
  Rec17.TypeDetail.Synchronous      = 1;
  Rec17.Manufacturer                = 3;
  Rec17.SerialNumber                = 4;
  Rec17.AssetTag                    = 0;
  Rec17.PartNumber                  = 5;
  Rec17.MemoryTechnology            = MemoryTechnologyDram;
  Rec17.MemoryOperatingModeCapability.Bits.VolatileMemory = 1;
  Strings[0]                        = "LPDDR5";
  Strings[1]                        = "SoC package";
  Strings[2]                        = "Not Specified";
  Strings[3]                        = "Not Specified";
  Strings[4]                        = "Not Specified";
  Strings[5]                        = NULL;
  AddRecord (&Rec17.Hdr, Strings, NULL);

  for (Index = 0; Index < Count; Index++) {
    ZeroMem (&Rec19, sizeof (Rec19));
    Rec19.Hdr.Type          = EFI_SMBIOS_TYPE_MEMORY_ARRAY_MAPPED_ADDRESS;
    Rec19.Hdr.Length        = sizeof (Rec19);
    Rec19.MemoryArrayHandle = Array;
    Rec19.PartitionWidth    = 1;
    if ((Base[Index] + Size[Index] - 1) < SIZE_4TB) {
      Rec19.StartingAddress = (UINT32)RShiftU64 (Base[Index], 10);
      Rec19.EndingAddress   = (UINT32)RShiftU64 (Base[Index] + Size[Index] - 1, 10);
    } else {
      Rec19.StartingAddress         = 0xFFFFFFFF;
      Rec19.EndingAddress           = 0xFFFFFFFF;
      Rec19.ExtendedStartingAddress = Base[Index];
      Rec19.ExtendedEndingAddress   = Base[Index] + Size[Index] - 1;
    }

    AddRecord (&Rec19.Hdr, NULL, NULL);
  }

  DEBUG ((DEBUG_INFO, "%a: %u DRAM banks, %Lu MB\n", __func__, Count, TotalMb));
}

/**
  Type 32: system boot information.
**/
STATIC
VOID
AddType32 (
  VOID
  )
{
  SMBIOS_TABLE_TYPE32  Rec;

  ZeroMem (&Rec, sizeof (Rec));
  Rec.Hdr.Type    = EFI_SMBIOS_TYPE_SYSTEM_BOOT_INFORMATION;
  Rec.Hdr.Length  = sizeof (Rec);
  Rec.BootStatus  = BootInformationStatusNoError;
  AddRecord (&Rec.Hdr, NULL, NULL);
}

/**
  Entry point.

  @param[in]  ImageHandle  Image handle.
  @param[in]  SystemTable  System table.

  @retval EFI_SUCCESS  Tables added (errors are logged).
**/
EFI_STATUS
EFIAPI
Pixel7aSmbiosDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *Hob;

  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&mSmbios);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if (Hob != NULL) {
    mFdt = (CONST VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA (Hob);
    if (FdtCheckHeader (mFdt) != 0) {
      mFdt = NULL;
    }
  }

  AddType0 ();
  AddSystemTypes ();
  AddProcessor ();
  AddMemory ();
  AddType32 ();
  return EFI_SUCCESS;
}
