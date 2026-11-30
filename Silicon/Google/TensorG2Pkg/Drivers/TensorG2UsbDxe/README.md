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

## Dwc3UsbDeviceDxe: device mode for fastboot

It produces EmbeddedPkg's `USB_DEVICE_PROTOCOL`.

- **At load:** it stops ABL's controller and detaches its event buffers
  (the same steps as host step 2). Then it installs the protocol.
- **On `Start()`:**
  - Device-side soft reset.
  - USBCON device settings: `FORCE_BVALID`, `FORCE_VBUSVALID` and
    `VBUSVLDEXT(SEL)`, which match what ABL and the downstream PHY driver
    program.
  - Event buffer 0 polled with the interrupt masked; `DCFG` set to
    High-Speed.
  - EP0 bring-up: `DEPSTARTCFG`, then `DEPCFG` and `DEPXFERCFG` on
    physical endpoints 0 and 1.
  - A SETUP TRB is armed, then `RUN_STOP` is set.
- **Polling:** a 1 ms timer at TPL_CALLBACK drains the events.
- **EP0:**
  - Standard requests are handled (GET_DESCRIPTOR device, config, string 0
    and qualifier; SET_ADDRESS; SET/GET_CONFIGURATION; GET_STATUS;
    SET/GET_INTERFACE; ENDPOINT_HALT).
  - Everything else gets a stall, as do OUT data stages.
  - Status phases start on `XferNotReady(Control Status)`.
  - A ZLP is added when the IN reply is shorter than wLength and ends on a
    packet boundary.
- **Bulk endpoints:** one bulk IN and one bulk OUT, taken from
  configuration 1.
  - Each transfer is a single TRB with LST set, through uncached DmaLib
    bounce buffers.
  - OUT transfers are one packet while a command is expected.
  - After a received `download:%08x`, OUT transfers are sized to the
    announced byte count (at most 1 MiB each). This handles a download
    that ends on a 512-byte boundary with no ZLP from the host.
- **Not supported:**
  - SuperSpeed and LPM.
  - Sending a ZLP after a bulk IN that is an exact multiple of 512 bytes.
  - More than one endpoint pair.
  - Interrupts.

Do not build this driver together with TensorG2UsbDxe; both drivers take
over the same controller. Two more requirements:
- The platform must list Dwc3UsbDeviceDxe **before**
  FastbootTransportUsbDxe in the FDF. The transport looks up the protocol
  once, at load.
- AndroidFastbootApp also needs a `FASTBOOT_PLATFORM_PROTOCOL` producer,
  which is not part of this work.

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
  }
  EmbeddedPkg/Drivers/AndroidFastbootTransportUsbDxe/FastbootTransportUsbDxe.inf
  EmbeddedPkg/Application/AndroidFastboot/AndroidFastbootApp.inf
```
The host `fastboot` tool matches the interface class (0xFF/0x42/0x03), so
the EmbeddedPkg default VID/PID (`0xF00D`/`0xBEEF`) work. A platform can set
`PcdAndroidFastbootUsbVendorId`/`ProductId` if it has IDs of its own.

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
| `PcdUsbDevicePollPeriodUs` | UINT32 | 1000 |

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
