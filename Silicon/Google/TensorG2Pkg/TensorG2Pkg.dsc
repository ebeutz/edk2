## @file
#  Standalone build of all Google Tensor G2 (gs201) silicon modules (CI / build
#  check only; this is not a bootable platform).
#
#  build -a AARCH64 -t GCC -p Silicon/Google/TensorG2Pkg/TensorG2Pkg.dsc
#
#  Copyright (c) 2026, The EDK II contributors. All rights reserved.
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

[Defines]
  PLATFORM_NAME                  = TensorG2Pkg
  PLATFORM_GUID                  = 5D2BA2C8-5131-4EE8-9049-6AC2B9C24930
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x0001001C
  OUTPUT_DIRECTORY               = Build/TensorG2Pkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE|NOOPT
  SKUID_IDENTIFIER               = DEFAULT

  #
  # The standalone build always covers the (experimental) UFS modules.
  #
  DEFINE ENABLE_UFS              = TRUE

!include MdePkg/MdeLibs.dsc.inc

[LibraryClasses.common]
  BaseLib|MdePkg/Library/BaseLib/BaseLib.inf
  BaseMemoryLib|MdePkg/Library/BaseMemoryLib/BaseMemoryLib.inf
  DebugLib|MdePkg/Library/BaseDebugLibSerialPort/BaseDebugLibSerialPort.inf
  DebugPrintErrorLevelLib|MdePkg/Library/BaseDebugPrintErrorLevelLib/BaseDebugPrintErrorLevelLib.inf
  DevicePathLib|MdePkg/Library/UefiDevicePathLib/UefiDevicePathLib.inf
  IoLib|MdePkg/Library/BaseIoLibIntrinsic/BaseIoLibIntrinsic.inf
  MemoryAllocationLib|MdePkg/Library/UefiMemoryAllocationLib/UefiMemoryAllocationLib.inf
  PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  PrintLib|MdePkg/Library/BasePrintLib/BasePrintLib.inf
  UefiBootServicesTableLib|MdePkg/Library/UefiBootServicesTableLib/UefiBootServicesTableLib.inf
  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf
  UefiLib|MdePkg/Library/UefiLib/UefiLib.inf
  UefiRuntimeServicesTableLib|MdePkg/Library/UefiRuntimeServicesTableLib/UefiRuntimeServicesTableLib.inf

  SerialPortLib|Silicon/Google/TensorG2Pkg/Library/ExynosUartSerialPortLib/ExynosUartSerialPortLib.inf

!include Silicon/Google/TensorG2Pkg/TensorG2.dsc.inc

[PcdsFixedAtBuild]
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x2F
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x8000004F

[BuildOptions]
  RELEASE_*_*_CC_FLAGS = -DMDEPKG_NDEBUG

[Components.AARCH64]
  #
  # Libraries (built standalone so that CI catches errors in them; the
  # drivers come from TensorG2.dsc.inc above).
  #
  Silicon/Google/TensorG2Pkg/Library/ExynosUartSerialPortLib/ExynosUartSerialPortLib.inf
  Silicon/Google/TensorG2Pkg/Library/ExynosWdtLib/ExynosWdtLib.inf
