# Pixel 7a ACPI support: integration notes

This directory holds static ACPI 6.4 tables for the Google Pixel 7a (Tensor G2,
gs201). `Library/DtbFromHobLoaderLib` feeds the device tree that ABL handed
over to `EmbeddedPkg/Drivers/DtPlatformDxe`. That driver lets the user pick
**Device Tree** (the default) or **ACPI** under
*Device Manager > O/S Hardware Description Selection*.

## How it works

| Choice | What gets installed |
|---|---|
| DT (default) | DtPlatformDxe installs a pool copy of the gFdtHobGuid DTB as the `gFdtTableGuid` configuration table. The ACPI table protocol is never produced, so no ACPI tables are installed. |
| ACPI | DtPlatformDxe installs the `gEdkiiPlatformHasAcpiGuid` NULL protocol. That satisfies the PlatformHasAcpiLib depex on AcpiTableDxe. AcpiTableDxe then produces `EFI_ACPI_TABLE_PROTOCOL`, which releases AcpiPlatformDxe (depex on that protocol). AcpiPlatformDxe installs every RAW section of the FFS file named by `PcdAcpiTableStorageFile` (this module). No DTB configuration table is installed. |
| No DTB HOB | DtbFromHobLoaderLib returns `EFI_NOT_FOUND`. DtPlatformDxe then falls back to ACPI and does not show the menu. |

`Pixel7aPlatformDxe` must leave the build. Its only job is to install
`gEdkiiPlatformHasDeviceTreeGuid` unconditionally, which makes FdtClientDxe
install the DTB as a configuration table. If it stayed, ACPI mode would expose
both a DT and ACPI tables. FdtClientDxe itself stays: it still provides
`FDT_CLIENT_PROTOCOL` to firmware drivers, but without that GUID it never
installs the configuration table.

### Important: the choice does not persist yet

`Pixel7a.dsc` sets `PcdEmuVariableNvModeEnable|TRUE`, so variables live in RAM.
DtPlatformDxe reads `DtAcpiPref` early in DXE, and a change made in the menu
only takes effect on the next boot. That next boot goes through ABL again, and
the RAM variable store has been lost by then.

Until a non-volatile variable store exists, the setting that actually decides
is the build-time default:

```
build ... -D PREFER_ACPI=TRUE     # boot with ACPI tables
build ...                         # (default) boot with the DT
```

## Exact edits for the coordinator

These edits were checked against the current `Pixel7a.dsc` and `Pixel7a.fdf`.
A scratch copy with exactly these changes built with DEBUG and RELEASE
(`- Done -`, no warnings). FVMAIN then contained DtPlatformDxe, AcpiTableDxe,
AcpiPlatform and the `1F2DD166-...` table file with 7 RAW sections.
AcpiTableDxe's depex contained gEdkiiPlatformHasAcpiGuid.

### Pixel7a.dsc

1. `[Defines]` section, next to the other `!ifndef ... DEFINE` blocks:

```
  #
  # Hardware description handed to the OS when no DtAcpiPref variable exists
  # yet: FALSE = device tree (default), TRUE = ACPI.
  #
!ifndef PREFER_ACPI
  DEFINE PREFER_ACPI             = FALSE
!endif
```

2. `[LibraryClasses.common]`:

```
  DtPlatformDtbLoaderLib|Platform/Google/Pixel7aPkg/Library/DtbFromHobLoaderLib/DtbFromHobLoaderLib.inf
```

3. `[PcdsFixedAtBuild.common]`:

```
  #
  # DT / ACPI selection (EmbeddedPkg DtPlatformDxe) and ACPI tables
  # (Platform/Google/Pixel7aPkg/AcpiTables).
  #
!if $(PREFER_ACPI) == TRUE
  gEmbeddedTokenSpaceGuid.PcdDefaultDtPref|FALSE
!else
  gEmbeddedTokenSpaceGuid.PcdDefaultDtPref|TRUE
!endif
  # ACPI 2.0+ only: XSDT, no RSDT (Arm requires the XSDT).
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiExposedTableVersions|0x20
  # FILE_GUID of AcpiTables/AcpiTables.inf, installed by AcpiPlatformDxe.
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiTableStorageFile|{ GUID("1F2DD166-88DC-4484-9347-83DC4E4A2FE0") }
  # Header of the RSDP/XSDT built by AcpiTableDxe ("EDK2  ", "PIXEL7A ", "EDK2").
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"EDK2  "
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x2041374C45584950
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x00000001
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultCreatorId|0x324B4445
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultCreatorRevision|0x00000001
```

4. `[Components.common]`, "Platform" block: **replace**
   `Platform/Google/Pixel7aPkg/Drivers/Pixel7aPlatformDxe/Pixel7aPlatformDxe.inf`
   with:

```
  #
  # DT or ACPI (user choice in Device Manager, default from PREFER_ACPI).
  # DtPlatformDxe installs the DTB configuration table itself when DT is
  # selected, or the gEdkiiPlatformHasAcpiGuid protocol that releases
  # AcpiTableDxe (PlatformHasAcpiLib depex) when ACPI is selected.
  #
  EmbeddedPkg/Drivers/DtPlatformDxe/DtPlatformDxe.inf
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf {
    <LibraryClasses>
      NULL|EmbeddedPkg/Library/PlatformHasAcpiLib/PlatformHasAcpiLib.inf
  }
  MdeModulePkg/Universal/Acpi/AcpiPlatformDxe/AcpiPlatformDxe.inf
  Platform/Google/Pixel7aPkg/AcpiTables/AcpiTables.inf
```

`FdtClientDxe` stays. Pixel7aPlatformDxe may instead stay with its
`gEdkiiPlatformHasDeviceTreeGuid` install removed, if it gets other duties.

Every other library DtPlatformDxe needs (HiiLib, UefiHiiServicesLib,
DxeServicesLib, FdtLib, HobLib, ...) is already mapped in Pixel7a.dsc.

### Pixel7a.fdf

In `[FV.FvMain]`, "Platform" block, **replace**
`INF Platform/Google/Pixel7aPkg/Drivers/Pixel7aPlatformDxe/Pixel7aPlatformDxe.inf`
with:

```
  INF EmbeddedPkg/Drivers/DtPlatformDxe/DtPlatformDxe.inf
  INF MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
  INF MdeModulePkg/Universal/Acpi/AcpiPlatformDxe/AcpiPlatformDxe.inf
  INF RuleOverride = ACPITABLE Platform/Google/Pixel7aPkg/AcpiTables/AcpiTables.inf
```

The `ACPITABLE` rule comes from `ArmVirtPkg/ArmVirtRules.fdf.inc`, which
Pixel7a.fdf already includes.

No `Pixel7aPkg.dec` changes are needed: every GUID and PCD used is in
MdePkg, MdeModulePkg or EmbeddedPkg.

## Why static tables rather than DynamicTablesPkg

The SoC is fixed: one CPU topology, one GIC, fixed PPIs. Nothing is discovered
at runtime. Static tables are therefore:

- smaller in risk, because they involve no Configuration Manager code and no
  generator or CM-object version coupling;
- reviewable byte for byte, because `iasl -d` of the build output is exactly
  what the OS sees, apart from the checksum and the DSDT pointers, which
  AcpiTableDxe fills in.

DynamicTablesPkg pays off when tables depend on runtime data, such as DT
parsing or SKUs, which is not the case here.

## Table contents

Confidence tags: **[DT]** = gs201 kernel DT (`gs201.dtsi`, `gs201-cpu.dtsi`,
android-gs-lynx-6.1-android16), **[ARM]** = Arm TRM / architecture,
**[GUESS]** = not verified on gs201.

| Table | Rev | Contents |
|---|---|---|
| FACP | 6 (minor 4) | HW_REDUCED_ACPI; ARM boot flags PSCI_COMPLIANT with SMC (HVC = 0) [DT `psci` `method = "smc"`]. No FACS, no reset register (PSCI SYSTEM_RESET). PM profile Tablet (8): a judgement call, since ACPI has no "phone" profile. |
| APIC | 5 (ACPI 6.4, 80-byte GICC) | 8 GICC: UID 0-7, MPIDR 0x000-0x700 (Aff1 = core) [DT]; PMU GSIV 23 (PPI 7, level) [DT `arm-pmu`]; VGIC maintenance GSIV 25 (PPI 9, level) [DT]; GICC/GICV/GICH base 0 (no GICv2 compat interface in DT); GICR base 0; efficiency class A55 = 0, A78 = 1, X1 = 2; SPE 0. GICD 0x10400000 v3 [DT]. GICR range 0x10440000 + 0x100000 (8 x 0x20000) [DT]. |
| GTDT | 3 | No CNTControlBase/CNTReadBase (0xFFFF...). Secure EL1 29, NS EL1 30, virtual 27, NS EL2 26: level, active-low, not always-on [DT]. EL2 virtual timer not described (BSA suggests 28; [GUESS] so it is left as 0). No platform timers: the Exynos watchdogs are not SBSA watchdogs. |
| PPTT | 3 | Package > one cluster (L3, shared) > 8 leaf cores [DT cpu-map]. Each core lists L1I and L1D, which point to its private L2. See the cache table below. |
| DSDT | 2 | `\_SB.CPU0..CPU7`, `_HID ACPI0007`, `_UID` 0..7 (matches MADT/PPTT). Nothing else. |
| DBG2 | 0 | One serial port: type 0x8000, subtype **0x000A SAM5250**, GAS SystemMemory 0x10A00000, 32-bit width, DWORD access, size 0x100, namespace ".". |
| SPCR | 2 | Interface type 0x0A (SAM5250), same GAS, GIC interrupt GSIV 705 (SPI 673) [DT], baud "as is", 8N1, VT-UTF8. |

Not provided: FACS (not needed in HW-reduced mode), MCFG/IORT (no PCIe or
SMMU described), SSDT, CSRT, BGRT.

### Caches (PPTT)

| Core | L1I | L1D | L2 (private) | Notes |
|---|---|---|---|---|
| A55 x4 | 32 KiB 4-way | 32 KiB 4-way | 128 KiB 4-way | Sizes [GUESS]: 128 KiB L2 is the gs101 value; ways/line [ARM] |
| A78 x2 | 64 KiB 4-way | 64 KiB 4-way | 256 KiB 8-way | Sizes [GUESS]: 256 KiB is the gs101 A76 value |
| X1 x2 | 64 KiB 4-way | 64 KiB 4-way | 1 MiB 8-way | L1 [ARM]; L2 [GUESS]: gs101 value |
| DSU L3 | | | 4 MiB 16-way, shared | Size reported by several spec sources for Tensor G2, not measured |

All caches use 64-byte lines and are write-back. The 8 MiB SLC is not
described. Verify on the device by reading `CCSIDR_EL1` / `CLIDR_EL1` per core
(e.g. from a DT-booted Linux: `/sys/devices/system/cpu/cpu*/cache`), then
update the `*_SIZE` / `*_WAYS` defines in `Pptt.aslc`.

### MPIDR

DT `reg` = 0x000 ... 0x700. DynamIQ cores (the A55 is confirmed, and the
A78/X1 follow the same convention) report `MPIDR_EL1.MT = 1`, with Aff0 as
the always-0 thread ID and Aff1 as the core. The MADT MPIDR field must not
contain bits [31:24], so the MADT values are 0x000-0x700. The PPTT does not
set "processor is a thread", because the cores are single-threaded.

### UART subtype

The Microsoft DBG2 specification lists exactly one Samsung UART subtype:
0x000A "SAM5250", the Exynos 5250 UART. It shares the s3c/exynos4210 data-path
register layout used by gs201's USI UART (UTRSTAT 0x10, UFSTAT 0x18, UTXH
0x20, URXH 0x24), which Linux drives with the same samsung_tty port type. It
is therefore the best available fit, but two points are unverified:

- whether Windows' SAM5250 KD transport uses the 32-bit accesses gs201
  requires;
- whether it copes with the USI wrapper.

Linux's `drivers/acpi/spcr.c` does not handle 0x000A and ignores the SPCR, so
use `earlycon=exynos4210,mmio32,0x10a00000`.

Windows requires a DBG2 table to exist, which is why it is included. If the
SAM5250 interpretation turns out to be wrong for Windows, the fallback is to
drop `Dbg2.aslc` / `Spcr.aslc` from `AcpiTables.inf`.

## Validation

`AcpiTables/AcpiTest.dsc` is a stand-alone test platform. It builds the tables,
DtbFromHobLoaderLib, DtPlatformDxe, AcpiTableDxe (with PlatformHasAcpiLib) and
AcpiPlatformDxe in about 5 seconds, without the rest of the platform:

```
cd /home/user/edk2 && source edksetup.sh && export GCC_AARCH64_PREFIX=aarch64-linux-gnu-
build -a AARCH64 -t GCC -b DEBUG -p Platform/Google/Pixel7aPkg/AcpiTables/AcpiTest.dsc
# Tables: Build/Pixel7aAcpiTest/DEBUG_GCC/AARCH64/Platform/Google/Pixel7aPkg/AcpiTables/AcpiTables/OUTPUT/*.acpi, Dsdt.aml
```

The `.acpi` files contain the whole `.data` section of the linked image. The
table is the first `Length` bytes, which is what AcpiPlatformDxe installs.
To check them:

1. Truncate each file to its header `Length`.
2. Fix up the checksum, as AcpiTableDxe does.
3. Run `iasl -d`.

Results on 2026-11-30 (iasl 20230628):

- All 7 tables disassemble with no errors or warnings.
- Recompiling the disassembly gives byte-identical bodies for DBG2, GTDT,
  PPTT, SPCR and DSDT.
- MADT differs only because the iasl compiler always emits 82-byte (6.5)
  GICCs.
- FACP recompiles once a DSDT address is filled in. That field is 0 in the
  source because AcpiTableDxe sets it.
- DEBUG and RELEASE produce identical tables.

No runtime test was possible.

## Known gaps for ACPI-only OSes

Common to Linux and Windows:

- **No devices beyond CPU/GIC/timer/PSCI.** UFS, USB (DWC3), display
  controller, touch, buttons, PMIC, thermal and clocks have no ACPI
  description or OS driver. Output is the GOP framebuffer only (efifb /
  BasicDisplay). There is no input, and no storage once boot services exit.
- **Display refresh after ExitBootServices.** The panel is DSI command mode.
  SimpleFbDxe stops its periodic flush at ExitBootServices. The OS console
  stays live only if FrameBufferFlushLib leaves DECON0 in TE-triggered
  continuous update (the trigger re-arm described in the hardware report).
  Otherwise the screen freezes on the last UEFI frame. Check on hardware.
- **No CPU idle states (_LPI), no _CPC/cpufreq, no thermal zones.** Cores run
  at whatever ABL left, only use WFI, and have no OS thermal throttling.
- **Reset/power-off** rely on PSCI SYSTEM_RESET/SYSTEM_OFF, which are not yet
  verified on gs201 (see the hardware report, section 9).
- **Watchdog.** The Exynos WDTs cannot be described in ACPI. The
  TensorG2Pkg ExynosWatchdogDxe default policy disables them, which must stay
  so for ACPI boots.
- **Memory map.** In ACPI mode the OS does not see `/reserved-memory`. PrePi
  already turns no-map and plain reserved carveouts into reserved memory and
  only reusable (CMA) pools into usable memory, which is correct for ACPI.
- **DSU PMU** (`arm,dsu-pmu`, Linux `ARMHD500`) and **SPE** are not described.

Linux (`acpi=force` is not needed: with no DT configuration table the EFI
stub's empty DT makes arm64 Linux use ACPI):

- There is no SPCR console (SAM5250 is unsupported); use `earlycon=` as above.
- All CPUs get the same capacity (no _CPC), so the scheduler is not big.LITTLE
  aware. The PPTT still gives correct cache sharing.

Windows on Arm:

- **SMBIOS:** none is produced. Windows expects SMBIOS (type 0/1/3/4/17);
  setup and activation complain, and it may not boot without it. Add
  MdeModulePkg SmbiosDxe plus a platform SMBIOS driver.
- **Variables:** they are RAM-only. Windows Setup and Boot Manager write
  BootXXXX/BootOrder and expect them to persist. Only removable-media
  `\EFI\Boot\bootaa64.efi` boots work.
- **Storage:** there is no ACPI-described storage. A realistic target is
  WinPE booted from a RAM disk (boot.wim loaded through UEFI block I/O, for
  example UFS with `ENABLE_UFS=TRUE`), reaching BasicDisplay on the GOP
  framebuffer.
- **Exception level:** ABL enters at EL2 (pKVM). Windows handling of an EL2
  entry without its hypervisor configured has not been checked.
- **Unverified for Windows:** whether the active-low timer PPI flags and the
  Tablet PM profile are acceptable. Both are harmless for Linux.
- **TPM 2.0 / Secure Boot:** not present; Windows 11 Setup needs the usual
  bypasses.
- **Power:** LOW_POWER_S0_IDLE is not set, so there is no Modern Standby. No
  battery or power button devices exist (PNP0C0A / PNP0C0C / GPIO buttons
  ACPI0011).
