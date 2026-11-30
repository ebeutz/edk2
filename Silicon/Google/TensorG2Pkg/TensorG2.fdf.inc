## @file
#  Google Tensor G2 (gs201) DXE drivers, included inside the platform's
#  FVMAIN [FV] section.
#
#  ExynosWatchdogDxe has a TRUE depex; for it to run as early as possible the
#  platform may additionally list it in an APRIORI DXE block, or call
#  ExynosWdtDisableAll() (ExynosWdtLib) from PrePi.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

  INF Silicon/Google/TensorG2Pkg/Drivers/ExynosWatchdogDxe/ExynosWatchdogDxe.inf

!if $(ENABLE_UFS) == TRUE
  INF Silicon/Google/TensorG2Pkg/Drivers/TensorG2UfsDxe/TensorG2UfsDxe.inf
!endif

!if $(ENABLE_USB_HOST) == TRUE
  INF Silicon/Google/TensorG2Pkg/Drivers/TensorG2UsbDxe/TensorG2UsbDxe.inf
  INF Silicon/Google/TensorG2Pkg/Drivers/UsbVbusDxe/UsbVbusDxe.inf
!endif

!if $(ENABLE_USB_DEVICE) == TRUE
  #
  # Produces EFI_USBFN_IO_PROTOCOL; consumers locate it when they start.
  #
  INF Silicon/Google/TensorG2Pkg/Drivers/Dwc3UsbDeviceDxe/Dwc3UsbDeviceDxe.inf
!endif
