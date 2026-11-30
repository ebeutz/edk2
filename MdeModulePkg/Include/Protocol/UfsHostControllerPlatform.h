/** @file
  EDKII_UFS_HC_PLATFORM_PROTOCOL definition.

Copyright (c) 2019 - 2022, Intel Corporation. All rights reserved.<BR>
SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#pragma once

#include <Protocol/UfsHostController.h>

//
// Version 4 appends Quirks, MaxDataLenPerPrd and PrdtEntrySize to the
// protocol structure and adds the EdkiiUfsHcPreTransfer callback phase.
// A version 4 instance whose new fields are all zero behaves exactly like a
// version 3 instance.
//
#define EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION  4

extern EFI_GUID  gEdkiiUfsHcPlatformProtocolGuid;

typedef struct _EDKII_UFS_HC_PLATFORM_PROTOCOL EDKII_UFS_HC_PLATFORM_PROTOCOL;

typedef struct _EDKII_UFS_HC_DRIVER_INTERFACE EDKII_UFS_HC_DRIVER_INTERFACE;

typedef struct {
  UINT32    Opcode;
  UINT32    Arg1;
  UINT32    Arg2;
  UINT32    Arg3;
} EDKII_UIC_COMMAND;

/**
  Execute UIC command

  @param[in]      This        Pointer to driver interface produced by the UFS controller.
  @param[in, out] UicCommand  Descriptor of the command that will be executed.

  @retval EFI_SUCCESS            Command executed successfully.
  @retval EFI_INVALID_PARAMETER  This or UicCommand is NULL.
  @retval Others                 Command failed to execute.
**/
typedef
EFI_STATUS
(EFIAPI *EDKII_UFS_EXEC_UIC_COMMAND)(
  IN      EDKII_UFS_HC_DRIVER_INTERFACE  *This,
  IN OUT  EDKII_UIC_COMMAND              *UicCommand
  );

struct _EDKII_UFS_HC_DRIVER_INTERFACE {
  ///
  /// Protocol to accesss host controller MMIO and PCI registers.
  ///
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL    *UfsHcProtocol;
  ///
  /// Function implementing UIC command execution.
  ///
  EDKII_UFS_EXEC_UIC_COMMAND            UfsExecUicCommand;
};

typedef struct {
  UINT32    Capabilities;
  UINT32    Version;
} EDKII_UFS_HC_INFO;

/**
  Allows platform protocol to override host controller information

  @param[in]      ControllerHandle  Handle of the UFS controller.
  @param[in, out] HcInfo            Pointer EDKII_UFS_HC_INFO associated with host controller.

  @retval EFI_SUCCESS            Function completed successfully.
  @retval EFI_INVALID_PARAMETER  HcInfo is NULL.
  @retval Others                 Function failed to complete.
**/
typedef
EFI_STATUS
(EFIAPI *EDKII_UFS_HC_PLATFORM_OVERRIDE_HC_INFO)(
  IN     EFI_HANDLE         ControllerHandle,
  IN OUT EDKII_UFS_HC_INFO  *HcInfo
  );

typedef enum {
  EdkiiUfsHcPreHce,
  EdkiiUfsHcPostHce,
  EdkiiUfsHcPreLinkStartup,
  EdkiiUfsHcPostLinkStartup,
  ///
  /// Version 4: invoked right before a UTP Transfer Request is started by
  /// ringing its UTRLDBR doorbell bit. CallbackData is
  /// EDKII_UFS_HC_TRANSFER_INFO. Only invoked if the platform sets
  /// EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK in Quirks.
  ///
  EdkiiUfsHcPreTransfer
} EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE;

///
/// Version 4 quirk/opt-in flags (EDKII_UFS_HC_PLATFORM_PROTOCOL.Quirks).
///
/// The UTRD Response UPIU Length/Offset and PRDT Offset fields are in bytes
/// instead of dwords, and the PRDT Length field is in bytes (number of
/// entries times PrdtEntrySize) instead of entries. Linux:
/// UFSHCD_QUIRK_PRDT_BYTE_GRAN (Samsung Exynos, e.g. Google gs101).
///
#define EDKII_UFS_HC_QUIRK_PRDT_BYTE_GRANULARITY  BIT0
///
/// UTRLCLR/UTMRLCLR clear a slot when a '1' is written to its bit (the UFSHCI
/// specification uses '0'). Linux: UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR.
///
#define EDKII_UFS_HC_QUIRK_INVERTED_LIST_CLEAR  BIT1
///
/// The controller may report OCS "Fatal Error" for a SCSI command although
/// the device returned a Response UPIU carrying a non-zero Response or
/// Status; treat the OCS as success in that case so that the SCSI status and
/// sense data are returned. Linux: UFSHCD_QUIRK_BROKEN_OCS_FATAL_ERROR.
///
#define EDKII_UFS_HC_QUIRK_OCS_FATAL_WITH_RESPONSE  BIT2
///
/// Invoke Callback() with EdkiiUfsHcPreTransfer before every transfer.
///
#define EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK  BIT3

///
/// Callback data for EdkiiUfsHcPreTransfer.
///
typedef struct {
  ///
  /// Transfer Request List slot that is about to be started.
  ///
  UINT8    Slot;
  ///
  /// UPIU transaction code of the request (0x00 NOP OUT, 0x01 COMMAND,
  /// 0x16 QUERY REQUEST), taken from the first byte of the command descriptor.
  ///
  UINT8    TransactionType;
  ///
  /// Host address of the UTP Transfer Request Descriptor (UTP_TRD).
  ///
  VOID     *Trd;
  ///
  /// Host address of the UTP Command Descriptor.
  ///
  VOID     *CmdDescHost;
} EDKII_UFS_HC_TRANSFER_INFO;

typedef enum {
  EdkiiUfsCardRefClkFreq19p2Mhz,
  EdkiiUfsCardRefClkFreq26Mhz,
  EdkiiUfsCardRefClkFreq38p4Mhz,
  EdkiiUfsCardRefClkFreqObsolete
} EDKII_UFS_CARD_REF_CLK_FREQ_ATTRIBUTE;

/**
  Callback function for platform driver.

  @param[in]      ControllerHandle  Handle of the UFS controller.
  @param[in]      CallbackPhase     Specifies when the platform protocol is called
  @param[in, out] CallbackData      Data specific to the callback phase.
                                    For PreHce and PostHce - EDKII_UFS_HC_DRIVER_INTERFACE.
                                    For PreLinkStartup and PostLinkStartup - EDKII_UFS_HC_DRIVER_INTERFACE.

  @retval EFI_SUCCESS            Override function completed successfully.
  @retval EFI_INVALID_PARAMETER  CallbackPhase is invalid or CallbackData is NULL when phase expects valid data.
  @retval Others                 Function failed to complete.
**/
typedef
EFI_STATUS
(EFIAPI *EDKII_UFS_HC_PLATFORM_CALLBACK)(
  IN     EFI_HANDLE                            ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE  CallbackPhase,
  IN OUT VOID                                  *CallbackData
  );

struct _EDKII_UFS_HC_PLATFORM_PROTOCOL {
  ///
  /// Version of the protocol.
  ///
  UINT32                                    Version;
  ///
  /// Allows platform driver to override host controller information.
  ///
  EDKII_UFS_HC_PLATFORM_OVERRIDE_HC_INFO    OverrideHcInfo;
  ///
  /// Allows platform driver to implement platform specific flows
  /// for host controller.
  ///
  EDKII_UFS_HC_PLATFORM_CALLBACK            Callback;
  ///
  /// Reference Clock Frequency Ufs Card Attribute that need to be set in this Ufs Host Environment.
  ///
  EDKII_UFS_CARD_REF_CLK_FREQ_ATTRIBUTE     RefClkFreq;
  ///
  /// Flag to skip HCE re-enable.
  ///
  BOOLEAN                                   SkipHceReenable;
  ///
  /// Flag to skip link startup.
  ///
  BOOLEAN                                   SkipLinkStartup;
  ///
  /// Version 4: EDKII_UFS_HC_QUIRK_* flags. 0 = standard UFSHCI behavior.
  ///
  UINT32                                    Quirks;
  ///
  /// Version 4: maximum data byte count described by one PRDT entry; must be
  /// a non-zero multiple of 4 to take effect. 0 = UFS_MAX_DATA_LEN_PER_PRD
  /// (256 KiB). Samsung Exynos hosts use 4096.
  ///
  UINT32                                    MaxDataLenPerPrd;
  ///
  /// Version 4: size in bytes of one PRDT entry as walked by the host
  /// controller; must be a multiple of 4 and at least sizeof (UTP_TR_PRD)
  /// to take effect. The bytes after the standard 16-byte entry are
  /// zero-filled. 0 = sizeof (UTP_TR_PRD) (16). Samsung FMP "DESCTYPE 3"
  /// uses 128.
  ///
  UINT32                                    PrdtEntrySize;
};
