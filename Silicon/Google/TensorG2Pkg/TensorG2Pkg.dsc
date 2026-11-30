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
  # USB drivers are listed directly in [Components] below (both modes, for
  # CI); the include file must not add them a second time.
  DEFINE ENABLE_USB_HOST         = FALSE
  DEFINE ENABLE_USB_DEVICE       = FALSE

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

  # ACPM PMIC access (ExynosAcpmLib and its users).
  ArmGenericTimerCounterLib|ArmPkg/Library/ArmGenericTimerVirtCounterLib/ArmGenericTimerVirtCounterLib.inf
  ArmLib|MdePkg/Library/ArmLib/ArmBaseLib.inf
  ExynosAcpmLib|Silicon/Google/TensorG2Pkg/Library/ExynosAcpmLib/ExynosAcpmLib.inf
  ExynosHsI2cLib|Silicon/Google/TensorG2Pkg/Library/ExynosHsI2cLib/ExynosHsI2cLib.inf
  S2mpgPowerKeyLib|Silicon/Google/TensorG2Pkg/Library/S2mpgPowerKeyLib/S2mpgPowerKeyLib.inf
  TimeBaseLib|EmbeddedPkg/Library/TimeBaseLib/TimeBaseLib.inf
  TimerLib|ArmPkg/Library/ArmArchTimerLib/ArmArchTimerLib.inf
  UefiRuntimeLib|MdePkg/Library/UefiRuntimeLib/UefiRuntimeLib.inf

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
  Silicon/Google/TensorG2Pkg/Library/Dwc3QuiesceLib/Dwc3QuiesceLib.inf

  #
  # ACPM (APM firmware IPC) PMIC access, S2MPG12 power key and RTC. The RTC
  # library is checked by linking it into the generic RTC runtime driver.
  #
  Silicon/Google/TensorG2Pkg/Library/ExynosAcpmLib/ExynosAcpmLib.inf
  Silicon/Google/TensorG2Pkg/Library/S2mpgPowerKeyLib/S2mpgPowerKeyLib.inf
  EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf {
    <LibraryClasses>
      RealTimeClockLib|Silicon/Google/TensorG2Pkg/Library/S2mpgRealTimeClockLib/S2mpgRealTimeClockLib.inf
  }

  #
  # EXPERIMENTAL USB host bring-up (platforms include it under
  # ENABLE_USB_HOST; always built here for CI).
  #
  Silicon/Google/TensorG2Pkg/Drivers/TensorG2UsbDxe/TensorG2UsbDxe.inf {
    <LibraryClasses>
      NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  }

  #
  # EXPERIMENTAL DWC3 device mode (EFI_USBFN_IO_PROTOCOL); mutually
  # exclusive with TensorG2UsbDxe in a platform build.
  #
  Silicon/Google/TensorG2Pkg/Drivers/Dwc3UsbDeviceDxe/Dwc3UsbDeviceDxe.inf {
    <LibraryClasses>
      DmaLib|EmbeddedPkg/Library/NonCoherentDmaLib/NonCoherentDmaLib.inf
      DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
      FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
      HobLib|MdePkg/Library/DxeHobLib/DxeHobLib.inf
  }

  #
  # EXPERIMENTAL USB-C VBUS source (OTG) for Pixel 7a: HSI2C master library
  # and the MAX77759 TCPC/charger + external boost driver.
  #
  Silicon/Google/TensorG2Pkg/Library/ExynosHsI2cLib/ExynosHsI2cLib.inf
  Silicon/Google/TensorG2Pkg/Drivers/UsbVbusDxe/UsbVbusDxe.inf
