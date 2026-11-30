## @file
#  Google Tensor G2 (gs201) silicon components, included by platform DSCs.
#  Provides: [LibraryClasses] and [Components.AARCH64] for TensorG2Pkg modules.
#  NOTE: SerialPortLib is NOT set here; the platform DSC chooses it, e.g.
#    SerialPortLib|Silicon/Google/TensorG2Pkg/Library/ExynosUartSerialPortLib/ExynosUartSerialPortLib.inf
#
#  Expects the includer to define ENABLE_UFS (TRUE/FALSE) before the include.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[LibraryClasses.common]
  ExynosWdtLib|Silicon/Google/TensorG2Pkg/Library/ExynosWdtLib/ExynosWdtLib.inf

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
