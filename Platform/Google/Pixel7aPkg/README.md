# Google Pixel 7a (lynx) UEFI firmware

EDK II platform for the Google Pixel 7a (codename *lynx*, Google Tensor G2 /
gs201: 2x Cortex-X1 + 2x Cortex-A78 + 4x Cortex-A55, GICv3, 8 GB LPDDR5).

The firmware is not flashed. The stock Android boot loader (ABL) starts it as
the "kernel" of an Android boot image with `fastboot boot`, the same way it
would start an arm64 Linux `Image`. The firmware then provides UEFI boot and
runtime services, a GOP on the screen that ABL left lit, console input from
the volume keys, SMBIOS, and the ABL device tree as the EFI DT configuration
table. From there it starts the UEFI Shell or an OS loader.

> **Status: nothing in this package has run on a real Pixel 7a yet.**
> Everything below was tested only under QEMU (`-M virt`) with the
> `QEMU_SIM` build variant. Some hardware facts are taken from a Pixel 7
> (same SoC, same ABL family) and from Google's gs201 kernel sources. Treat
> the hardware build as a first bring-up image. Each assumption about the
> phone is a PCD that you can retune (see below).

## Contents

| Path | What it is |
|---|---|
| `Pixel7a.dsc`, `Pixel7a.fdf` | Platform description and flash layout. The FD is an arm64 Image. |
| `Pixel7aPkg.dec` | PCDs, GUIDs, and the `FrameBufferFlushLib` library class. |
| `PrePi/` | Relocatable PrePi forked from ArmVirtPkg/PrePi. It parses DRAM, carveouts and the framebuffer, places the UEFI region, and builds the HOBs and the MMU map from one table. |
| `Library/FrameBufferSerialPortLib/` | `SerialPortLib` that draws DEBUG text on the framebuffer. It works before the MMU is on, in PrePi, and in DXE. |
| `Library/FrameBufferFlushLib/` | Arms the DECON0 TE-driven panel refresh (command-mode DSI panel). Also contains a Null version. |
| `Drivers/SimpleFbDxe/` | GOP on the boot framebuffer: a native linear mode plus a scaled Blt-only console mode. |
| `Drivers/VolumeKeyDxe/` | Simple Text Input (Ex) from the volume keys, merged into ConIn. |
| `Drivers/Pixel7aSmbiosDxe/` | SMBIOS types 0/1/2/3/4/7/16/17/19/32. |
| `Drivers/Pixel7aPlatformDxe/` | Installs EFI_RT_PROPERTIES_TABLE and persists UEFI variables to `\NvVars` on a FAT volume. |
| `AcpiTables/`, `Library/DtbFromHobLoaderLib/` | ACPI tables and the DtPlatformDxe DTB loader (DT/ACPI selection); see `AcpiTables/INTEGRATION.md`. |
| `Application/UsbMassStorageApp/` | USB mass-storage gadget exposing the UFS LUNs (`ENABLE_USB_DEVICE` builds). |
| `Tools/build.sh` | Builds the firmware. |
| `Tools/mkbootimg.sh` | Wraps the FD into an Android boot image (v4 or v2, legacy LZ4). |
| `Tools/qemu/` | QEMU smoke-test runner and a generator for a test DTB with dense carveouts. |

The SoC pieces are in `Silicon/Google/TensorG2Pkg`, which `Pixel7a.dsc` /
`Pixel7a.fdf` include at the end and inside the DXE FV: the Exynos UART
`SerialPortLib`, the watchdog library and driver, and UFS glue.

## Building

Prerequisites: an `aarch64-linux-gnu-` GCC cross compiler, the EDK II
BaseTools prerequisites (python3, make, gcc), and initialized submodules.

```sh
Platform/Google/Pixel7aPkg/Tools/build.sh                    # DEBUG, hardware
Platform/Google/Pixel7aPkg/Tools/build.sh -b RELEASE         # RELEASE, hardware
Platform/Google/Pixel7aPkg/Tools/build.sh -D QEMU_SIM=TRUE   # QEMU smoke test
```

Output: `Build/Pixel7a/<TARGET>_GCC/FV/PIXEL7A.fd` (4 MB; QEMU_SIM builds go to
`Build/Pixel7aQemu/` so they never overwrite the phone image).
`build.sh` is a thin wrapper around:

```sh
source edksetup.sh
export GCC_AARCH64_PREFIX=aarch64-linux-gnu-
build -a AARCH64 -t GCC -b DEBUG -p Platform/Google/Pixel7aPkg/Pixel7a.dsc
```

Build defines (`-D NAME=VALUE`):

| Define | Values | Effect |
|---|---|---|
| `DEBUG_OUTPUT` | `FRAMEBUFFER` (default on hardware), `UART`, `PL011` (default with `QEMU_SIM`), `NONE` | Where `DEBUG()` output goes. `UART` uses the Exynos USI UART at 0x10A00000 (needs `fastboot oem uart enable` and a SBU debug cable). |
| `QEMU_SIM` | `FALSE` / `TRUE` | Builds for `qemu-system-aarch64 -M virt,gic-version=3`: PL011 at 0x09000000, GICv3 at 0x08000000/0x080A0000, no framebuffer, no SoC MMIO (watchdog/GPIO/DECON PCDs set to 0). |
| `QEMU_FB` | `FALSE` / `TRUE` | With `QEMU_SIM`: emulates the boot framebuffer in QEMU RAM at 0x7E000000 (1080x2400). |
| `QEMU_KEYS` | `FALSE` / `TRUE` | With `QEMU_SIM`: points the volume-key GPIO registers at QEMU RAM (0x7F000044 / 0x7F0000E4) so that you can simulate key presses with the Shell `mm` command. |
| `ENABLE_UFS` | `TRUE` (default on hardware) / `FALSE` | Adds NonDiscoverablePciDeviceDxe, UfsPciHcDxe, UfsPassThruDxe (with the UFS HC platform protocol v4 quirks), ScsiBus and ScsiDisk, plus the TensorG2Pkg UFS glue. The glue only attaches when the bootloader left the UFS link up. Experimental. |
| `ENABLE_USB_HOST` | `TRUE` (default on hardware) / `FALSE` | DWC3 in host mode: XhciDxe, UsbBusDxe, keyboard, mouse/touch, mass storage and USB Ethernet (CDC-ECM, CDC-NCM, RNDIS) class drivers, and UsbVbusDxe, which makes the phone source 5 V on the USB-C port (MAX77759 + external OTG boost) so bus-powered devices work through a plain OTG adapter. |
| `ENABLE_USB_DEVICE` | `FALSE` (default) / `TRUE` | DWC3 in device mode (EFI_USBFN_IO_PROTOCOL) plus `UsbMassStorageApp`, which exposes the UFS LUNs to a PC as USB mass storage. Mutually exclusive with `ENABLE_USB_HOST` (which it turns off by default) and requires `ENABLE_UFS`. |
| `NETWORK_ENABLE` | follows `ENABLE_USB_HOST` | NetworkPkg: IPv4/IPv6, PXE and HTTP(S) boot over USB Ethernet. TLS (HTTPS) needs an entropy source: RngDxe uses RNDR or SMCCC TRNG when present, otherwise HTTPS fails and plain HTTP still works. |
| `PMIC_RTC` | `TRUE` (default on hardware) / `FALSE` | Real-time clock from the S2MPG12 PMIC through ACPM (`S2mpgRealTimeClockLib`); `FALSE` uses EmbeddedPkg's VirtualRealTimeClockLib. At OS runtime the PMIC is never touched: GetTime is served from the last reading plus the generic timer and SetTime is unsupported (advertised in EFI_RT_PROPERTIES_TABLE). |
| `PREFER_ACPI` | `FALSE` (default) / `TRUE` | Default hardware description handed to the OS: the bootloader's device tree, or the ACPI tables in `AcpiTables/`. Changeable in *Device Manager → O/S Hardware Description Selection* (that choice is read before file systems appear, so it does not survive a reboot; use this define to make it stick). |

## Packaging and booting on the phone

```sh
Platform/Google/Pixel7aPkg/Tools/mkbootimg.sh            # -> Build/Pixel7a/DEBUG_GCC/FV/boot.img
fastboot boot Build/Pixel7a/DEBUG_GCC/FV/boot.img
```

* The phone's boot loader must be **unlocked**. `fastboot boot` does not
  flash anything: rebooting returns to Android.
* By default `mkbootimg.sh` builds a **header v4** image like the stock lynx
  one: kernel only, no ramdisk, no DTB. ABL takes the DTB from the flashed
  `vendor_kernel_boot` and `dtbo` partitions. `--header-version 2 --dtb FILE`
  builds a v2 image with a DTB and an empty ramdisk for other boot loaders.
* The kernel field is compressed as a **legacy LZ4 frame** (`lz4 -l -12`,
  magic `02 21 4C 18`) by default, like the stock kernel. Reportedly the
  Pixel 7 ABL drops back to fastboot when it gets a modern LZ4 frame.
  `--compress none` stores the raw Image; that is untested on hardware.
* `mkbootimg.sh` works around Debian's `mkbootimg` package, which imports a
  missing `gki` module.

What you should see on the phone: DEBUG text on the screen from PrePi and
DXE, then the TianoCore boot UI or the UEFI Shell, which is the default boot
option when nothing else is bootable. Hold or press the volume keys to
navigate (see Input below). The watchdog that ABL leaves armed is stopped in
PrePi, so an idle firmware should not reset the phone.

## Testing in QEMU (what has actually been run)

```sh
Platform/Google/Pixel7aPkg/Tools/build.sh -D QEMU_SIM=TRUE
# QEMU's own DTB, firmware entered at EL2:
qemu-system-aarch64 -M virt,gic-version=3,virtualization=on -cpu max -m 4G \
    -nographic -kernel Build/Pixel7aQemu/DEBUG_GCC/FV/PIXEL7A.fd
# Pixel-like carveouts (12 /reserved-memory nodes, /memreserve/), 2 NUMA
# memory nodes, entered at EL2 or at EL1:
Platform/Google/Pixel7aPkg/Tools/qemu/run-qemu.sh --test-dtb --numa
Platform/Google/Pixel7aPkg/Tools/qemu/run-qemu.sh --test-dtb --el1
```

Verified results:

* The Shell is reached at EL2 (`virtualization=on`, PSCI over SMC) and at
  EL1 (`virtualization=off`, PSCI over HVC). `ver`, `memmap`, `smbiosview`
  and `reset -s` work. QEMU loads the image at 0x40200000, which is not its
  link address, so this also exercises self-relocation.
* With the test DTB, `memmap` shows the `no-map` ranges as holes. Reserved
  ranges show as `Reserved`, the `reusable` CMA pool as `BS_Data`, and the
  `/memreserve/` entry as `Reserved`. Reading a `no-map` address from the
  Shell (`mm 0x50000000`) takes a **translation fault**, which proves that it
  is not mapped.
* Two `/memory` nodes (`--numa`) are both parsed. QEMU always regenerates
  `/memory` itself, so a hole *between* banks cannot be emulated.
* `QEMU_FB=TRUE` + `DEBUG_OUTPUT=FRAMEBUFFER`: screenshots of guest RAM taken
  with `pmemsave` show the debug console scrolling. They also show it
  stopping when GraphicsConsole takes over, and the Shell on the scaled GOP
  mode. With `--test-dtb --fb`, the DT `simple-framebuffer` node, which is
  at a different address than the PCD default, is used and reserved.
* `QEMU_KEYS=TRUE`: simulated presses are picked up by ConSplitter. A long
  vol-up press and a vol-up+vol-down chord each produce Enter.
* A DTB that lies *inside* a `no-map` carveout still boots to the Shell,
  because the DTB is copied before the MMU is enabled.
* A `/reserved-memory` node without `#size-cells` stops with
  `PrePi: /reserved-memory lacks #address-cells/#size-cells, cannot locate
  carveouts`.
* A DT framebuffer that overlaps a `no-map` carveout is reported as `NOT
  USED` and is not mapped. A `simple-framebuffer` node with an unsupported
  format is skipped, and the PCD framebuffer is used instead.
* Deliberate faults go through the PrePi vector table and are reported. One
  was a `no-map` read after the MMU was enabled, at EL2; the other was a
  `brk` before the HOB list existed, at EL1. Example output:
  `*** PrePi: unexpected synchronous exception from current EL/SPx at EL2 ***`
  followed by `ESR 0x96000006 (EC 0x25)  ELR 0x40213684  FAR 0x50000000 ...`.

## Boot and memory design

### Entry

`Pixel7a.fdf` starts with a 64-byte arm64 Image header. The first
instruction is `adr x1, .`; then comes `b <FV>`. The header has
`text_offset` = 0, `image_size` = FD size (4 MB), and `flags` = 0xA: little
endian, 4 KB pages, "may be placed anywhere in physical RAM". A 64 KB slack
area that serves as PrePi's temporary stack follows the header, then the
FV with PrePi and the LZMA-compressed DXE FV.

`PrePi/AArch64/ModuleEntryPoint.S` does the following, in order:

1. Masks interrupts and installs the PrePi exception vectors
   (`AArch64/ExceptionVectors.S`) in VBAR_EL2 or VBAR_EL1. An unexpected
   exception in PrePi, or in the DXE core before CpuDxe takes over, prints
   ESR, ELR, FAR and SPSR on the debug console (framebuffer or serial) from
   a private stack, then halts. Without this, the CPU would jump into the
   boot loader's stale vector table.
2. Normalises the exception-level state, like Linux `init_el2`:
   * **At EL2:** `HCR_EL2` = RW | TGE (E2H = 0, no stage 2, no traps);
     `SCTLR_EL2` = RES1 bits with only the I-cache bit kept (MMU, D-cache,
     WXN, EE and alignment checks off); `CNTVOFF_EL2` = 0; `CNTHCTL_EL2`
     gives EL1 access to the physical counter and timer.
   * **At EL1:** `SCTLR_EL1.WXN/EE/E0E` are cleared.
   * Only after this is FP/SIMD enabled (`ArmEnableVFP`), because the
     `CPTR_EL2` layout depends on E2H.
3. Checks the Image magic and that the load address is 4 KB aligned.
4. Patches `PcdFdBaseAddress` / `PcdFvBaseAddress` and applies its own
   PE/COFF relocations, exactly as ArmVirtPkg does.
5. Calls `PrePiDiscoverMemory (x0 = DTB, image base)` on the temporary
   stack, with the MMU off.
6. Switches to the stack at the top of the chosen UEFI region.

Entry works at EL2 (pKVM, expected on the phone) and at EL1.

`Pixel7a.dsc` refuses to build if `FD_SIZE` or `FD_HEADER_SIZE` change
without the Image header bytes in `Pixel7a.fdf` being updated.

### Memory discovery (`PrePi/MemoryLayout.c`)

The first thing `PrePiDiscoverMemory()` does is stop the SoC watchdogs
(`ExynosWdtDisableAll()`). It then parses the DTB that x0 points to. It
never uses a fixed copy area, so DTBs of hundreds of KB are fine.

* **DRAM**: every node with `device_type = "memory"` (or named
  `memory@...`) and every `reg` tuple in it, using the root
  `#address-cells` / `#size-cells`. Ranges are shrunk to page boundaries.
* **`/memreserve/`**: treated as reserved (mapped).
* **`/reserved-memory`**: every child with `reg`. As in Linux
  (`__reserved_mem_check_root`), the node must have its own
  `#address-cells` and `#size-cells`, equal to the root ones; otherwise
  PrePi stops with a fatal message, because no-map carveouts could not be
  located. Non-empty `ranges` are translated.
  * `no-map` children become **NoMap**.
  * `reusable` children become **Reusable** (CMA pools).
  * All other children become **Reserved**.
  * Carveouts are grown to page boundaries.
  * Children without `reg` (dynamically placed pools) are skipped.
  * `status = "disabled"` is ignored, so disabled entries are still honoured.
  * Some conditions are fatal, because silently dropping a secure carveout
    could cause an SError later:
    * a `no-map` child whose `reg` is empty, is not a whole number of
      tuples, or contains a zero size;
    * more carveouts than fit in the 256-entry table.
  * Malformed mapped or reusable children are counted and skipped.
* **Running image** (FD), **DTB**, and **initrd** (`/chosen
  linux,initrd-*`).
* **Framebuffer**: the first usable DT `simple-framebuffer` node (with
  `reg`, or with a `memory-region` phandle) when `PcdFrameBufferPreferDt` is
  set. Unusable nodes are skipped. If there is no usable node, the PCDs are
  used. On the Pixel 7 family the ABL framebuffer is *not* in
  `/reserved-memory`, so UEFI reserves it itself.
  * If the framebuffer overlaps a `no-map` carveout (other than one that is
    exactly the framebuffer) or the running image, no framebuffer is used
    at all. It is then neither mapped nor cache-invalidated, and the log
    says `FB ... NOT USED`.
* **Peripheral window**: `PcdPeripheralWindowBase/Size`,
  0x10000000-0x7FFFFFFF on hardware. Every MMIO block the port touches is
  above 0x10000000. Keeping 0-0x0FFFFFFF unmapped makes NULL dereferences
  fault and keeps boot ROM and secure SRAM out of the map. QEMU_SIM uses
  0-0x3FFFFFFF.

All of this is folded into one table of non-overlapping regions, using this
precedence:

```
FrameBuffer > Firmware(FD) > NoMap > Reserved > Reusable > SystemMemory(DRAM) > Device(window) > none
```

The **UEFI permanent region** (`PcdSystemMemoryUefiRegionSize`, 64 MB, which
holds the HOBs, the stack and the early DXE heap) goes in the *highest*
SystemMemory range that ends at or below `PcdUefiRegionMaxAddress` (4 GB).
That range must not overlap the DTB or the initrd; every carveout, the FD and
the framebuffer are already excluded by class. The region is 2 MB aligned
when possible. Before it is written with the caches off, it and the
framebuffer are invalidated by VA, so that stale lines left by the boot
loader cannot be written back over our data.

### HOBs and MMU map (`PrePi/MemoryInit.c`)

The HOBs and the MMU map are both generated from the same region table, so
they cannot disagree:

| Class | HOBs | MMU |
|---|---|---|
| SystemMemory | `SYSTEM_MEMORY` (tested) | Normal WB |
| Reusable | `SYSTEM_MEMORY` + allocation `EfiBootServicesData` | Normal WB |
| Firmware (FD) | `SYSTEM_MEMORY` + allocation `EfiBootServicesData` | Normal WB |
| Reserved / memreserve | `MEMORY_RESERVED` (WB capable), so `EfiReservedMemoryType` | Normal WB |
| FrameBuffer | `MEMORY_RESERVED` if in DRAM, otherwise MMIO; UC/WC only | Normal non-cacheable (write-combining) |
| NoMap | **nothing** | **not mapped** |
| Device window | nothing (drivers add GCD MMIO themselves) | Device-nGnRE |

No-map ranges are deliberately *not* described as reserved memory. If they
were, the DXE core would apply its NX policy to them through the CPU arch
protocol, and ArmMmuLib creates a (device) mapping when permissions are set
on an unmapped range. The OS learns about them from the DT anyway.

The FD itself is allocated, so DXE never overwrites it while it still reads
the compressed FV. PrePi then publishes the following:

* The DTB, copied with `FdtOpenInto` into allocated pages with 64 KB of
  slack, as `gFdtHobGuid`. FdtClientDxe and the ACPI/DT selection use it.
  The copy is made **before the MMU is enabled**. From then on only the
  copy is used, which matters because the original may sit in memory the
  MMU map leaves out: a no-map carveout, a page shared with one, or memory
  outside `/memory`.
* `gArmMpCoreInfoGuid`, built from `/cpus` of the copy. Only CPUs with no
  `status` or with `okay`/`ok` are counted. ArmPsciMpServicesDxe uses it.
* `gPixel7aFrameBufferInfoHobGuid`, with the framebuffer geometry and the
  shared debug-console state.
* The usual FV, stack, CPU and memory-type-information HOBs.

### Device tree handed to the OS

EmbeddedPkg's DtPlatformDxe (with `DtbFromHobLoaderLib`) installs the DTB copy
as the `EFI_DTB_TABLE_GUID` configuration table when *Device Tree* is
selected (the default), or releases AcpiTableDxe/AcpiPlatformDxe to install
the tables from `AcpiTables/` when *ACPI* is selected; never both. Before the DTB is
published, PrePi deletes `linux,initrd-start`, `linux,initrd-end` and
`kaslr-seed` from `/chosen`:

* The ABL ramdisk memory is handed to UEFI as free memory and is not
  preserved. The Linux EFI stub adds its own initrd properties when given an
  initrd.
* The EFI stub provides a new KASLR seed from `EFI_RNG_PROTOCOL` when one
  exists.

The ABL `bootargs` are left in place. The Linux EFI stub replaces them when
the image is started with load options. `/memreserve/` and `/memory` are
left as they are, because the EFI stub deletes them and uses the UEFI memory
map instead; that map marks the memreserve ranges `EfiReservedMemoryType`,
so they stay protected.

To boot Linux, put an EFI-stub kernel (and an optional initrd) on a FAT
volume and start it from the Shell, for example:
`Image initrd=\initrd.img console=tty0 video=efifb:auto`. Use
`video=efifb:auto` (see Display). Storage is only available once USB or UFS
work, which other packages handle.

The Linux EFI stub turns `EfiReservedMemoryType` with WB attributes into
`nomap` memory. For DT `reserved-memory` regions *without* `no-map` that
Linux expects in its linear map, this can matter. Reusable CMA pools are
reported as boot services data instead (`PcdReusableAsBootServicesData`),
so Linux sees them as RAM and re-applies its own DT reservation.

## Display

* The framebuffer that ABL leaves on screen is at 0xFAC00000: 1080x2400,
  stride 4320 bytes, XRGB8888 with byte 0 = blue. These values were measured
  on a Pixel 7. They are PCDs, and a DT `simple-framebuffer` node overrides
  them.
* The panel is a **DSI command-mode** panel. ABL leaves DECON0 (0x1C240000)
  with its hardware TE trigger masked (`TRIG_CON.HW_TRIG_MASK_DECON`), so
  CPU writes would never reach the panel. `DeconFrameBufferFlushLib` sets
  `SHD_REG_UP_REQ` (`GLOBAL | WIN5`), then sets `TRIG_CON.HW_TRIG_EN` and
  clears `HW_TRIG_MASK_DECON`. The register names come from the gs201 DECON
  CAL in Google's display driver (`samsung/cal_9845/regs-decon.h`,
  `decon_reg_set_trigger()`).
  * Linux unmasks the trigger for one frame and masks it again. We never
    mask it, so DECON refetches the framebuffer and refreshes the panel on
    **every TE pulse with no software involvement**.
  * The trigger is armed by the first debug-console write and when the GOP
    starts. It is re-armed after `Blt()` and at `ExitBootServices()`.
  * As a result, an OS that draws into the GOP framebuffer (efifb, simplefb,
    Windows BasicDisplay) should keep updating the screen after
    ExitBootServices.
  * **This is unverified on a Pixel 7a.** Two assumptions could break it:
    that the trigger stays armed, and that DECON does not clock-gate or enter
    hibernation on its own. If it does not hold, set
    `PcdFrameBufferRefreshHz` and/or `PcdFrameBufferConsoleFlushIntervalMs`
    to re-arm periodically. That fallback only works during boot services:
    after ExitBootServices nothing re-arms it, and the OS's screen would
    freeze until its own display driver takes over.
* **Debug console** (`FrameBufferSerialPortLib`):
  * 8x19 glyphs from MdeModulePkg's GraphicsConsole font, scaled 2x
    (`PcdFrameBufferConsoleScale`).
  * Scrolls a quarter screen at a time.
  * Works with the MMU off.
  * Keeps one cursor shared by PrePi, the DXE core and all drivers, using
    the console state page referenced from the framebuffer HOB.
  * Stops drawing once a GOP client draws (`PcdFrameBufferConsoleYieldToGop`).
  * Runtime drivers get a NULL `SerialPortLib`.
  * Anything printed before PrePi has parsed the DTB (only fatal errors) goes
    to the PCD framebuffer address.
* **GOP** (`SimpleFbDxe`):
  * Mode 0 is the native linear 1080x2400 mode.
  * Mode 1 is a Blt-only 720x1600 mode (`PcdFrameBufferGopVirtualWidth`),
    nearest-neighbour scaled up to the panel. The driver selects it for
    GraphicsConsole and the setup browser, giving 90x84 text with 1.5x glyphs
    instead of 135x126 tiny ones.
  * OS loaders that need a linear framebuffer must select mode 0 (Linux:
    `video=efifb:auto`). Alternatively, build with
    `PcdFrameBufferGopVirtualWidth=0`.

## Input

`VolumeKeyDxe` polls the volume keys every 20 ms. Both are active-low GPIO
data bits: vol-up is `gpa8-5` at 0x180E0044 bit 5, and vol-down is `gpa10-1`
at 0x180D00E4 bit 1. The driver does not reconfigure the pins; it assumes
ABL left them as inputs.

| Gesture | Key |
|---|---|
| vol-up short | Up |
| vol-down short | Down |
| vol-up + vol-down together | Enter |
| vol-up long (≥ 800 ms) | Enter |
| vol-down long | Escape |

The driver produces Simple Text Input and Simple Text Input Ex (including
key notifications, which BDS hotkeys need). It adds its device path to
`ConIn` at EndOfDxe and connects itself, so ConSplitter merges it. A key
held at start-up is ignored until released.

Other key sources, such as the PMIC power key, can be added to
`mKeySources[]` with the `KeyRoleSelect` role (= Enter). Setting a GPIO
register PCD to 0 disables that key, and with no key the driver unloads.

## Other features

**Persistent UEFI variables.** The phone has no UEFI-owned flash, so the
variable store lives in memory (`PcdEmuVariableNvModeEnable`) and
`Pixel7aPlatformDxe` mirrors it to a `\NvVars` file with OvmfPkg's
NvVarsFileLib: the first FAT volume that already holds `\NvVars` is loaded
and becomes the store; otherwise, when a boot option starts, the first FAT
volume with an `\EFI` directory (internal media first, then USB) gets a new
`\NvVars`. Every SetVariable() during boot services schedules a rewrite
(debounced, 0.5 s) and ReadyToBoot flushes. Boot options, BootOrder,
timeouts and similar settings therefore persist; settings that drivers read
before file systems exist (the DT/ACPI choice) and changes an OS makes at
runtime do not. To start fresh, delete `\NvVars`.

**Early USB quiesce.** The bootloader's fastboot gadget is still running when
we start, with its event buffer in memory that UEFI reuses; PrePi halts the
DWC3 and detaches its event buffers right after the watchdogs
(`PcdEarlyDwc3QuiesceBase`, TensorG2Pkg `Dwc3QuiesceLib`).

**Power key.** VolumeKeyDxe also reads the PMIC power key through ACPM
(`S2mpgPowerKeyLib`) and reports it as Enter (`PcdPowerKeyEnable`). Holding
it for several seconds still triggers the PMIC's own hard reset.

**EFI_RT_PROPERTIES_TABLE** (from `Pixel7aPlatformDxe`) tells the OS that
SetTime, the wakeup timer calls and the capsule services are unavailable at
runtime.


* **MP**: ArmPsciMpServicesDxe, with CPUs taken from DT `/cpus` (on lynx,
  8 CPUs with MPIDR 0x000..0x700).
* **SMBIOS** 3.7:
  * Types 0, 1, 2, 3, 32: Google / Pixel 7a / lynx. The serial number comes
    from the DT root `serial-number` property if there is one.
  * Type 4: Tensor G2, with the core count from DT and MIDR from the boot
    CPU.
  * Type 7: caches from the boot CPU's CLIDR/CCSIDR. The other core types
    differ.
  * Types 16, 17, 19: memory from the DT `/memory` nodes, as LPDDR5.
* **RNG**: RngDxe with SMCCC TRNG (ArmTrngLib) and FEAT_RNG (BaseRngLib).
  The protocol is only installed if one of them is detected at run time.
* **RTC**: VirtualRealTimeClockLib, which keeps no real time across boots.
* **Variables**: emulated in RAM (`PcdEmuVariableNvModeEnable`) and lost at
  reset.
* **Reset / power off**: PSCI over SMC (ArmPsciResetSystemLib). In QEMU_SIM
  builds the conduit is read from the DT.
* **Boot**: ArmPkg PlatformBootManagerLib. The UEFI Shell is a registered
  boot option and the default one.

## PCDs to retune

All are in `Pixel7aPkg.dec` (gPixel7aPkgTokenSpaceGuid) unless noted.
Override them in `Pixel7a.dsc` or with `--pcd` on the build command line.

| PCD | Default | Meaning |
|---|---|---|
| `PcdFrameBufferEnable` | TRUE (FALSE in QEMU_SIM) | Use the boot framebuffer at all. |
| `PcdFrameBufferPreferDt` | TRUE | A DT `simple-framebuffer` overrides the values below. |
| `PcdFrameBufferBase` | 0xFAC00000 | Framebuffer address (Pixel 7 value). |
| `PcdFrameBufferWidth` / `Height` | 1080 / 2400 | Resolution. |
| `PcdFrameBufferPixelsPerScanLine` | 1080 | Stride in pixels. |
| `PcdFrameBufferPixelFormat` | 1 | 0 = RGBX, 1 = BGRX (a8r8g8b8). |
| `PcdFrameBufferConsoleScale` | 2 | Debug console glyph scale. |
| `PcdFrameBufferConsoleFgColor` / `BgColor` | 0xE0E0E0 / 0 | Debug console colours. |
| `PcdFrameBufferConsoleYieldToGop` | TRUE | Stop debug text once the GOP is in use. |
| `PcdFrameBufferConsoleFlushIntervalMs` | 0 | 0 = arm the display once; N = re-arm every N ms (fallback). |
| `PcdDeconBase` | 0x1C240000 (0 in QEMU_SIM) | DECON0 base; 0 = no flush. |
| `PcdDeconFlushTimeoutUs` | 50000 | Bounded wait for the shadow update. |
| `PcdFrameBufferRefreshHz` | 0 | SimpleFbDxe periodic re-arm (fallback). |
| `PcdFrameBufferGopVirtualWidth` | 720 | Scaled console GOP mode width; 0 = native only. |
| `PcdPeripheralWindowBase` / `Size` | 0x10000000 / 0x70000000 (0 / 0x40000000 in QEMU_SIM) | Region mapped as device memory. |
| `PcdUefiRegionMaxAddress` | 0x100000000 | Highest end address of the UEFI region. |
| `PcdReusableAsBootServicesData` | TRUE | Report `reusable` carveouts as BS data instead of reserved. |
| `PcdVolumeUpGpioDataReg` / `Bit` | 0x180E0044 / 5 | vol-up GPIO (0 = none). |
| `PcdVolumeDownGpioDataReg` / `Bit` | 0x180D00E4 / 1 | vol-down GPIO (0 = none). |
| `PcdVolumeKeyLongPressMs` | 800 | Long-press threshold. |
| `gArmTokenSpaceGuid.PcdGicDistributorBase` | 0x10400000 | GICv3 distributor. |
| `gArmTokenSpaceGuid.PcdGicRedistributorsBase` | 0x10440000 | GICv3 redistributors (stride 0x20000, detected). |
| `gArmTokenSpaceGuid.PcdArmArchTimer*IntrNum` | 29 / 30 / 27 / 26 | Secure / non-secure / virtual / hyp timer PPIs. The frequency comes from CNTFRQ. |
| `gArmTokenSpaceGuid.PcdMonitorConduitHvc` | FALSE | PSCI conduit (SMC). |
| `gArmPlatformTokenSpaceGuid.PcdSystemMemoryUefiRegionSize` | 64 MB | UEFI permanent region. |
| `gTensorG2PkgTokenSpaceGuid.PcdExynosWdtBase` / `Cl1Base` | 0x10060000 / 0x10070000 | Watchdogs stopped in PrePi (TensorG2Pkg). |

## Known gaps and uncertainties

* **Untested on hardware.** The following are only assumptions: the
  load-address alignment that ABL uses (≥ 4 KB is required), whether ABL
  accepts this image at all (legacy LZ4, v4 header, `text_offset` 0), the
  DECON trigger behaviour on lynx, the volume-key GPIO levels, and SMC PSCI
  reset from EL2.
* GraphicsConsole and Shell text in the scaled mode is still small (8x19
  glyphs shown at 1.5x).
* No touchscreen, no USB (handled elsewhere), no persistent variables, and
  no real-time clock.
* The serial terminal is disabled in `DEBUG_OUTPUT=FRAMEBUFFER` builds
  (SerialDxe gets a NULL `SerialPortLib`). There is nothing to type on
  anyway.
* SMBIOS speed and cache figures are nominal or boot-CPU-only.
* Mapped (non-no-map) `/reserved-memory` regions are reported as
  `EfiReservedMemoryType`. The Linux EFI stub then treats them as `nomap`,
  i.e. outside the linear map. This keeps firmware off them, but a Linux
  driver that expects such a region in its linear map may be affected.
  Reusable pools are reported as boot services data
  (`PcdReusableAsBootServicesData`) to avoid that for CMA.
* Anything printed before PrePi has validated the DTB and the framebuffer
  (only fatal messages) goes to the PCD framebuffer address unchecked.
* Drawing before the MMU is on uses uncached writes and is slow. Only
  PrePi's own messages are affected.
* `/chosen/rng-seed` from the boot loader is left in place in the DTB that
  is handed to the OS.
