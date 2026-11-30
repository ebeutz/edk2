# Dwc3UsbDeviceDxe: USB device mode (EFI_USBFN_IO_PROTOCOL)

**Status: experimental. Builds for AARCH64 (GCC, DEBUG and RELEASE). Never
run on hardware.** The event and TRB logic was tested on the build host
against a fake register file (see "Testing"). Everything else comes from
reading code and documentation.

This driver runs the Tensor G2 (gs201) Synopsys DWC_usb31 controller at
`0x11210000` in peripheral mode. It produces the standard UEFI
**`EFI_USBFN_IO_PROTOCOL`** (`MdePkg/Include/Protocol/UsbFunctionIo.h`,
`gEfiUsbFunctionIoProtocolGuid`, revision `0x00010001`). A class driver or
application, such as the Pixel 7a USB mass storage app, uses it to appear on
a PC as a USB device.

Before, this driver produced EmbeddedPkg's `USB_DEVICE_PROTOCOL` for fastboot
and inspected `download:` commands. Both are gone.

Host mode is a separate driver, `../TensorG2UsbDxe`. The two drive the same
controller, so a platform builds one or the other. See
`../TensorG2UsbDxe/README.md` for the hardware, the USBCON PHY settings and
the platform integration.

## What happens when

| Step | Driver action |
|---|---|
| Load | Reads `GSNPSID`, then stops ABL's fastboot controller: clears `RUN_STOP`, runs `DCTL.CSFTRST` and detaches the event buffers. Allocates its uncached DMA area, reads the serial number, installs the protocol on a new handle. TensorG2UsbDxe is not needed. |
| `StartController` | Device soft reset. Programs the USBCON device settings (forced B-valid and VBUS-valid, VBUSVLDEXT), event buffer 0 with its interrupt masked, `DCFG` = High-Speed with no LPM, and EP0 (`DEPSTARTCFG`, then `DEPCFG` and `DEPXFERCFG` on physical EPs 0 and 1). Does **not** connect. If the controller was already started, it is reset again. |
| `ConfigureEnableEndpoints` | Copies the descriptor tree, arms the SETUP TRB, enables device events and sets `RUN_STOP`, which turns on the D+ pull-up. If `StartController` was not called first, it is done implicitly. |
| `EventHandler` | Drains the event buffer, handles EP0 standard requests, and returns **one** queued message per call. |
| Host `SET_CONFIGURATION` | `DEPSTARTCFG` (resource index 2), then `DEPCFG`/`DEPXFERCFG`/`DALEPENA` for every endpoint of the selected configuration. Starts the transfers that were queued while unconfigured. |
| `StopController` | Ends all transfers, clears `RUN_STOP` (soft disconnect), detaches the event buffer and forgets the descriptors. Queued transfers are dropped without a message. |
| ExitBootServices | Same as `StopController`, but only touches the hardware. |

There is no timer. Events are processed only inside `EventHandler()`, so
the caller must call it all the time, as the specification requires. That
includes enumeration: a standard request waits until the next
`EventHandler()` call.

## Protocol members

| Member | Behaviour |
|---|---|
| `DetectPort` | Returns `EfiUsbStandardDownstreamPort` once a host has reset the bus. Before that it returns `EfiUsbUnknownPort` with `EFI_NOT_READY`. BC1.2 charger detection belongs to the MAX77759 charger and is not reachable here, so a CDP is reported as an SDP and a DCP never reaches "detected". |
| `ConfigureEnableEndpoints` | Takes `EFI_USB_DEVICE_INFO` with 1 to 4 configurations. Endpoints must be **bulk** (anything else returns `EFI_UNSUPPORTED`), numbered 1 to 15, and unique per configuration. As the spec requires, `bMaxPacketSize0` and `wMaxPacketSize` are ignored. The driver serves 64 for EP0, and 512 (High-Speed) or 64 (Full-Speed) for bulk. Each configuration is serialized as interface descriptor, then its endpoint descriptors, in table order. Class-specific descriptors cannot be expressed in `EFI_USB_DEVICE_INFO`. Endpoints of alternate settings other than 0 appear in the descriptor but are never enabled. |
| `GetEndpointMaxPacketSize` | Values from the USB 2.0 spec: control 8/64/64/512 (LS/FS/HS/SS); bulk 64/512/1024 (FS/HS/SS); bulk at LS returns `EFI_INVALID_PARAMETER`. `UsbBusSpeedUnknown` means High-Speed, the fastest speed this driver runs. |
| `GetDeviceInfo` | Manufacturer `"Google"` and product `"Pixel 7a"`. The serial number is the root `serial-number` property of the boot loader DTB (`gFdtHobGuid` HOB): printable ASCII, at most 63 characters. Without it, the fixed string `0000000000000001`. Sizes are in bytes and include the terminating NUL. |
| `GetVendorIdProductId` | `0x0525:0xA4A5`, the Linux USB File-backed Storage Gadget IDs, for development use (this is not a Google product, so Google's vendor ID is not used). Manufacturer/product strings are "EDK II" / "Pixel 7a UEFI". They are `#define`s in `Dwc3UsbDevice.h`. A product needs IDs it owns. |
| `Transfer` | See "Bulk transfers" and "Endpoint 0". Asynchronous: on `EFI_SUCCESS` the buffer belongs to the driver until the matching `EfiUsbMsgEndpointStatusChangedRx/Tx` message. `*BufferSize` is not updated; the byte count comes with the message. Only one transfer per endpoint and direction at a time; a second returns `EFI_NOT_READY`. |
| `AbortTransfer` | Bulk: issues End Transfer if the transfer is running, then gives the buffer back. **No message** is sent. EP0: protocol stall of a delegated control transfer. |
| `GetEndpointStallState` / `SetEndpointStallState` | Bulk: `DEPSETSTALL` or `DEPCLRSTALL`. Clearing also resets the data toggle. A transfer running when the halt is set is ended; it stays accepted and restarts from its beginning once the halt is cleared. Halt changes from the host's `SET/CLEAR_FEATURE(ENDPOINT_HALT)` show up here. EP0: setting it is a protocol stall of the current control transfer (how a caller rejects a request); clearing it is a no-op, since EP0 clears itself on the next SETUP. Clearing a halt on an unconfigured endpoint succeeds and does nothing. |
| `EventHandler` | One message per call, in hardware order. If nothing is queued, it returns `EfiUsbMsgNone` with `*PayloadSize = 0`. If `*PayloadSize` is too small, it returns `EFI_BUFFER_TOO_SMALL` with the needed size and the message type, and keeps the message. Before `StartController`/`ConfigureEnableEndpoints`, and after `StopController`, it returns `EFI_NOT_READY`. |
| `GetMaxTransferSize` | 16 MiB (`DWC3_DEV_MAX_TRANSFER_BYTES`). |
| `AllocateTransferBuffer` / `FreeTransferBuffer` | Whole pages from `DmaAllocateBuffer`, which is uncached on this non-coherent SoC, mapped once as a common buffer. `Transfer` accepts any pointer and length that fall inside such an allocation, including offsets. Freeing an unknown pointer returns `EFI_INVALID_PARAMETER`. |
| `StartController` / `StopController` | See the table above. |
| `SetEndpointPolicy` / `GetEndpointPolicy` | For endpoints 1 to 15 only: `EfiUsbPolicyZeroLengthTermination` can be read and written (default FALSE, as the spec requires). `EfiUsbPolicyZeroLengthTerminationSupport` reads TRUE. `EfiUsbPolicyMaxTransactionSize` reads 16 MiB as a UINT32. Setting either read-only policy returns `EFI_UNSUPPORTED`. `EfiUsbPolicyUndefined` returns `EFI_INVALID_PARAMETER`. Other values return `EFI_UNSUPPORTED`. |

## Messages

| Message | When | Payload |
|---|---|---|
| `EfiUsbMsgBusEventAttach` | First USB reset after start or after a detach | none |
| `EfiUsbMsgBusEventReset` | USB reset | none |
| `EfiUsbMsgBusEventSpeed` | Connect Done | `EFI_USB_BUS_SPEED` (High, or Full on a FS-only host) |
| `EfiUsbMsgBusEventSuspend` / `Resume` | U3/L2 suspend event; wakeup event | none |
| `EfiUsbMsgBusEventDetach` | Disconnect event (see "Limitations") | none |
| `EfiUsbMsgSetupPacket` | A SETUP the caller must answer (next section) | `EFI_USB_DEVICE_REQUEST` (8 bytes) |
| `EfiUsbMsgEndpointStatusChangedRx/Tx` | A transfer ended | `EFI_USBFN_TRANSFER_RESULT` |

In `EFI_USBFN_TRANSFER_RESULT`, `EndpointIndex` is the endpoint number and
`Direction` is the direction from the device's point of view. `Buffer` is the
pointer the caller passed to `Transfer`. `TransferStatus` is
`UsbTransferStatusComplete`, or `UsbTransferStatusAborted` after a bus error
or when a reset ends the transfer.

On a bus reset, disconnect, `SET_CONFIGURATION(0)` or a new
`SET_CONFIGURATION`, every transfer the controller had **started** is ended
and reported as `Aborted`. Those messages come after the
`Reset`/`Detach` message. Transfers accepted while unconfigured, and never
started, stay queued until the next `SET_CONFIGURATION`.

## Endpoint 0

The driver answers the USB 2.0 chapter 9 requests itself:
- `GET_DESCRIPTOR`: device, configuration, other-speed configuration,
  device qualifier, and string descriptors.
  - String 0 is LANGID 0x0409.
  - The strings whose indices the device descriptor names in
    `iManufacturer`, `iProduct` and `iSerialNumber` come from
    `GetDeviceInfo`. Use non-zero indices, for example 1, 2 and 3.
  - Any other string index is stalled.
- `SET_ADDRESS`, `SET/GET_CONFIGURATION`, `GET_STATUS` (device: self-powered
  bit from the configuration, remote-wakeup bit; endpoint: halt bit;
  interface: 0), `SET/CLEAR_FEATURE` (`ENDPOINT_HALT`,
  `DEVICE_REMOTE_WAKEUP`), and `GET/SET_INTERFACE` (alternate setting 0
  only).

The served device descriptor has `bMaxPacketSize0` set to 64. `bcdUSB` is
capped at 0x0200, because there is no BOS descriptor and no LPM.

Other standard requests are stalled: `SET_DESCRIPTOR`, `SYNCH_FRAME`, BOS,
test mode, and unknown descriptor types.

None of these reach the caller. Class and vendor requests, and
`GET_DESCRIPTOR` with an interface recipient (for example a HID report
descriptor), are queued as **`EfiUsbMsgSetupPacket`**. EP0 then waits for
the caller.

| Request kind | Caller does | Driver does |
|---|---|---|
| Device-to-host with data (e.g. BOT *Get Max LUN*, `A1 FE`, wLength 1) | `Transfer(0, Tx, n, buf)`. `n` is clamped to wLength; the limit is 4096. | Sends the data, plus a ZLP when `n < wLength` and `n` is a multiple of 64. Reports `StatusChangedTx(EP0, n)`. Then runs the status stage (the host's OUT ZLP) **by itself**. |
| No data (e.g. BOT *Bulk-Only Mass Storage Reset*, `21 FF`) | Accept with **`Transfer(0, Tx, 0, NULL)`**, or reject with `SetEndpointStallState(0, …, TRUE)` | **Does not** complete the status stage until the caller answers. Then sends the IN ZLP and reports `StatusChangedTx(EP0, 0)`. |
| Host-to-device with data (wLength ≤ 4096) | `Transfer(0, Rx, n, buf)` | Receives the data and reports `StatusChangedRx(EP0, bytes)`, with `min(received, n)` bytes copied to `buf`. Then **waits** for the caller to accept with `Transfer(0, Tx, 0)` (status IN ZLP, then `StatusChangedTx(EP0, 0)`) or reject with a stall. |
| Any request it does not support | `SetEndpointStallState(0, dir, TRUE)` | Protocol stall, then re-arms SETUP. |

Two compatibility cases:
- A caller that ends a device-to-host request with `Transfer(0, Rx, 0)` is
  accepted. Some UsbFnIo stacks have the caller run that status stage
  itself. Here the status stage has already run, so the call only produces
  a `StatusChangedRx(EP0, 0)` message.
- An EP0 `Transfer` when no request is waiting returns `EFI_NOT_READY`. A
  wrong direction returns `EFI_INVALID_PARAMETER`.

If the caller never answers a request, EP0 stays blocked. The host's
control transfer times out, and the next bus reset recovers. If the host
starts a data stage in the wrong direction, or one the request does not
have, the driver stalls.

The specification does not say who answers which requests, or how the
status stage is run. Intel's open-source UsbFnIo for the same DWC3 IP
(edk2-platforms, BroxtonPlatformPkg `UsbDeviceDxe`) passes even
`GET_DESCRIPTOR` up and lets the caller run every status stage. This driver
instead follows the split its users asked for: chapter 9 requests stay in
the driver, and only the decisions that belong to the class go to the
caller.

## Bulk transfers (TRB design)

- Each non-control physical endpoint owns a small linear TRB array of
  `DWC3_DEV_TRBS_PER_EP` entries, which is 3 at the default sizes. There
  is no ring and no LINK TRB.
- Each accepted transfer becomes one TD, started with one Start Transfer
  command:
  - **Data TRBs** cover the buffer in chunks of up to
    `DWC3_DEV_TRB_MAX_BYTES` (`0xFFF000`, a multiple of every bulk packet
    size). A 1 MiB transfer is one TRB. A 16 MiB transfer is two.
  - **One extra TRB** points at a 1 KiB scratch buffer when needed:
    - **OUT**, when the length is 0 or not a multiple of `wMaxPacketSize`:
      `MPS - (len % MPS)` bytes, because the controller needs the TD size to
      be a packet multiple. A packet longer than the caller asked for spills
      into scratch, is dropped (with a warning) and is not counted.
    - **IN**, a 0-byte TRB: for a zero-length transfer, or after a
      packet-multiple transfer when the endpoint's ZLT policy is TRUE.
  - Every TRB except the last has `CHN`. The last has `LST|IOC`. OUT TRBs
    have `ISP_IMI`.
- **Completion** comes from the XferComplete event (only XferComplete is
  enabled for bulk endpoints).
  - An OUT TD ends on a short packet (including a ZLP) or when all its
    bytes have arrived.
  - Bytes moved = sum of TRB sizes − sum of residues, clamped to the
    caller's length. TRBs skipped after a short packet keep `HWO` and their
    full size, so they count as fully residual; the driver clears their
    `HWO`.
  - A completion event that arrives while the first TRB of the current
    chain is still owned by the hardware is ignored. Such an event belongs
    to a transfer that End Transfer had already stopped.
- **Default ZLT is off**, as the specification requires. A 512-byte IN
  transfer sends exactly one packet. Bulk-Only Transport never needs a ZLP.
- **DMA**:
  - Buffers from `AllocateTransferBuffer` are uncached and used as they
    are, so the CPU does no copy and no cache maintenance.
  - Any other buffer goes through `DmaMap(BusMasterRead/BusMasterWrite)`
    when it is queued and `DmaUnmap` when it completes. NonCoherentDmaLib
    does the cache maintenance, or bounces unaligned OUT buffers.
  - The controller's own structures (event buffer, TRBs, SETUP, EP0 buffer
    and scratch) share one uncached area. EP0 data is copied through the
    4 KiB EP0 buffer.

## Locking and TPL

Every member raises to `TPL_NOTIFY` while it touches driver state. Callers
must run at `TPL_NOTIFY` or below. `AllocateTransferBuffer` allocates
before it takes the lock.

## Limitations and deviations

- **High-Speed only.** `DCFG` is set to HS, and the SuperSpeed PHY is never
  touched. A FS-only host gets a Full-Speed link, with 64-byte bulk packets
  served and configured. There is no LPM, no BOS, no remote wakeup
  signalling (the feature bit is only recorded), and no test modes.
- **Bulk only.** That matches the protocol's scope, so interrupt and
  isochronous endpoints are refused.
- **One outstanding transfer per endpoint and direction.**
- **Polled.** Nothing happens between `EventHandler()` calls. The 4 KiB
  event buffer holds 1024 events. If the caller stops polling for a long
  time, the controller can report an overflow, and events are lost.
- **Detach may never be reported.** USBCON forces B-session and VBUS valid,
  as ABL does, so the controller may not see a cable unplug.
- **`DetectPort` cannot tell SDP from CDP, or detect a DCP** (see above).
- **Restarting after a halt.** A transfer interrupted by a halt or a
  host/caller `CLEAR_FEATURE` restarts from its beginning. Data already
  sent or received in that TD is sent or received again.
- **No Aborted message after `AbortTransfer`.** Neither the UEFI spec nor
  Microsoft's documentation says whether `AbortTransfer` should produce
  one, and this driver sends none.
- **Policies can change while running.** `SetEndpointPolicy` is accepted at
  any time and applies to the next `Transfer`. The spec only allows it
  while the controller is stopped.
- **Fixed limits.** Control data stages are limited to 4096 bytes. At most 4
  configurations are accepted.
- **IDs and strings are fixed.** VID/PID, manufacturer and product come from
  `#define`s, not PCDs. They should become `TensorG2Pkg` PCDs, together with
  the register bases listed in `../TensorG2UsbDxe/README.md`.

## Hardware risks (untested)

These apply to any USB device mode on this SoC, and are carried over from
the earlier driver:
- the S2MPU in front of USB;
- whether ABL leaves the HS PHY, clocks and power up;
- whether `DCTL.CSFTRST` completes;
- 64-bit DMA addresses. The driver does not limit buffers to low memory.
  If the USB AXI port cannot reach all of DRAM, set
  `gEmbeddedTokenSpaceGuid.PcdDmaDeviceLimit` for this module.

Specific to this driver:
- **End Transfer** is followed by a fixed 1 ms delay. The driver does not
  wait for the command-complete event.
- **Short-packet skipping** relies on the controller retiring the whole
  chain (`CHN` … `LST`) on a short OUT packet. Linux relies on the same
  behaviour, but it is unverified here.
- **IN ZLP** relies on the controller sending a ZLP for a chained 0-byte TRB
  at the end of the TD. Linux does the same.

## Testing

`/tmp/claude-0/-home-user-edk2/779dc900-3509-5073-a6fa-860a8e67116a/scratchpad/usbfn/run.sh`
was used during development. It is a scratch location, not part of the
tree. The script builds this driver unmodified for the x86_64 build host,
with AddressSanitizer and UBSan. Its pieces:
- library stubs;
- a fake register file: `DEPCMD` commands are logged, `GEVNTCOUNT` is
  emulated, and `DSTS` reflects `RUN_STOP`;
- a fake host that injects events and retires TRBs, including skip-on-short.

The script runs the test twice: once with small TRB chunks to exercise
chaining, and once with the production sizes. Coverage:
- enumeration: device, config, other-speed, qualifier and string
  descriptors, `SET_ADDRESS`, `SET_CONFIGURATION`, `GET_STATUS`;
- a CBW received before configuration;
- OUT padding, a 1 MiB IN through DmaMap, and a 1 MiB OUT with a short
  packet mid-chain;
- ZLT on and off, and zero-length IN;
- Get Max LUN, Bulk-Only Reset (status requested before and after the
  caller answers), class OUT data, and stalls;
- host and caller halts with deferred restarts;
- `AbortTransfer` and stale-event filtering;
- reset aborts;
- suspend, resume and detach;
- `EFI_BUFFER_TOO_SMALL`;
- an event flood through the queue headroom;
- `StopController`.

Result: 987 and 984 checks, all passing. This exercises the driver's logic,
not the silicon.
