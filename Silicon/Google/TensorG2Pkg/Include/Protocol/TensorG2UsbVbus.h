/** @file
  Tensor G2 USB VBUS (OTG source) control protocol.

  Produced by the board-level VBUS driver (charger boost + Type-C port
  controller source role); consumed by the USB host bring-up driver so that
  a bus-powered device attached to the USB-C port receives 5 V.

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TENSOR_G2_USB_VBUS_H_
#define TENSOR_G2_USB_VBUS_H_

#define TENSOR_G2_USB_VBUS_PROTOCOL_GUID \
  { 0x36c8f6c2, 0xac71, 0x4c2d, { 0xae, 0xa5, 0xfe, 0x9e, 0x96, 0x65, 0x81, 0x8c } }

#define TENSOR_G2_USB_VBUS_PROTOCOL_REVISION  0x00010000

typedef struct _TENSOR_G2_USB_VBUS_PROTOCOL TENSOR_G2_USB_VBUS_PROTOCOL;

/**
  Turn the 5 V VBUS supply on the USB-C port on or off, and put the
  Type-C port into source (host/DFP) role while it is on.

  @param[in] This     Protocol instance.
  @param[in] Enable   TRUE to source VBUS, FALSE to stop sourcing it and
                      return the port to its previous (sink) configuration.

  @retval EFI_SUCCESS       VBUS is in the requested state.
  @retval EFI_NOT_READY     Port partner not detected / role not resolved;
                            VBUS was not enabled (safe state).
  @retval EFI_DEVICE_ERROR  Charger or port controller did not respond.
**/
typedef
EFI_STATUS
(EFIAPI *TENSOR_G2_USB_VBUS_SET)(
  IN TENSOR_G2_USB_VBUS_PROTOCOL  *This,
  IN BOOLEAN                      Enable
  );

/**
  Report whether VBUS is currently being sourced.
**/
typedef
EFI_STATUS
(EFIAPI *TENSOR_G2_USB_VBUS_GET)(
  IN  TENSOR_G2_USB_VBUS_PROTOCOL  *This,
  OUT BOOLEAN                      *Enabled
  );

struct _TENSOR_G2_USB_VBUS_PROTOCOL {
  UINT32                    Revision;
  TENSOR_G2_USB_VBUS_SET    SetVbus;
  TENSOR_G2_USB_VBUS_GET    GetVbus;
};

extern EFI_GUID  gTensorG2UsbVbusProtocolGuid;

#endif // TENSOR_G2_USB_VBUS_H_
