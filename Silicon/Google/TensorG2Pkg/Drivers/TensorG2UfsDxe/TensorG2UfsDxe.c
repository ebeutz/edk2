/** @file
  EXPERIMENTAL Google Tensor G2 (gs201) UFS glue for the generic EDK II UFS
  stack. Nothing in this file has run on real hardware.

  Strategy (see README.md for the reasoning and sources):
  - A cold initialization of the Exynos UFS block needs CMU clocks, the PHY
    isolation release (PMU, EL3-only), the Samsung "UFS CAL" PHY/UniPro
    tables and a power mode change to HS-G4. None of that is implemented.
    Instead, by default (PcdUfsReuseBootloaderLink) the controller is only
    exposed when ABL left the UniPro link up, and UfsPassThruDxe is told to
    skip HCE re-enable and DME_LINKSTARTUP (EDKII_UFS_HC_PLATFORM_PROTOCOL
    version 3 SkipHceReenable / SkipLinkStartup).
  - gs201's HCI has the "fixed-prdt-req_list-ocs" property in the downstream
    device tree, i.e. it does NOT need UFSHCD_QUIRK_PRDT_BYTE_GRAN,
    UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR, UFSHCD_QUIRK_BROKEN_OCS_FATAL_ERROR or
    UFSHCI_QUIRK_SKIP_RESET_INTR_AGGR (unlike gs101), so UfsPassThruDxe's
    standard UTRD/PRDT layout should be accepted.
  - The Exynos HCI_UTRL_NEXUS_TYPE register must say, per slot, whether the
    request is a SCSI command.
    * If MdeModulePkg provides EDKII_UFS_HC_PLATFORM_PROTOCOL version 4
      (detected at compile time through EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK,
      see README.md for the proposed patch), the driver opts in to the
      EdkiiUfsHcPreTransfer callback and sets Quirks / MaxDataLenPerPrd /
      PrdtEntrySize from PCDs (default: 4 KiB PRDT entries, like Linux).
    * Otherwise (stock version 3 header) it falls back to wrapping the
      Write() member of the UFS host controller protocol instance it is
      handed in the PreHce callback, and fixes the NEXUS bit up just before
      the doorbell (UTRLDBR) write. PRDT entries then stay at the generic
      256 KiB maximum.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/UfsHci.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#include <ExynosUfs.h>

#ifdef EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK
#define TENSOR_G2_UFS_PLATFORM_V4  1
#else
#define TENSOR_G2_UFS_PLATFORM_V4  0
#endif

//
// UFSHCI HCS bits not (all) defined in IndustryStandard/UfsHci.h.
//
#define UFSHCI_HCS_DP        BIT0
#define UFSHCI_HCS_UTRLRDY   BIT1
#define UFSHCI_HCS_UTMRLRDY  BIT2
#define UFSHCI_HCS_UCRDY     BIT3
#define UFSHCI_HCS_LINK_UP   (UFSHCI_HCS_DP | UFSHCI_HCS_UTRLRDY | UFSHCI_HCS_UTMRLRDY | UFSHCI_HCS_UCRDY)

STATIC UINTN                         mHciBase;
STATIC UINTN                         mVsBase;
STATIC EFI_HANDLE                    mUfsHandle;
STATIC BOOLEAN                       mReuseLink;
#if !TENSOR_G2_UFS_PLATFORM_V4
STATIC EDKII_UFS_HC_MMIO_READ_WRITE  mOriginalWrite;
#endif

STATIC
EFI_STATUS
EFIAPI
TensorG2UfsOverrideHcInfo (
  IN     EFI_HANDLE         ControllerHandle,
  IN OUT EDKII_UFS_HC_INFO  *HcInfo
  );

STATIC
EFI_STATUS
EFIAPI
TensorG2UfsCallback (
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  );

STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL  mUfsHcPlatform = {
  EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION,
  TensorG2UfsOverrideHcInfo,
  TensorG2UfsCallback,
  EdkiiUfsCardRefClkFreqObsolete,   // do not touch bRefClkFreq
  FALSE,                            // SkipHceReenable (set at entry)
  FALSE                             // SkipLinkStartup (set at entry)
};

/**
  Dump the standard and the most relevant vendor HCI registers.
**/
STATIC
VOID
DumpHci (
  IN CONST CHAR8  *When
  )
{
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Ufs %a: CAP=0x%08x VER=0x%08x HCS=0x%08x HCE=0x%08x IS=0x%08x IE=0x%08x\n",
    When,
    MmioRead32 (mHciBase + UFS_HC_CAP_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_VER_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_STATUS_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_ENABLE_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_IS_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_IE_OFFSET)
    ));
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Ufs %a: UTRLBA=0x%08x%08x UTRLDBR=0x%08x UTRLRSR=0x%x UTMRLDBR=0x%08x UTMRLRSR=0x%x\n",
    When,
    MmioRead32 (mHciBase + UFS_HC_UTRLBAU_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_UTRLBA_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_UTRLDBR_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_UTRLRSR_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_UTMRLDBR_OFFSET),
    MmioRead32 (mHciBase + UFS_HC_UTMRLRSR_OFFSET)
    ));

  if (mVsBase != 0) {
    DEBUG ((
      DEBUG_INFO,
      "TensorG2Ufs %a: VS TXPRDT=0x%08x RXPRDT=0x%08x UTRL_NEXUS=0x%08x UTMRL_NEXUS=0x%08x "
      "SW_RST=0x%x GPIO_OUT=0x%x CLKSTOP=0x%08x FORCE_HCS=0x%08x\n",
      When,
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_TXPRDT_ENTRY_SIZE),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_RXPRDT_ENTRY_SIZE),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_UTRL_NEXUS_TYPE),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_UTMRL_NEXUS_TYPE),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_SW_RST),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_GPIO_OUT),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_CLKSTOP_CTRL),
      MmioRead32 (mVsBase + EXYNOS_UFS_HCI_FORCE_HCS)
      ));
  }
}

/**
  Return TRUE if the bootloader left the controller enabled with a live link.
**/
STATIC
BOOLEAN
IsLinkUp (
  VOID
  )
{
  return ((MmioRead32 (mHciBase + UFS_HC_ENABLE_OFFSET) & UFS_HC_HCE_EN) != 0) &&
         ((MmioRead32 (mHciBase + UFS_HC_STATUS_OFFSET) & UFSHCI_HCS_LINK_UP) == UFSHCI_HCS_LINK_UP);
}

/**
  Set or clear the Exynos NEXUS type bit of one slot: 1 for a SCSI COMMAND
  UPIU, 0 for NOP OUT / QUERY REQUEST (exynos_ufs_specify_nexus_t_xfer_req()
  in Linux).

  @param[in] Slot             Transfer Request List slot.
  @param[in] TransactionType  UPIU transaction code of the request.
**/
STATIC
VOID
SetNexusType (
  IN UINT32  Slot,
  IN UINT8   TransactionType
  )
{
  UINT32  Nexus;

  if ((mVsBase == 0) || (Slot >= 32)) {
    return;
  }

  Nexus = MmioRead32 (mVsBase + EXYNOS_UFS_HCI_UTRL_NEXUS_TYPE);
  if (TransactionType == UFS_UPIU_TRANS_COMMAND) {
    Nexus |= BIT0 << Slot;
  } else {
    Nexus &= ~(BIT0 << Slot);
  }

  MmioWrite32 (mVsBase + EXYNOS_UFS_HCI_UTRL_NEXUS_TYPE, Nexus);
}

#if !TENSOR_G2_UFS_PLATFORM_V4

/**
  Set or clear the Exynos NEXUS type bit of every slot rung in Doorbell,
  based on the UPIU transaction type found in that slot's UTP command
  descriptor (SCSI COMMAND -> 1, NOP OUT / QUERY REQUEST -> 0), like
  exynos_ufs_specify_nexus_t_xfer_req() in Linux.

  Assumes DMA addresses equal CPU addresses (true for NonDiscoverable
  devices on this platform: identity-mapped, no IOMMU translation in UEFI).
**/
STATIC
VOID
FixupNexusType (
  IN UINT32  Doorbell
  )
{
  UINT64           UtrlBase;
  volatile UTP_TRD *Trd;
  UINT64           Ucd;
  UINT32           Slot;

  UtrlBase = LShiftU64 (MmioRead32 (mHciBase + UFS_HC_UTRLBAU_OFFSET), 32) |
             (MmioRead32 (mHciBase + UFS_HC_UTRLBA_OFFSET) & ~(UINT32)0x3FF);
  if (UtrlBase == 0) {
    return;
  }

  for (Slot = 0; Slot < 32; Slot++) {
    if ((Doorbell & (BIT0 << Slot)) == 0) {
      continue;
    }

    Trd = (volatile UTP_TRD *)(UINTN)(UtrlBase + Slot * sizeof (UTP_TRD));
    Ucd = LShiftU64 (Trd->UcdBaU, 32) | LShiftU64 (Trd->UcdBa, 7);
    SetNexusType (Slot, *(volatile UINT8 *)(UINTN)Ucd & 0x3F);
  }
}

/**
  Wrapper around EDKII_UFS_HOST_CONTROLLER_PROTOCOL.Write() that applies
  FixupNexusType() before UTRLDBR is written.
**/
STATIC
EFI_STATUS
EFIAPI
TensorG2UfsHcWrite (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL        *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH  Width,
  IN     UINT64                                    Offset,
  IN     UINTN                                     Count,
  IN OUT VOID                                      *Buffer
  )
{
  if ((Offset == UFS_HC_UTRLDBR_OFFSET) && (Width == EfiUfsHcWidthUint32) &&
      (Count == 1) && (Buffer != NULL))
  {
    FixupNexusType (*(UINT32 *)Buffer);
  }

  return mOriginalWrite (This, Width, Offset, Count, Buffer);
}

#endif // !TENSOR_G2_UFS_PLATFORM_V4

/**
  Stop the request lists left running by the bootloader so that
  UfsPassThruDxe can program its own list base addresses, and quiesce
  interrupts. Only used when the bootloader's link is reused.
**/
STATIC
VOID
QuiesceBootloaderState (
  VOID
  )
{
  UINT32  Doorbell;
  UINT8   PrdtLog2;

  Doorbell = MmioRead32 (mHciBase + UFS_HC_UTRLDBR_OFFSET);
  if (Doorbell != 0) {
    DEBUG ((DEBUG_WARN, "TensorG2Ufs: bootloader left UTRLDBR=0x%x outstanding, clearing\n", Doorbell));
    //
    // Standard UFSHCI semantics: write 0 to clear a slot. gs201 is believed
    // not to need UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR (inverted semantics).
    //
    MmioWrite32 (mHciBase + UFS_HC_UTRLCLR_OFFSET, ~Doorbell);
  }

  Doorbell = MmioRead32 (mHciBase + UFS_HC_UTMRLDBR_OFFSET);
  if (Doorbell != 0) {
    MmioWrite32 (mHciBase + UFS_HC_UTMRLCLR_OFFSET, ~Doorbell);
  }

  MmioWrite32 (mHciBase + UFS_HC_UTRLRSR_OFFSET, 0);
  MmioWrite32 (mHciBase + UFS_HC_UTMRLRSR_OFFSET, 0);

  MmioWrite32 (mHciBase + UFS_HC_IE_OFFSET, 0);
  MmioWrite32 (mHciBase + UFS_HC_IS_OFFSET, MmioRead32 (mHciBase + UFS_HC_IS_OFFSET));

  if (mVsBase != 0) {
    //
    // Downstream exynos_ufs_config_host() defaults: every slot is a SCSI
    // nexus until told otherwise.
    //
    MmioWrite32 (mVsBase + EXYNOS_UFS_HCI_UTRL_NEXUS_TYPE, MAX_UINT32);
    MmioWrite32 (mVsBase + EXYNOS_UFS_HCI_UTMRL_NEXUS_TYPE, MAX_UINT32);

    PrdtLog2 = PcdGet8 (PcdUfsPrdtEntrySizeLog2);
    if (PrdtLog2 != 0) {
      DEBUG ((DEBUG_WARN, "TensorG2Ufs: EXPERIMENTAL PRDT entry size 2^%u\n", PrdtLog2));
      MmioWrite32 (
        mVsBase + EXYNOS_UFS_HCI_TXPRDT_ENTRY_SIZE,
        (MmioRead32 (mVsBase + EXYNOS_UFS_HCI_TXPRDT_ENTRY_SIZE) & ~(UINT32)EXYNOS_UFS_PRDT_SIZE_MASK) |
        (PrdtLog2 & EXYNOS_UFS_PRDT_SIZE_MASK)
        );
      MmioWrite32 (
        mVsBase + EXYNOS_UFS_HCI_RXPRDT_ENTRY_SIZE,
        (MmioRead32 (mVsBase + EXYNOS_UFS_HCI_RXPRDT_ENTRY_SIZE) & ~(UINT32)EXYNOS_UFS_PRDT_SIZE_MASK) |
        (PrdtLog2 & EXYNOS_UFS_PRDT_SIZE_MASK)
        );
    }
  }
}

/**
  EDKII_UFS_HC_PLATFORM_PROTOCOL.OverrideHcInfo(): log only.
**/
STATIC
EFI_STATUS
EFIAPI
TensorG2UfsOverrideHcInfo (
  IN     EFI_HANDLE         ControllerHandle,
  IN OUT EDKII_UFS_HC_INFO  *HcInfo
  )
{
  if (HcInfo == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  DEBUG ((
    DEBUG_INFO,
    "TensorG2Ufs: HC capabilities 0x%08x, version 0x%08x\n",
    HcInfo->Capabilities,
    HcInfo->Version
    ));
  return EFI_SUCCESS;
}

/**
  EDKII_UFS_HC_PLATFORM_PROTOCOL.Callback().
**/
STATIC
EFI_STATUS
EFIAPI
TensorG2UfsCallback (
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  )
{
 #if !TENSOR_G2_UFS_PLATFORM_V4
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *UfsHc;
 #endif

  if ((ControllerHandle != mUfsHandle) || (CallbackData == NULL)) {
    //
    // Not our controller (cannot happen on this SoC, but be safe).
    //
    return EFI_SUCCESS;
  }

  switch (CallbackPhase) {
    case EdkiiUfsHcPreHce:
      DumpHci ("PreHce");
 #if !TENSOR_G2_UFS_PLATFORM_V4
      UfsHc = ((EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData)->UfsHcProtocol;
      if (PcdGetBool (PcdUfsNexusTypeFixup) && (mVsBase != 0) && (UfsHc != NULL) &&
          (UfsHc->Write != TensorG2UfsHcWrite))
      {
        mOriginalWrite = UfsHc->Write;
        UfsHc->Write   = TensorG2UfsHcWrite;
      }

 #endif
      break;

    case EdkiiUfsHcPostHce:
      break;

    case EdkiiUfsHcPreLinkStartup:
      if (mReuseLink) {
        QuiesceBootloaderState ();
        DumpHci ("reusing ABL link");
      } else {
        DEBUG ((
          DEBUG_WARN,
          "TensorG2Ufs: cold DME_LINKSTARTUP without Exynos PHY/UniPro setup will most likely fail\n"
          ));
      }

      break;

    case EdkiiUfsHcPostLinkStartup:
      DumpHci ("PostLinkStartup");
      break;

 #if TENSOR_G2_UFS_PLATFORM_V4
    case EdkiiUfsHcPreTransfer:
      SetNexusType (
        ((EDKII_UFS_HC_TRANSFER_INFO *)CallbackData)->Slot,
        ((EDKII_UFS_HC_TRANSFER_INFO *)CallbackData)->TransactionType
        );
      break;
 #endif

    default:
      //
      // Phases added by later protocol versions: nothing to do.
      //
      break;
  }

  return EFI_SUCCESS;
}

/**
  Driver entry point.

  @retval EFI_SUCCESS      Controller registered and platform protocol installed.
  @retval EFI_UNSUPPORTED  UFS support is disabled.
  @retval EFI_NOT_READY    The bootloader did not leave a usable link and
                           PcdUfsReuseBootloaderLink is TRUE.
**/
EFI_STATUS
EFIAPI
TensorG2UfsDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                        Status;
  NON_DISCOVERABLE_DEVICE_DMA_TYPE  DmaType;
  UINTN                             Sysreg;
  UINT32                            Iocc;

  if (!FeaturePcdGet (PcdEnableUfs)) {
    return EFI_UNSUPPORTED;
  }

  mHciBase = (UINTN)PcdGet64 (PcdUfsHciBase);
  mVsBase  = (UINTN)PcdGet64 (PcdUfsVendorBase);

  DumpHci ("at entry");

  mReuseLink = PcdGetBool (PcdUfsReuseBootloaderLink);
  if (mReuseLink && !IsLinkUp ()) {
    DEBUG ((
      DEBUG_ERROR,
      "TensorG2Ufs: no live UFS link from the bootloader; cold init is not implemented\n"
      ));
    return EFI_NOT_READY;
  }

  mUfsHcPlatform.SkipHceReenable = mReuseLink;
  mUfsHcPlatform.SkipLinkStartup = mReuseLink;

 #if TENSOR_G2_UFS_PLATFORM_V4
  //
  // Version 4 opt-ins. gs201 needs none of the PRDT byte granularity /
  // inverted list clear / OCS quirks (fixed-prdt-req_list-ocs), but a gs101
  // style platform can set them through PcdUfsHcQuirks.
  //
  mUfsHcPlatform.Quirks = PcdGet32 (PcdUfsHcQuirks);
  if (PcdGetBool (PcdUfsNexusTypeFixup) && (mVsBase != 0)) {
    mUfsHcPlatform.Quirks |= EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK;
  }

  mUfsHcPlatform.MaxDataLenPerPrd = PcdGet32 (PcdUfsMaxDataLenPerPrd);
  mUfsHcPlatform.PrdtEntrySize    = PcdGet32 (PcdUfsPrdtEntrySize);
  DEBUG ((
    DEBUG_INFO,
    "TensorG2Ufs: platform protocol v%u, quirks 0x%x, PRD max %u bytes, PRDT entry %u bytes\n",
    mUfsHcPlatform.Version,
    mUfsHcPlatform.Quirks,
    mUfsHcPlatform.MaxDataLenPerPrd,
    mUfsHcPlatform.PrdtEntrySize
    ));
 #else
  DEBUG ((
    DEBUG_WARN,
    "TensorG2Ufs: UFS platform protocol v%u only: NEXUS fix-up via Write() wrapper, 256 KiB PRDT entries\n",
    mUfsHcPlatform.Version
    ));
 #endif

  DmaType = NonDiscoverableDeviceDmaTypeNonCoherent;
  if (PcdGetBool (PcdUfsDmaCoherent)) {
    //
    // IO coherency as programmed by Linux (exynos_ufs_shareability()):
    // SYSREG_HSI2 + 0x710 |= RD/WR shareable.
    //
    Sysreg = (UINTN)PcdGet64 (PcdUfsSysregHsi2Base);
    Iocc   = MmioRead32 (Sysreg + GS_SYSREG_HSI2_UFS_IOCC_OFFSET);
    DEBUG ((DEBUG_INFO, "TensorG2Ufs: SYSREG_HSI2 UFS IOCC was 0x%x\n", Iocc));
    MmioWrite32 (Sysreg + GS_SYSREG_HSI2_UFS_IOCC_OFFSET, Iocc | GS_SYSREG_HSI2_UFS_IOCC_MASK);
    DmaType = NonDiscoverableDeviceDmaTypeCoherent;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEdkiiUfsHcPlatformProtocolGuid,
                  &mUfsHcPlatform,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mUfsHandle = NULL;
  Status     = RegisterNonDiscoverableMmioDevice (
                 NonDiscoverableDeviceTypeUfs,
                 DmaType,
                 NULL,
                 &mUfsHandle,
                 1,
                 mHciBase,
                 (UINTN)PcdGet32 (PcdUfsHciSize)
                 );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "TensorG2Ufs: RegisterNonDiscoverableMmioDevice: %r\n", Status));
    gBS->UninstallMultipleProtocolInterfaces (
           ImageHandle,
           &gEdkiiUfsHcPlatformProtocolGuid,
           &mUfsHcPlatform,
           NULL
           );
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "TensorG2Ufs: registered UFS HCI 0x%lx (%a DMA, %a)\n",
    (UINT64)mHciBase,
    (DmaType == NonDiscoverableDeviceDmaTypeCoherent) ? "coherent" : "non-coherent",
    mReuseLink ? "reusing ABL link" : "cold init"
    ));

  return EFI_SUCCESS;
}
