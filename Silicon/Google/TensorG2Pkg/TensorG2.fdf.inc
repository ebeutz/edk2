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
