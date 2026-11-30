## @file
#  Google Pixel 7a ("lynx", Google Tensor G2 / gs201) UEFI firmware.
#
#  The firmware is booted by the stock Android boot loader (ABL) as the
#  "kernel" of an Android boot image (fastboot boot), exactly like an arm64
#  Linux Image: DTB address in x0, MMU off, EL2 or EL1, unknown load address.
#  See README.md.
#
#  Build options (-D NAME=VALUE):
#    DEBUG_OUTPUT  FRAMEBUFFER (default on hardware): DEBUG output is drawn on
#                  the screen (Library/FrameBufferSerialPortLib).
#                  UART: Exynos USI UART (TensorG2Pkg ExynosUartSerialPortLib).
#                  PL011: QEMU virt PL011 (default when QEMU_SIM=TRUE).
#                  NONE: no debug output.
#    QEMU_SIM      TRUE: smoke-test build for qemu-system-aarch64 -M virt
#                  (PL011 at 0x09000000, GICv3 at 0x08000000/0x080A0000, no
#                  framebuffer, no SoC MMIO).
#    QEMU_FB       TRUE (with QEMU_SIM): emulate the boot framebuffer in QEMU
#                  RAM at 0x7E000000 to exercise SimpleFbDxe /
#                  FrameBufferSerialPortLib without a display.
#    QEMU_KEYS     TRUE (with QEMU_SIM): emulate the volume key GPIO data
#                  registers in QEMU RAM at 0x7F000044 / 0x7F0000E4 (poke
#                  them with the Shell "mm" command to simulate key presses).
#    ENABLE_UFS    TRUE: experimental UFS stack (TensorG2Pkg glue).
#
#  Copyright (c) 2011-2015, ARM Limited. All rights reserved.
#  Copyright (c) 2014-2020, Linaro Limited. All rights reserved.
#  Copyright (c) 2026, The EDK II contributors. All rights reserved.
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

[Defines]
  PLATFORM_NAME                  = Pixel7a
  PLATFORM_GUID                  = CB71798B-4F16-4D99-B9DC-F8A9A2B90FE6
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x0001001B
!ifndef QEMU_SIM
  DEFINE QEMU_SIM                = FALSE
!endif
!if $(QEMU_SIM) == TRUE
  OUTPUT_DIRECTORY               = Build/Pixel7aQemu
!else
  OUTPUT_DIRECTORY               = Build/Pixel7a
!endif
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE|NOOPT
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = Platform/Google/Pixel7aPkg/Pixel7a.fdf

!ifndef QEMU_SIM
  DEFINE QEMU_SIM                = FALSE
!endif
!ifndef QEMU_FB
  DEFINE QEMU_FB                 = FALSE
!endif
!ifndef QEMU_KEYS
  DEFINE QEMU_KEYS               = FALSE
!endif
  #
  # UFS: only attaches when the bootloader left the UFS link up (see
  # Silicon/Google/TensorG2Pkg/Drivers/TensorG2UfsDxe/README.md).
  #
!ifndef ENABLE_UFS
!if $(QEMU_SIM) == TRUE
  DEFINE ENABLE_UFS              = FALSE
!else
  DEFINE ENABLE_UFS              = TRUE
!endif
!endif

  #
  # USB: the DWC3 runs either as a host (keyboards, storage, Ethernet
  # adapters, with VBUS sourced on the USB-C port) or as a device (the
  # UsbMassStorageApp exposes UFS to a PC). Host mode is the default.
  #
!ifndef ENABLE_USB_DEVICE
  DEFINE ENABLE_USB_DEVICE       = FALSE
!endif
!ifndef ENABLE_USB_HOST
!if $(QEMU_SIM) == TRUE || $(ENABLE_USB_DEVICE) == TRUE
  DEFINE ENABLE_USB_HOST         = FALSE
!else
  DEFINE ENABLE_USB_HOST         = TRUE
!endif
!endif
!if $(ENABLE_USB_HOST) == TRUE && $(ENABLE_USB_DEVICE) == TRUE
  !error ENABLE_USB_HOST and ENABLE_USB_DEVICE are mutually exclusive
!endif
!if $(ENABLE_USB_DEVICE) == TRUE && $(ENABLE_UFS) == FALSE
  !error ENABLE_USB_DEVICE exposes UFS over USB and needs ENABLE_UFS=TRUE
!endif

  #
  # Real-time clock: the S2MPG12 PMIC RTC (through ACPM), or a software
  # clock (VirtualRealTimeClockLib) as a fallback.
  #
!ifndef PMIC_RTC
!if $(QEMU_SIM) == TRUE
  DEFINE PMIC_RTC                = FALSE
!else
  DEFINE PMIC_RTC                = TRUE
!endif
!endif

  #
  # Default OS hardware description handed over (changeable in Device
  # Manager): device tree (FALSE) or ACPI (TRUE).
  #
!ifndef PREFER_ACPI
  DEFINE PREFER_ACPI             = FALSE
!endif

  #
  # Network stack (USB Ethernet adapters in host mode): IPv4/IPv6, PXE,
  # HTTP(S) boot.
  #
!ifndef NETWORK_ENABLE
  DEFINE NETWORK_ENABLE          = $(ENABLE_USB_HOST)
!endif
  DEFINE NETWORK_HTTP_BOOT_ENABLE       = TRUE
  DEFINE NETWORK_ALLOW_HTTP_CONNECTIONS = TRUE
  DEFINE NETWORK_ISCSI_ENABLE           = FALSE
!include NetworkPkg/NetworkDefines.dsc.inc
!ifndef DEBUG_OUTPUT
!if $(QEMU_SIM) == TRUE
  DEFINE DEBUG_OUTPUT            = PL011
!else
  DEFINE DEBUG_OUTPUT            = FRAMEBUFFER
!endif
!endif

  DEFINE BUILD_SHELL             = TRUE
  DEFINE DEBUG_PRINT_ERROR_LEVEL = 0x8000004F

  #
  # FD layout (see Pixel7a.fdf): 64 KB Linux Image header / temporary stack
  # area followed by the compressed main FV.
  #
  DEFINE FD_SIZE                 = 0x00400000
  DEFINE FD_NUM_BLOCKS           = 0x400
  DEFINE FD_HEADER_SIZE          = 0x00010000
  DEFINE FVMAIN_COMPACT_SIZE     = 0x003F0000

  #
  # The arm64 Image header in Pixel7a.fdf hard-codes image_size (= FD_SIZE)
  # and the branch to the FV (= FD_HEADER_SIZE): update it together with
  # these values, then this guard.
  #
!if $(FD_SIZE) != 0x00400000 || $(FD_HEADER_SIZE) != 0x00010000
  !error FD_SIZE/FD_HEADER_SIZE changed: update the Image header (image_size, code1 branch) in Pixel7a.fdf
!endif

!if $(DEBUG_OUTPUT) != FRAMEBUFFER && $(DEBUG_OUTPUT) != UART && $(DEBUG_OUTPUT) != PL011 && $(DEBUG_OUTPUT) != NONE
  !error DEBUG_OUTPUT must be FRAMEBUFFER, UART, PL011 or NONE
!endif

!include MdePkg/MdeLibs.dsc.inc

################################################################################
#
# Library classes
#
################################################################################
[LibraryClasses.common]
!if $(TARGET) == RELEASE
  DebugLib|MdePkg/Library/BaseDebugLibNull/BaseDebugLibNull.inf
!else
  DebugLib|MdePkg/Library/BaseDebugLibSerialPort/BaseDebugLibSerialPort.inf
!endif
  DebugPrintErrorLevelLib|MdePkg/Library/BaseDebugPrintErrorLevelLib/BaseDebugPrintErrorLevelLib.inf

  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLibOptDxe/BaseMemoryLibOptDxe.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  PcdLib|MdePkg/Library/DxePcdLib/DxePcdLib.inf
  PerformanceLib|MdePkg/Library/BasePerformanceLibNull/BasePerformanceLibNull.inf
  PeCoffGetEntryPointLib|MdePkg/Library/BasePeCoffGetEntryPointLib/BasePeCoffGetEntryPointLib.inf
  PeCoffLib|MdePkg/Library/BasePeCoffLib/BasePeCoffLib.inf
  PeCoffExtraActionLib|ArmPkg/Library/DebugPeCoffExtraActionLib/DebugPeCoffExtraActionLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsic.inf
  UefiDecompressLib|MdePkg/Library/BaseUefiDecompressLib/BaseUefiDecompressLib.inf
  ImagePropertiesRecordLib|MdeModulePkg/Library/ImagePropertiesRecordLib/ImagePropertiesRecordLib.inf
  ReportStatusCodeLib|MdePkg/Library/BaseReportStatusCodeLibNull/BaseReportStatusCodeLibNull.inf
  DebugAgentLib|MdeModulePkg/Library/DebugAgentLibNull/DebugAgentLibNull.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  GptLib|MdeModulePkg/Library/GptLib/GptLib.inf
  SafeIntLib|MdePkg/Library/BaseSafeIntLib/BaseSafeIntLib.inf
  SynchronizationLib|MdePkg/Library/BaseSynchronizationLib/BaseSynchronizationLib.inf
  CpuLib|MdePkg/Library/BaseCpuLib/BaseCpuLib.inf

  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  HobLib|ArmVirtPkg/Library/ArmVirtDxeHobLib/ArmVirtDxeHobLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLibDevicePathProtocol/UefiDevicePathLibDevicePathProtocol.inf
  DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
  DxeServicesLib|MdePkg/Library/DxeServicesLib/DxeServicesLib.inf
  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf
  UefiApplicationEntryPoint|MdePkg/Library/UefiApplicationEntryPoint/UefiApplicationEntryPoint.inf
  UefiRuntimeLib|MdePkg/Library/UefiRuntimeLib/UefiRuntimeLib.inf
  HiiLib|MdeModulePkg/Library/UefiHiiLib/UefiHiiLib.inf
  UefiHiiServicesLib|MdeModulePkg/Library/UefiHiiServicesLib/UefiHiiServicesLib.inf
  SortLib|MdeModulePkg/Library/UefiSortLib/UefiSortLib.inf
  FileHandleLib|MdePkg/Library/UefiFileHandleLib/UefiFileHandleLib.inf
  ShellCEntryLib|ShellPkg/Library/UefiShellCEntryLib/UefiShellCEntryLib.inf
  ShellLib|ShellPkg/Library/UefiShellLib/UefiShellLib.inf
  UefiUsbLib|MdePkg/Library/UefiUsbLib/UefiUsbLib.inf
  UefiScsiLib|MdePkg/Library/UefiScsiLib/UefiScsiLib.inf

  UefiBootManagerLib|MdeModulePkg/Library/UefiBootManagerLib/UefiBootManagerLib.inf
  PlatformBootManagerLib|ArmPkg/Library/PlatformBootManagerLib/PlatformBootManagerLib.inf
  BootLogoLib|MdeModulePkg/Library/BootLogoLib/BootLogoLib.inf
  BmpSupportLib|MdeModulePkg/Library/BaseBmpSupportLib/BaseBmpSupportLib.inf
  CapsuleLib|MdeModulePkg/Library/DxeCapsuleLibNull/DxeCapsuleLibNull.inf
  CustomizedDisplayLib|MdeModulePkg/Library/CustomizedDisplayLib/CustomizedDisplayLib.inf
  FileExplorerLib|MdeModulePkg/Library/FileExplorerLib/FileExplorerLib.inf
  FrameBufferBltLib|MdeModulePkg/Library/FrameBufferBltLib/FrameBufferBltLib.inf
  TpmMeasurementLib|MdeModulePkg/Library/TpmMeasurementLibNull/TpmMeasurementLibNull.inf
  SecurityManagementLib|MdeModulePkg/Library/DxeSecurityManagementLib/DxeSecurityManagementLib.inf
  AuthVariableLib|MdeModulePkg/Library/AuthVariableLibNull/AuthVariableLibNull.inf
  VarCheckLib|MdeModulePkg/Library/VarCheckLib/VarCheckLib.inf
  VariableFlashInfoLib|MdeModulePkg/Library/BaseVariableFlashInfoLib/BaseVariableFlashInfoLib.inf
  VariablePolicyLib|MdeModulePkg/Library/VariablePolicyLib/VariablePolicyLib.inf
  VariablePolicyHelperLib|MdeModulePkg/Library/VariablePolicyHelperLib/VariablePolicyHelperLib.inf

  # ARM architectural libraries
  ArmLib|MdePkg/Library/ArmLib/ArmBaseLib.inf
  ArmMmuLib|UefiCpuPkg/Library/ArmMmuLib/ArmMmuBaseLib.inf
  ArmSmcLib|MdePkg/Library/ArmSmcLib/ArmSmcLib.inf
  ArmHvcLib|ArmPkg/Library/ArmHvcLib/ArmHvcLib.inf
  ArmMonitorLib|ArmPkg/Library/ArmMonitorLib/ArmMonitorLib.inf
  ArmTrngLib|ArmPkg/Library/ArmTrngLib/ArmTrngLib.inf
  ArmGenericTimerCounterLib|ArmPkg/Library/ArmGenericTimerVirtCounterLib/ArmGenericTimerVirtCounterLib.inf
  TimerLib|ArmPkg/Library/ArmArchTimerLib/ArmArchTimerLib.inf
  CacheMaintenanceLib|ArmPkg/Library/ArmCacheMaintenanceLib/ArmCacheMaintenanceLib.inf
  CpuExceptionHandlerLib|UefiCpuPkg/Library/CpuExceptionHandlerLib/DxeCpuExceptionHandlerLib.inf
  ResetSystemLib|ArmPkg/Library/ArmPsciResetSystemLib/ArmPsciResetSystemLib.inf
!if $(PMIC_RTC) == TRUE
  RealTimeClockLib|Silicon/Google/TensorG2Pkg/Library/S2mpgRealTimeClockLib/S2mpgRealTimeClockLib.inf
!else
  RealTimeClockLib|EmbeddedPkg/Library/VirtualRealTimeClockLib/VirtualRealTimeClockLib.inf
!endif
  DtPlatformDtbLoaderLib|Platform/Google/Pixel7aPkg/Library/DtbFromHobLoaderLib/DtbFromHobLoaderLib.inf
  NvVarsFileLib|OvmfPkg/Library/NvVarsFileLib/NvVarsFileLib.inf
  SerializeVariablesLib|OvmfPkg/Library/SerializeVariablesLib/SerializeVariablesLib.inf

  #
  # Crypto (TLS for HTTPS boot) and the network stack libraries.
  #
  IntrinsicLib|CryptoPkg/Library/IntrinsicLib/IntrinsicLib.inf
!if $(NETWORK_TLS_ENABLE) == TRUE
  OpensslLib|CryptoPkg/Library/OpensslLib/OpensslLib.inf
!else
  OpensslLib|CryptoPkg/Library/OpensslLib/OpensslLibCrypto.inf
!endif
  BaseCryptLib|CryptoPkg/Library/BaseCryptLib/BaseCryptLib.inf
  TlsLib|CryptoPkg/Library/TlsLib/TlsLib.inf
!include NetworkPkg/NetworkLibs.dsc.inc
  TimeBaseLib|EmbeddedPkg/Library/TimeBaseLib/TimeBaseLib.inf
  RngLib|MdePkg/Library/BaseRngLibTimerLib/BaseRngLibTimerLib.inf

  # Platform libraries
!if $(QEMU_SIM) == TRUE
  FrameBufferFlushLib|Platform/Google/Pixel7aPkg/Library/FrameBufferFlushLib/FrameBufferFlushLibNull.inf
!else
  FrameBufferFlushLib|Platform/Google/Pixel7aPkg/Library/FrameBufferFlushLib/DeconFrameBufferFlushLib.inf
!endif

  #
  # Debug / console output
  #
!if $(DEBUG_OUTPUT) == FRAMEBUFFER
  SerialPortLib|Platform/Google/Pixel7aPkg/Library/FrameBufferSerialPortLib/FrameBufferSerialPortLib.inf
!elseif $(DEBUG_OUTPUT) == UART
  SerialPortLib|Silicon/Google/TensorG2Pkg/Library/ExynosUartSerialPortLib/ExynosUartSerialPortLib.inf
!elseif $(DEBUG_OUTPUT) == PL011
  SerialPortLib|ArmPlatformPkg/Library/PL011SerialPortLib/PL011SerialPortLib.inf
  PL011UartLib|ArmPlatformPkg/Library/PL011UartLib/PL011UartLib.inf
  PL011UartClockLib|ArmPlatformPkg/Library/PL011UartClockLib/PL011UartClockLib.inf
!else
  SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf
!endif

[LibraryClasses.common.SEC]
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  HobLib|EmbeddedPkg/Library/PrePiHobLib/PrePiHobLib.inf
  PrePiHobListPointerLib|ArmPlatformPkg/Library/PrePiHobListPointerLib/PrePiHobListPointerLib.inf
  PrePiLib|EmbeddedPkg/Library/PrePiLib/PrePiLib.inf
  MemoryAllocationLib|EmbeddedPkg/Library/PrePiMemoryAllocationLib/PrePiMemoryAllocationLib.inf
  ExtractGuidedSectionLib|EmbeddedPkg/Library/PrePiExtractGuidedSectionLib/PrePiExtractGuidedSectionLib.inf
  DebugAgentLib|ArmPkg/Library/DebugAgentSymbolsBaseLib/DebugAgentSymbolsBaseLib.inf

[LibraryClasses.common.DXE_CORE]
  HobLib|MdePkg/Library/DxeCoreHobLib/DxeCoreHobLib.inf
  MemoryAllocationLib|MdeModulePkg/Library/DxeCoreMemoryAllocationLib/DxeCoreMemoryAllocationLib.inf
  DxeCoreEntryPoint|MdePkg/Library/DxeCoreEntryPoint/DxeCoreEntryPoint.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf
  PerformanceLib|MdeModulePkg/Library/DxeCorePerformanceLib/DxeCorePerformanceLib.inf

[LibraryClasses.common.DXE_DRIVER]
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf
!if $(QEMU_SIM) == TRUE
  # QEMU: PSCI conduit (HVC at EL1, SMC at EL2) taken from the DT /psci node.
  ArmMonitorLib|ArmVirtPkg/Library/ArmVirtMonitorLib/ArmVirtMonitorLib.inf
!endif

[LibraryClasses.common.UEFI_DRIVER]
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  #
  # TlsDxe & co. get their entropy from EFI_RNG_PROTOCOL (RngDxe: RNDR or
  # SMCCC TRNG when the CPU/firmware provides one).
  #
  RngLib|MdePkg/Library/DxeRngLib/DxeRngLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf
  ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf

[LibraryClasses.common.UEFI_APPLICATION]
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  PerformanceLib|MdeModulePkg/Library/DxePerformanceLib/DxePerformanceLib.inf

[LibraryClasses.common.DXE_RUNTIME_DRIVER]
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  VariablePolicyLib|MdeModulePkg/Library/VariablePolicyLib/VariablePolicyLibRuntimeDxe.inf
  #
  # Runtime drivers must never touch the framebuffer (or a UART the OS may
  # own) after ExitBootServices(): no debug output from them.
  #
!if $(DEBUG_OUTPUT) != PL011
  SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf
!endif
!if $(QEMU_SIM) == TRUE
  ArmMonitorLib|ArmVirtPkg/Library/ArmVirtMonitorLib/ArmVirtMonitorLib.inf
!endif

[BuildOptions]
!include NetworkPkg/NetworkBuildOptions.dsc.inc
  GCC:RELEASE_*_*_CC_FLAGS  = -DMDEPKG_NDEBUG
  #
  # -fno-jump-tables: the PE/COFF self-relocation code in PrePi runs before
  # it is relocated and must be position independent.
  #
  GCC:*_*_*_CC_FLAGS        = -DDISABLE_NEW_DEPRECATED_INTERFACES -fno-jump-tables

[BuildOptions.common.EDKII.DXE_CORE,BuildOptions.common.EDKII.DXE_DRIVER,BuildOptions.common.EDKII.UEFI_DRIVER,BuildOptions.common.EDKII.UEFI_APPLICATION]
  GCC:*_GCC_*_DLINK_FLAGS = -z common-page-size=0x1000

[BuildOptions.common.EDKII.DXE_RUNTIME_DRIVER]
  GCC:*_GCC_*_DLINK_FLAGS = -z common-page-size=0x10000

################################################################################
#
# PCDs
#
################################################################################
[PcdsFeatureFlag.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdHiiOsRuntimeSupport|FALSE
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutGopSupport|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdTurnOffUsbLegacySupport|TRUE
  gEmbeddedTokenSpaceGuid.PcdPrePiProduceMemoryTypeInformationHob|TRUE

[PcdsFixedAtBuild.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVendor|L"EDK II"
  gEfiMdeModulePkgTokenSpaceGuid.PcdFirmwareVersionString|L"Pixel7a-0.1"

  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x10000
  # UEFI permanent memory (HOBs, stack, early DXE heap): 64 MB below 4 GB.
  gArmPlatformTokenSpaceGuid.PcdSystemMemoryUefiRegionSize|0x04000000
  gEmbeddedTokenSpaceGuid.PcdPrePiCpuIoSize|16

  gEfiMdePkgTokenSpaceGuid.PcdMaximumUnicodeStringLength|1000000
  gEfiMdePkgTokenSpaceGuid.PcdMaximumAsciiStringLength|1000000
  gEfiMdePkgTokenSpaceGuid.PcdMaximumLinkedListLength|0
  gEfiMdePkgTokenSpaceGuid.PcdSpinLockTimeout|10000000
  gEfiMdePkgTokenSpaceGuid.PcdUefiLibMaxPrintBufferSize|320
!if $(TARGET) == RELEASE
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x21
!else
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x2f
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|$(DEBUG_PRINT_ERROR_LEVEL)
!endif
  gEfiMdePkgTokenSpaceGuid.PcdReportStatusCodePropertyMask|3

  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiACPIReclaimMemory|0
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiACPIMemoryNVS|0
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiReservedMemoryType|0
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiRuntimeServicesData|300
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiRuntimeServicesCode|0x424
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiBootServicesCode|1000
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiBootServicesData|12000
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiLoaderCode|20
  gEmbeddedTokenSpaceGuid.PcdMemoryTypeEfiLoaderData|0

  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0x3
  gEfiMdeModulePkgTokenSpaceGuid.PcdDxeNxMemoryProtectionPolicy|0xC000000000007FD5
  gEfiMdeModulePkgTokenSpaceGuid.PcdCpuStackGuard|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdResetOnMemoryTypeInformationChange|FALSE

  # Variables live in RAM (no NV store yet).
  gEfiMdeModulePkgTokenSpaceGuid.PcdEmuVariableNvModeEnable|TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVariableSize|0x2000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxAuthVariableSize|0x2800
!if $(NETWORK_TLS_ENABLE) == TRUE
  #
  # Room for CA certificates (TlsCaCertificate) next to the boot options.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdVariableStoreSize|0x80000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVolatileVariableSize|0x40000
!else
  gEfiMdeModulePkgTokenSpaceGuid.PcdVariableStoreSize|0x10000
!endif

  #
  # DT / ACPI selection (EmbeddedPkg DtPlatformDxe) and ACPI tables
  # (Platform/Google/Pixel7aPkg/AcpiTables).
  #
!if $(PREFER_ACPI) == TRUE
  gEmbeddedTokenSpaceGuid.PcdDefaultDtPref|FALSE
!else
  gEmbeddedTokenSpaceGuid.PcdDefaultDtPref|TRUE
!endif
!if $(ENABLE_USB_DEVICE) == TRUE
  gPixel7aPkgTokenSpaceGuid.PcdUsbMassStorageBootOption|TRUE
!endif
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiExposedTableVersions|0x20
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiTableStorageFile|{ GUID("1F2DD166-88DC-4484-9347-83DC4E4A2FE0") }
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"EDK2  "
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x2041374C45584950
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x00000001
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultCreatorId|0x324B4445
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultCreatorRevision|0x00000001

!include NetworkPkg/NetworkFixedPcds.dsc.inc

  # The UEFI Shell is registered as a boot option, and as the default boot
  # option when nothing else is bootable (no other input device than the
  # volume keys on the phone).
  gArmTokenSpaceGuid.PcdUefiShellDefaultBootEnable|TRUE
  gEfiShellPkgTokenSpaceGuid.PcdShellFileOperationSize|0x20000
  # BootManagerMenuApp
  gEfiMdeModulePkgTokenSpaceGuid.PcdBootManagerMenuFile|{ 0xdc, 0x5b, 0xc2, 0xee, 0xf2, 0x67, 0x95, 0x4d, 0xb1, 0xd5, 0xf8, 0x1b, 0x20, 0x39, 0xd1, 0x1d }

  # TTYTERM terminal (required by ArmPkg PlatformBootManagerLib)
  gEfiMdePkgTokenSpaceGuid.PcdDefaultTerminalType|4
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultBaudRate|115200

  #
  # Generic timer: use CNTFRQ as programmed by firmware (24.576 MHz on
  # gs201). Architectural PPIs.
  #
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|29
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|30
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|27
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|26

!if $(QEMU_SIM) == TRUE
  #
  # QEMU virt machine (-M virt,gic-version=3).
  #
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x08000000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x080A0000
  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x09000000
  gArmPlatformTokenSpaceGuid.PL011UartClkInHz|24000000
  gPixel7aPkgTokenSpaceGuid.PcdPeripheralWindowBase|0x00000000
  gPixel7aPkgTokenSpaceGuid.PcdPeripheralWindowSize|0x40000000
  gPixel7aPkgTokenSpaceGuid.PcdDeconBase|0
!if $(QEMU_KEYS) == TRUE
  gPixel7aPkgTokenSpaceGuid.PcdVolumeUpGpioDataReg|0x7F000044
  gPixel7aPkgTokenSpaceGuid.PcdVolumeDownGpioDataReg|0x7F0000E4
!else
  gPixel7aPkgTokenSpaceGuid.PcdVolumeUpGpioDataReg|0
  gPixel7aPkgTokenSpaceGuid.PcdVolumeDownGpioDataReg|0
!endif
  gTensorG2PkgTokenSpaceGuid.PcdExynosWdtBase|0
  gTensorG2PkgTokenSpaceGuid.PcdExynosWdtCl1Base|0
  gTensorG2PkgTokenSpaceGuid.PcdExynosPmuBase|0
  gPixel7aPkgTokenSpaceGuid.PcdEarlyDwc3QuiesceBase|0
  gPixel7aPkgTokenSpaceGuid.PcdPowerKeyEnable|FALSE
!if $(QEMU_FB) == TRUE
  gPixel7aPkgTokenSpaceGuid.PcdFrameBufferEnable|TRUE
  gPixel7aPkgTokenSpaceGuid.PcdFrameBufferBase|0x7E000000
!else
  gPixel7aPkgTokenSpaceGuid.PcdFrameBufferEnable|FALSE
!endif
!else
  #
  # Google Tensor G2 (gs201): GICv3, 8 redistributor frames (stride 0x20000).
  #
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x10400000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x10440000
  # PSCI 1.0 via SMC (also when entered at EL2).
  gArmTokenSpaceGuid.PcdMonitorConduitHvc|FALSE
!endif

[PcdsPatchableInModule.common]
  # Updated by PrePi to the actual load address of the image.
  gArmTokenSpaceGuid.PcdFdBaseAddress|0x0
  gArmTokenSpaceGuid.PcdFvBaseAddress|0x0

[PcdsDynamicDefault.common]
  gEfiMdePkgTokenSpaceGuid.PcdPlatformBootTimeOut|5
  # 0 = use the (single) native GOP mode / the largest text mode.
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutRow|0
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutColumn|0

  gEfiMdeModulePkgTokenSpaceGuid.PcdSmbiosVersion|0x0307
  gEfiMdeModulePkgTokenSpaceGuid.PcdSmbiosDocRev|0x0

!include NetworkPkg/NetworkDynamicPcds.dsc.inc

################################################################################
#
# Components
#
################################################################################
[Components.common]
  #
  # SEC / PrePi
  #
  Platform/Google/Pixel7aPkg/PrePi/Pixel7aPrePi.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
  }

  #
  # DXE core and architectural protocols
  #
  MdeModulePkg/Core/Dxe/DxeMain.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DxeCrc32GuidedSectionExtractLib/DxeCrc32GuidedSectionExtractLib.inf
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  }
  MdeModulePkg/Universal/PCD/Dxe/Pcd.inf {
    <LibraryClasses>
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  ArmPkg/Drivers/TimerDxe/TimerDxe.inf
  ArmPkg/Drivers/ArmPsciMpServicesDxe/ArmPsciMpServicesDxe.inf
  MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
  MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  MdeModulePkg/Universal/MonotonicCounterRuntimeDxe/MonotonicCounterRuntimeDxe.inf
  MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  MdeModulePkg/Universal/Metronome/Metronome.inf
  MdeModulePkg/Universal/TimestampDxe/TimestampDxe.inf
  EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/VarCheckUefiLib/VarCheckUefiLib.inf
  }
  MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf

  #
  # Platform
  #
  EmbeddedPkg/Drivers/FdtClientDxe/FdtClientDxe.inf
  Platform/Google/Pixel7aPkg/Drivers/Pixel7aPlatformDxe/Pixel7aPlatformDxe.inf

  #
  # DT or ACPI (user choice in Device Manager, default from PREFER_ACPI).
  # DtPlatformDxe installs the DTB configuration table itself when DT is
  # selected, or gEdkiiPlatformHasAcpiGuid, which releases AcpiTableDxe, when
  # ACPI is selected.
  #
  EmbeddedPkg/Drivers/DtPlatformDxe/DtPlatformDxe.inf
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf {
    <LibraryClasses>
      NULL|EmbeddedPkg/Library/PlatformHasAcpiLib/PlatformHasAcpiLib.inf
  }
  MdeModulePkg/Universal/Acpi/AcpiPlatformDxe/AcpiPlatformDxe.inf
  Platform/Google/Pixel7aPkg/AcpiTables/AcpiTables.inf
  Platform/Google/Pixel7aPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf
  Platform/Google/Pixel7aPkg/Drivers/VolumeKeyDxe/VolumeKeyDxe.inf
  MdeModulePkg/Universal/SmbiosDxe/SmbiosDxe.inf
  #
  # EFI_RNG_PROTOCOL only if a real entropy source is detected at runtime:
  # SMCCC TRNG (ArmTrngLib) or FEAT_RNG (RNDR, BaseRngLib). Otherwise the
  # driver does not install the protocol.
  #
  SecurityPkg/RandomNumberGenerator/RngDxe/RngDxe.inf {
    <LibraryClasses>
      RngLib|MdePkg/Library/BaseRngLib/BaseRngLib.inf
  }
  Platform/Google/Pixel7aPkg/Drivers/Pixel7aSmbiosDxe/Pixel7aSmbiosDxe.inf

  #
  # Console
  #
  MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf
  MdeModulePkg/Universal/Console/TerminalDxe/TerminalDxe.inf
  MdeModulePkg/Universal/SerialDxe/SerialDxe.inf {
    <LibraryClasses>
!if $(DEBUG_OUTPUT) == FRAMEBUFFER || $(DEBUG_OUTPUT) == NONE
      # The framebuffer debug console is output-only and would fight with
      # GraphicsConsole: no serial terminal in this configuration.
      SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf
!endif
  }

  #
  # Storage
  #
  MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf
  FatPkg/EnhancedFatDxe/Fat.inf
!if $(ENABLE_UFS) == TRUE || $(ENABLE_USB_HOST) == TRUE
  MdeModulePkg/Bus/Pci/NonDiscoverablePciDeviceDxe/NonDiscoverablePciDeviceDxe.inf
!endif
!if $(ENABLE_USB_HOST) == TRUE
  MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf
  MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  MdeModulePkg/Bus/Usb/UsbMouseAbsolutePointerDxe/UsbMouseAbsolutePointerDxe.inf
  MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf
!if $(NETWORK_ENABLE) == TRUE
  MdeModulePkg/Bus/Usb/UsbNetwork/NetworkCommon/NetworkCommon.inf
  MdeModulePkg/Bus/Usb/UsbNetwork/UsbCdcEcm/UsbCdcEcm.inf
  MdeModulePkg/Bus/Usb/UsbNetwork/UsbCdcNcm/UsbCdcNcm.inf
  MdeModulePkg/Bus/Usb/UsbNetwork/UsbRndis/UsbRndis.inf
!endif
!endif
!if $(ENABLE_UFS) == TRUE
  MdeModulePkg/Bus/Pci/UfsPciHcDxe/UfsPciHcDxe.inf
  MdeModulePkg/Bus/Ufs/UfsPassThruDxe/UfsPassThruDxe.inf
  MdeModulePkg/Bus/Scsi/ScsiBusDxe/ScsiBusDxe.inf
  MdeModulePkg/Bus/Scsi/ScsiDiskDxe/ScsiDiskDxe.inf
!endif

  #
  # BDS
  #
  MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf {
    <LibraryClasses>
      DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
  MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  MdeModulePkg/Universal/DisplayEngineDxe/DisplayEngineDxe.inf
  MdeModulePkg/Universal/SetupBrowserDxe/SetupBrowserDxe.inf
  MdeModulePkg/Universal/DriverHealthManagerDxe/DriverHealthManagerDxe.inf
  MdeModulePkg/Universal/BdsDxe/BdsDxe.inf
  MdeModulePkg/Application/UiApp/UiApp.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/DeviceManagerUiLib/DeviceManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootManagerUiLib/BootManagerUiLib.inf
      NULL|MdeModulePkg/Library/BootMaintenanceManagerUiLib/BootMaintenanceManagerUiLib.inf
  }
  MdeModulePkg/Application/BootManagerMenuApp/BootManagerMenuApp.inf
  MdeModulePkg/Logo/LogoDxe.inf

  #
  # UEFI Shell
  #
  ShellPkg/Application/Shell/Shell.inf {
    <LibraryClasses>
      ShellCommandLib|ShellPkg/Library/UefiShellCommandLib/UefiShellCommandLib.inf
      NULL|ShellPkg/Library/UefiShellLevel2CommandsLib/UefiShellLevel2CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellLevel1CommandsLib/UefiShellLevel1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellLevel3CommandsLib/UefiShellLevel3CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellDriver1CommandsLib/UefiShellDriver1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellDebug1CommandsLib/UefiShellDebug1CommandsLib.inf
      NULL|ShellPkg/Library/UefiShellInstall1CommandsLib/UefiShellInstall1CommandsLib.inf
      HandleParsingLib|ShellPkg/Library/UefiHandleParsingLib/UefiHandleParsingLib.inf
      PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
      BcfgCommandLib|ShellPkg/Library/UefiShellBcfgCommandLib/UefiShellBcfgCommandLib.inf
    <PcdsFixedAtBuild>
      gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0xFF
      gEfiShellPkgTokenSpaceGuid.PcdShellLibAutoInitialize|FALSE
      gEfiMdePkgTokenSpaceGuid.PcdUefiLibMaxPrintBufferSize|8000
  }

################################################################################
#
# Silicon (Google Tensor G2): may add [LibraryClasses] and [Components.AARCH64]
#
################################################################################

!if $(ENABLE_USB_DEVICE) == TRUE
  #
  # USB device mode: expose the UFS LUNs to a PC as USB mass storage.
  #
  Platform/Google/Pixel7aPkg/Application/UsbMassStorageApp/UsbMassStorageApp.inf
!endif

  #
  # Network stack (guarded by NETWORK_ENABLE inside).
  #
!include NetworkPkg/NetworkComponents.dsc.inc

!include Silicon/Google/TensorG2Pkg/TensorG2.dsc.inc
