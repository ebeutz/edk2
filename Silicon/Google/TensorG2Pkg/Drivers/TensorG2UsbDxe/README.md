# Tensor G2 (gs201) USB: TensorG2UsbDxe (host) and Dwc3UsbDeviceDxe (device)

**Status: experimental. Both drivers build (AARCH64, GCC, DEBUG and RELEASE).
Neither has run on hardware.** Every register sequence below comes from
reading source code, not from testing on a phone.

## Hardware

| Block | Address | Source |
|---|---|---|
| DWC3 (DWC_usb31 DRD). xHCI caps are at +0, DWC3 globals at +0xC100 | `0x11210000` (64 KiB) | gs201.dtsi `udc: usb@11210000`, child `dwc3` with `dr_mode = "peripheral"` |
| Samsung USBCON link/PHY control | `0x11200000` (0x200) | gs201.dtsi `usbdrd_phy0`, `phy_version = <0x301>` |
| USB/DP combo PHY (SuperSpeed) | `0x110F0000`, `0x11100000` | not touched |
| DMA coherency | **non-coherent** (the USB nodes have no `dma-coherent`) | gs201.dtsi |

ABL runs fastboot in **device** mode just before it jumps to UEFI. Both
drivers assume ABL leaves these up: clocks, the HSI0 power domain, the PMU
PHY isolation (PMU+0x3EB0, writable only through EL3) and the USB 2.0 PHY.
Neither driver enables clocks or power.

## TensorG2UsbDxe: host mode

What the driver does, in order:

1. Reads `GSNPSID` and `VER_NUMBER`. It accepts DWC_usb3, DWC_usb31 and
   DWC_usb32 cores. If the ID is wrong it gives up (window not mapped, or
   the block is off).
2. Stops ABL's device controller:
   - `DEVTEN=0`, and masks the interrupt of every event buffer.
   - Clears `DCTL.RUN_STOP` and polls `DSTS.DEVCTRLHLT`.
   - Issues `DCTL.CSFTRST` and polls until it clears (up to 1 s; DWC_usb31
     1.90a and later can take more than 50 ms). On 1.80a and older it then
     waits a further 50 ms.
   - Zeroes `GEVNTADR`/`GEVNTSIZ`/`GEVNTCOUNT`. Without this, the
     controller would keep DMAing into ABL memory.
3. Sets USBCON to host mode. This matches `phy_exynos_usb_v3p1_config_host_mode()` in Google's driver:
   - `UTMI`: clear `FORCE_BVALID`, `FORCE_VBUSVALID`, `FORCE_SUSPEND` and
     `FORCE_SLEEP`; set `DP_PULLDOWN` and `DM_PULLDOWN`.
   - `HSP`: clear `VBUSVLDEXTSEL` and `VBUSVLDEXT`.
   - `LINK_PORT`: set `SEL_OCD_U2/U3` (the DT has `use_io_for_ovc=0`), clear
     `SET_OCD_U2/U3` so no over-current is reported, and set
     `HOST_U3_PORT_DISABLE` when only USB 2.0 is wanted (the default).
   - The original values are saved and restored at ExitBootServices.
4. `GCTL.PRTCAPDIR = host`. On DWC_usb3, and on DWC_usb31 older than
   1.90a, `GCTL.CORESOFTRESET` is pulsed for 100 ms first. Linux
   `__dwc3_set_mode()` uses the same version gate.
5. Programs the host globals the same way as Google's `dwc3-exynos.c`:
   - `GSBUSCFG0`: INCR16 bursts (plus INCR8 and INCR4 on 1.80a–1.90a),
     undefined-length bursts off, AXI REQINFO `0x2222`.
   - `GUCTL`: `USBHSTINAUTORETRYEN`, `SPRSCTRLTRANSEN`, `DTOUT=0x7FF`.
     `REFCLKPER` is 52 ns (19.2 MHz) on 1.80a–1.90a.
   - `GFLADJ` (1.80a–1.90a only): `240MHZDECR=12`, `PLS1`, `LPM_SEL`,
     `SDBND_SEL`. Unlike Google's driver, this one leaves the 30 MHz
     FLADJ field as it finds it.
   - `GCTL.SOFITPSYNC=0`.
   - PHY `SUSPHY` stays 0.
   - Settings it skips: SuperSpeed link tweaks (`LLUCTL`, `LSKIPFREQ`,
     `BU31RHBDBG`, `GUCTL1.IP_GAP`).
6. Checks that the xHCI `CAPLENGTH`/`HCIVERSION` values look sane.
7. **VBUS**. The driver has no depex on the VBUS protocol. If
   `gTensorG2UsbVbusProtocolGuid` is already installed, it calls
   `SetVbus(TRUE)` and waits 100 ms. Otherwise it registers a protocol
   notify and turns VBUS on when the protocol appears. If the call returns
   `EFI_NOT_READY` (no port partner yet), it retries every second. Any
   other error is logged and the driver carries on.
8. Calls `RegisterNonDiscoverableMmioDevice(NonDiscoverableDeviceTypeXhci,
   NonCoherent, NULL, …, 0x11210000, 0x10000)`. From there the generic
   stack takes over: NonDiscoverablePciDeviceDxe, XhciDxe, UsbBusDxe and
   the class drivers.
9. **ExitBootServices** (TPL_CALLBACK, which runs after XhciDxe's
   TPL_NOTIFY halt handler):
   - Turns VBUS off with `SetVbus(FALSE)`.
   - Makes sure the xHC is halted.
   - Sets `PRTCAPDIR = device` with `RUN_STOP` still 0.
   - Restores the saved USBCON registers, so the OS finds the state ABL
     left.

### VBUS and the cable

A phone does not normally put 5 V on its port. In host mode VBUS comes from
the TensorG2UsbVbus protocol, which is produced by a separate board driver
(charger OTG boost plus Type-C port controller source role).

If that protocol is missing or fails, a bus-powered device gets no power.
In that case you need one of these:
- a USB-C hub that is externally powered, or
- an OTG Y-cable that injects power.

Even then, a Type-C device or hub may not turn on its data path unless the
phone's port controller presents Rp. That is the VBUS driver's job.

SuperSpeed is disabled by default. Two reasons:
- The Type-C controller picks the lane orientation.
- The combo PHY needs a calibration sequence that is not implemented.

USB 3 devices fall back to High-Speed.

## Dwc3UsbDeviceDxe: device mode (EFI_USBFN_IO_PROTOCOL)

This driver produces the standard UEFI `EFI_USBFN_IO_PROTOCOL` (USB Function
I/O). A device-side class application uses it, for example the Pixel 7a USB
mass storage app (`Platform/Google/Pixel7aPkg/Application/UsbMassStorageApp`),
which exposes UFS to a PC. Fastboot and EmbeddedPkg's `USB_DEVICE_PROTOCOL`
are no longer supported. The full contract is in
[`../Dwc3UsbDeviceDxe/README.md`](../Dwc3UsbDeviceDxe/README.md).

- **At load:** stops ABL's controller and detaches its event buffers (the
  same steps as host step 2), then installs the protocol. It does not depend
  on TensorG2UsbDxe.
- **`StartController`:**
  - device-side soft reset;
  - USBCON device settings: `FORCE_BVALID`, `FORCE_VBUSVALID` and
    `VBUSVLDEXT(SEL)`, matching what ABL and the downstream PHY driver
    program;
  - event buffer 0, interrupt masked;
  - `DCFG` set to High-Speed with no LPM;
  - EP0 bring-up: `DEPSTARTCFG`, then `DEPCFG`/`DEPXFERCFG` on physical
    endpoints 0 and 1.

  The port stays disconnected.
- **`ConfigureEnableEndpoints`:** keeps a copy of the caller's descriptors,
  arms SETUP and sets `RUN_STOP`.
- **Host `SET_CONFIGURATION`:** `DEPSTARTCFG`, `DEPCFG` and `DEPXFERCFG` for
  the bulk endpoints of the selected configuration.
- **Polling:** there is no timer and no interrupt. Events are drained in
  `EventHandler()`, which returns one message per call.
- **EP0:**
  - The driver answers the chapter 9 standard requests itself, including
    strings from `GetDeviceInfo` and the device qualifier.
  - Class and vendor requests go to the caller as `EfiUsbMsgSetupPacket`.
    The caller answers with `Transfer` on EP0, or a stall.
  - The status stage of a device-to-host request runs automatically. A
    no-data or host-to-device request waits for the caller's
    `Transfer(0, Tx, 0)`.
- **Bulk:**
  - One transfer per endpoint, of up to 16 MiB. Each transfer is a short
    chain of TRBs (`CHN` … `LST|IOC`) plus, when needed, a padding TRB for
    OUT or a ZLP TRB for IN.
  - Completes on a short packet or on full length.
  - Buffers from `AllocateTransferBuffer` are uncached and used directly.
    Other buffers go through `DmaMap`.
- **Not supported:** SuperSpeed, LPM/BOS, interrupt and isochronous
  endpoints, interrupts. `DetectPort` cannot tell SDP from CDP.

Do not build this driver together with TensorG2UsbDxe; both take over the
same controller.

## Platform integration

Memory map: map `0x11210000` (64 KiB) and `0x11200000` (4 KiB) as device
memory.

Host (`ENABLE_USB_HOST`):
```
[Components]
  Silicon/Google/TensorG2Pkg/Drivers/TensorG2UsbDxe/TensorG2UsbDxe.inf {
    <LibraryClasses>
      NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  }
  MdeModulePkg/Bus/Pci/NonDiscoverablePciDeviceDxe/NonDiscoverablePciDeviceDxe.inf   # once, shared with UFS
  MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf
  MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf
  MdeModulePkg/Bus/Usb/UsbMouseAbsolutePointerDxe/UsbMouseAbsolutePointerDxe.inf
[LibraryClasses]  (if the platform does not already have them)
  UefiUsbLib|MdePkg/Library/UefiUsbLib/UefiUsbLib.inf
  DxeServicesTableLib, ReportStatusCodeLib, TimerLib, HiiLib (+ UefiHiiServicesLib)
```
Mass storage also needs DiskIoDxe, PartitionDxe and FatPkg EnhancedFatDxe.
In the FDF, add an `INF` line for each component above.

Device (`ENABLE_USB_DEVICE`, mutually exclusive with host):
```
[Components]
  Silicon/Google/TensorG2Pkg/Drivers/Dwc3UsbDeviceDxe/Dwc3UsbDeviceDxe.inf {
    <LibraryClasses>
      DmaLib|EmbeddedPkg/Library/NonCoherentDmaLib/NonCoherentDmaLib.inf
      DxeServicesTableLib|MdePkg/Library/DxeServicesTableLib/DxeServicesTableLib.inf
      FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  }
  # plus a UsbFnIo consumer, e.g.
  Platform/Google/Pixel7aPkg/Application/UsbMassStorageApp/UsbMassStorageApp.inf
```
`TensorG2.dsc.inc` already contains the driver block. The platform must
provide a DXE `HobLib`. The serial number comes from the `gFdtHobGuid` DTB.

## Constants that should become PCDs

These are `#define`s in `TensorG2Usb.h` and `Dwc3UsbDevice.h`, because this
work could not edit the DEC. They should move to `TensorG2Pkg.dec`:

| PCD | Type | Default |
|---|---|---|
| `PcdUsbDwc3Base` | UINT64 | `0x11210000` |
| `PcdUsbDwc3Size` | UINT32 | `0x10000` |
| `PcdUsbPhyConBase` | UINT64 | `0x11200000` (0 = do not touch) |
| `PcdUsbHostUsb2Only` | BOOLEAN | TRUE |
| `PcdUsbDmaCoherent` | BOOLEAN | FALSE |
| `PcdUsbVbusSettleUs` | UINT32 | 100000 |
| `PcdUsbVbusRetryPeriodMs` | UINT32 | 1000 |
| `PcdUsbRestoreDeviceModeOnExit` | BOOLEAN | TRUE |
| `PcdUsbDeviceVendorId` / `PcdUsbDeviceProductId` | UINT16 | `0x0525` / `0xA4A5` (Linux File-backed Storage Gadget, development use) |

## Untested and open risks

- **S2MPU at `0x11070000`:** if ABL leaves the stage-2 MPU in front of USB
  in deny mode for DRAM outside its own buffers, all DMA fails.
- **DCTL.CSFTRST:** does it complete with the SuperSpeed PIPE clock in
  whatever state ABL left? There is a timeout, and the error path puts the
  controller back into device mode.
- **USB 2.0-only switch:** it is unknown whether
  `LINK_PORT.HOST_U3_PORT_DISABLE` takes effect without an Exynos
  `LINK_SW_RST`, which is not done here.
- **Reference clock:** the DT says 19.2 MHz, but the SoC oscillator is
  24.576 MHz. If the reference clock is different, `GUCTL.REFCLKPER` and
  `GFLADJ` are wrong.
- **ABL DMA before DXE:** ABL's device controller keeps DMAing into ABL
  memory until one of these drivers runs. PrePi should ideally clear
  `DCTL.RUN_STOP` early, or keep ABL's reserved memory unused.
