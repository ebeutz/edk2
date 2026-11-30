## @file
#  Google Tensor G2 (gs201) silicon components, included by platform DSCs.
#  Provides: [LibraryClasses] and [Components.AARCH64] for TensorG2Pkg modules.
#  NOTE: SerialPortLib is NOT set here; the platform DSC chooses it, e.g.
#    SerialPortLib|Silicon/Google/TensorG2Pkg/Library/ExynosUartSerialPortLib/ExynosUartSerialPortLib.inf
#
#  Expects the includer to define ENABLE_UFS, ENABLE_USB_HOST and
#  ENABLE_USB_DEVICE (TRUE/FALSE) before the include. USB host and device
#  mode are mutually exclusive (both take over the same DWC3 controller).
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[LibraryClasses.common]
  ExynosWdtLib|Silicon/Google/TensorG2Pkg/Library/ExynosWdtLib/ExynosWdtLib.inf
  ExynosHsI2cLib|Silicon/Google/TensorG2Pkg/Library/ExynosHsI2cLib/ExynosHsI2cLib.inf
  Dwc3QuiesceLib|Silicon/Google/TensorG2Pkg/Library/Dwc3QuiesceLib/Dwc3QuiesceLib.inf
  ExynosAcpmLib|Silicon/Google/TensorG2Pkg/Library/ExynosAcpmLib/ExynosAcpmLib.inf
  S2mpgPowerKeyLib|Silicon/Google/TensorG2Pkg/Library/S2mpgPowerKeyLib/S2mpgPowerKeyLib.inf

!if $(ENABLE_UFS) == TRUE
[PcdsFeatureFlag]
  gTensorG2PkgTokenSpaceGuid.PcdEnableUfs|TRUE
!endif

[Components.AARCH64]
  #
  # Early DXE: applies PcdExynosWdtPolicy (default: disable both watchdogs).
  #
  Silicon/Google/TensorG2Pkg/Drivers/ExynosWatchdogDxe/ExynosWatchdogDxe.inf

!if $(ENABLE_UFS) == TRUE
  #
  # EXPERIMENTAL: registers the UFS HCI as a non-discoverable UFS device and
  # installs EDKII_UFS_HC_PLATFORM_PROTOCOL. The platform adds the generic
  # NonDiscoverablePciDeviceDxe / UfsPciHcDxe / UfsPassThruDxe / ScsiBus /
  # ScsiDisk drivers.
  #
  Silicon/Google/TensorG2Pkg/Drivers/TensorG2UfsDxe/TensorG2UfsDxe.inf {
    <LibraryClasses>
      NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  }
!endif

!if $(ENABLE_USB_HOST) == TRUE && $(ENABLE_USB_DEVICE) == TRUE
  !error "ENABLE_USB_HOST and ENABLE_USB_DEVICE are mutually exclusive"
!endif

!if $(ENABLE_USB_HOST) == TRUE
  #
  # EXPERIMENTAL: switches the DWC3 into host mode and registers its xHCI as
  # a non-discoverable device. The platform adds NonDiscoverablePciDeviceDxe,
  # XhciDxe, UsbBusDxe and the USB class drivers.
  #
  Silicon/Google/TensorG2Pkg/Drivers/TensorG2UsbDxe/TensorG2UsbDxe.inf {
    <LibraryClasses>
      NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  }
  #
  # EXPERIMENTAL: sources 5 V VBUS on the USB-C port (MAX77759 TCPC + the
  # external OTG boost) over HSI2C so bus-powered devices work in host mode.
  #
  Silicon/Google/TensorG2Pkg/Drivers/UsbVbusDxe/UsbVbusDxe.inf
!endif

!if $(ENABLE_USB_DEVICE) == TRUE
  #
  # EXPERIMENTAL: DWC3 peripheral mode producing EFI_USBFN_IO_PROTOCOL (USB
  # function I/O) for a device-side class application such as USB mass
  # storage. Needs a HobLib for DXE drivers from the platform.
  #
  Silicon/Google/TensorG2Pkg/Drivers/Dwc3UsbDeviceDxe/Dwc3UsbDeviceDxe.inf {
    <LibraryClasses>
      DmaLib|EmbeddedPkg/Library/NonCoherentDmaLib/NonCoherentDmaLib.inf
      DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
      FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  }
!endif
