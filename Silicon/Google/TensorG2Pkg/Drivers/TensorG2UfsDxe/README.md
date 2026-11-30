# TensorG2UfsDxe: gs201 UFS with the generic EDK II stack (experimental)

**Status:** builds, but has never run on hardware. Everything below comes
from reading the Linux sources. Where something is a guess, it says so.

What has been verified, and what has not:

| Item | Status |
|---|---|
| Register addresses and quirk list for gs201 | Read from Google's gs201 DT and driver sources (cited below). Not checked on a device. |
| TensorG2UfsDxe, built against the stock MdeModulePkg (protocol version 3) | Builds (AARCH64 DEBUG and RELEASE). |
| `MdeModulePkg-UfsHcPlatformV4.patch` (this directory) | Builds in an out-of-tree copy: UfsPassThruDxe for AARCH64 and X64, DEBUG and RELEASE, and TensorG2Pkg against the patched header. `git apply --check` passes. **Not applied to the tree**: the patch changes MdeModulePkg, so a maintainer or the user has to approve and apply it. |
| Behaviour on hardware (ABL link reuse, NEXUS handling, 4 KiB PRDs, DMA coherency, S2MPU) | **Speculative.** |

## What the driver does

1. It reads the standard and vendor HCI registers and logs them.
2. With `PcdUfsReuseBootloaderLink = TRUE` (the default), it checks that ABL
   left the controller enabled with a live link: `HCE = 1` and
   `HCS.DP/UTRLRDY/UTMRLRDY/UCRDY = 1`. If not, it exits with
   `EFI_NOT_READY` and registers nothing (see "Why not a cold init").
3. It installs `EDKII_UFS_HC_PLATFORM_PROTOCOL` version 3 with
   `SkipHceReenable = SkipLinkStartup = TRUE` and
   `RefClkFreq = EdkiiUfsCardRefClkFreqObsolete`, so `bRefClkFreq` is
   left alone.
4. It registers `PcdUfsHciBase`/`PcdUfsHciSize` (`0x14700000`/`0x200`) with
   `RegisterNonDiscoverableMmioDevice (NonDiscoverableDeviceTypeUfs, ...)`.
   The DMA type is non-coherent by default (`PcdUfsDmaCoherent = FALSE`).
   When the PCD is TRUE, it first sets the IO coherency bits in
   SYSREG_HSI2 + 0x710 (bits 1:0), as Linux `exynos_ufs_shareability()`
   does, and registers the device as coherent.
5. Callbacks:
   * **PreHce:** with the stock version 3 header only, wraps
     `EDKII_UFS_HOST_CONTROLLER_PROTOCOL.Write()` of the instance it is
     handed (see "NEXUS type" below).
   * **PreTransfer:** with the version 4 patch, sets the slot's NEXUS bit
     from the UPIU transaction type, replacing the `Write()` wrapper.
   * **PreLinkStartup** (only when the ABL link is reused): clears any
     doorbells ABL left behind, clears `UTRLRSR`/`UTMRLRSR` so that
     UfsPassThruDxe can program its own list base addresses, sets `IE = 0`,
     acknowledges `IS`, and sets `HCI_UTRL/UTMRL_NEXUS_TYPE` to all ones
     (the downstream defaults). If `PcdUfsPrdtEntrySizeLog2` is not 0, it
     also programs `HCI_TX/RXPRDT_ENTRY_SIZE` (experimental).
   * **PostLinkStartup:** logs registers only.

The platform must also include `NonDiscoverablePciDeviceDxe`, `UfsPciHcDxe`,
`UfsPassThruDxe`, `ScsiBus` and `ScsiDisk`, and map these regions as
device memory: `0x14700000` (HCI and vendor registers, at least
`0x14701100 + 0x200`), and `0x14420000` if `PcdUfsDmaCoherent` is set.

## Sources

* `[GS201-DT]` gs201-ufs.dtsi (android-gs-lynx-5.10-android13-d4, kernel/gs):
  HCI `0x14700000/0x200`, vendor `0x14701100/0x200`, UNIPRO
  `0x14780000/0xa000`, UFS protector `0x14600000/0x100`, PHY
  `0x14704000/0x3000`, CPORT `0x14708000/0x804`, `dma-coherent`,
  `ufs-iocc { offset = <0x710>; mask = <0x3>; val = <0x3>; }` on SYSREG_HSI2
  `0x14420000`, `ufs-phy-iso { offset = <0x3ec8>; mask = <1>; val = <1>; }`
  (PMU), **`fixed-prdt-req_list-ocs`**, and 2 lanes / HS-G4.
* `[GS201-DRV]` Pixel 7a kernel `drivers/scsi/ufs/ufs-exynos.c`, `ufs-vs-regs.h`,
  `ufs-pixel-crypto.c` (same branch).
* `[ML-EXY]` Mainline Linux `drivers/ufs/host/ufs-exynos.c` (`gs101_ufs_drvs`).
* `[ML-CORE]` Mainline Linux `drivers/ufs/core/ufshcd.c` (how each quirk is
  applied).
* Coordinator hardware notes (from Google's gs201 trees): UFS IRQ SPI 453;
  DMA goes through `s2mpu_hsi2` at `0x145E0000`.

## Why not a cold init

A full Exynos UFS bring-up needs all of the following. TensorG2Pkg
implements none of them:

* CMU_HSI2 clocks for `GATE_UFS_EMBD` and `UFS_EMBD`, and the UFS reference
  clock output pin mux.
* Releasing PHY isolation at PMU + 0x3EC8. PMU_ALIVE is writable only from
  EL3, through SMC `0x82000504` (see `ExynosWdt.h`).
* The host and device reset sequence: `HCI_SW_RST`, then `HCI_GPIO_OUT`
  bit 0 toggled for the device RST_n (`exynos_ufs_init_host()` /
  `exynos_ufs_dev_hw_reset()` in `[GS201-DRV]`).
* The Samsung "UFS CAL" PHY/UniPro calibration (`ufs_cal_pre_link`,
  `ufs_cal_post_link`, `ufs_cal_pre_pmc`, `ufs_cal_post_pmc`) in
  `[GS201-DRV]`. These are large SoC-specific tables. Mainline gs101 does
  the equivalent in `gs101_ufs_pre_link()`/`post_link()` plus the generic
  Samsung UFS PHY driver tables.
* A power mode change from PWM-G1 to HS-G4 with the gs101 `PA_PWRModeUserData`
  and `DME_*L2TIMER` values (`gs101_ufs_pre_pwr_change()`). UfsPassThruDxe
  never does a power mode change.

Reusing the link that ABL brought up (ABL itself loads boot images from UFS)
avoids all of that. One risk is not known: ABL may power UFS down, or put the
link in hibern8, before it jumps to us. If so, the entry checks fail and the
driver stays out of the way.

## Exynos quirks and UfsPassThruDxe

Linux applies these quirks to gs101. The downstream gs201 driver clears the
first four when the DT has `fixed-prdt-req_list-ocs`, and gs201's DT has it
(`exynos_ufs_set_features()` in `[GS201-DRV]`).

| Quirk / behaviour | gs101 | gs201 | Effect on UfsPassThruDxe | Handled here? |
|---|---|---|---|---|
| `UFSHCD_QUIRK_PRDT_BYTE_GRAN`: UTRD RuL/RuO/PrdtO are in bytes instead of dwords, and PrdtL is in bytes (entries × entry size) | yes | **no** (fixed) | Would break every command. | Not needed for gs201. Needs a UfsPassThruDxe change for gs101 (see the proposal). |
| `UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR`: UTRLCLR/UTMRLCLR take 1 = clear instead of 0 = clear | yes | **no** | `UfsStopExecCmdOnSlot()` (`UfsPassThruHci.c`, around line 808) writes `Data & ~(BIT0 << Slot)`. This only runs on the timeout/abort path. | Not needed for gs201. |
| `UFSHCD_QUIRK_BROKEN_OCS_FATAL_ERROR`: the HC reports OCS = FATAL even though the device returned a response UPIU with a status (for example CHECK CONDITION). Linux then treats it as success. | yes | **no** | UfsPassThruDxe treats only `Trd->Ocs == 0` as success (around lines 1612 and 2386). With the quirk, a CHECK CONDITION would become `EFI_DEVICE_ERROR` instead of sense data. | Not needed for gs201. |
| `UFSHCI_QUIRK_SKIP_RESET_INTR_AGGR` | yes | **no** | None: UfsPassThruDxe polls and never touches UTRIACR. | n/a |
| `UFSHCI_QUIRK_SKIP_MANUAL_WB_FLUSH_CTRL`, `UFSHCD_QUIRK_SKIP_DEF_UNIPRO_TIMEOUT_SETTING` | yes | yes | None: no WriteBooster handling and no power mode change in UfsPassThruDxe. | n/a |
| **NEXUS type:** vendor `HCI_UTRL_NEXUS_TYPE` bit *n* must be 1 for a SCSI command in slot *n* and 0 for NOP OUT or QUERY (`exynos_ufs_specify_nexus_t_xfer_req()` in `[ML-EXY]`; `exynos_ufs_set_nexus_t_xfer_req()` in `[GS201-DRV]`) | yes | yes | UfsPassThruDxe has no per-request hook. | With the v4 patch: the `EdkiiUfsHcPreTransfer` callback. Without it, a **workaround**: `TensorG2UfsHcWrite()` wraps `UfsHc->Write()`, and on a UTRLDBR write it reads the UPIU transaction code from the slot's UTP command descriptor and sets or clears the bit. The workaround assumes DMA address == CPU address and patches another driver's protocol instance. Disable both with `PcdUfsNexusTypeFixup = FALSE`. |
| **4 KiB PRDT entries:** Linux sets `max_segment_size = 4096` (`exynos_ufs_hce_enable_notify()`) and `dma_alignment = 4095` (`exynos_ufs_init()`) for every Exynos UFS, and programs `HCI_TX/RXPRDT_ENTRY_SIZE = 12` (log2 of 4096) | yes | yes | UfsPassThruDxe builds PRDT entries of up to `UFS_MAX_DATA_LEN_PER_PRD` = 256 KiB (`MdePkg/Include/IndustryStandard/UfsHci.h`), which is a compile-time constant. NOP, QUERY and transfers of ≤ 4 KiB (one PRD) are fine. Whether the HCI accepts larger entries when inline crypto is off is **unknown**. If it does not, every ScsiDisk read larger than 4 KiB fails. | With the v4 patch: 4 KiB PRDs (`PcdUfsMaxDataLenPerPrd`). Without it: `PcdUfsPrdtEntrySizeLog2 = 18` is an untested experiment. |
| **FMP descriptor type:** Linux issues `SMC_CMD_FMP_SECURITY(0, SMU_EMBEDDED, CFG_DESCTYPE_3)`, which switches the HCI to 128-byte PRDT entries (`exynos_ufs_fmp_init()` in `[ML-EXY]`, `ufs-pixel-crypto.c` in `[GS201-DRV]`) | yes | yes | If ABL or EL3 left DESCTYPE = 3, the standard 16-byte PRDT is misparsed and every data transfer fails. After a cold boot, ABL probably does not set it (it does not need inline encryption), but this is **unknown**: FMPSECURITY0 is secure-only and cannot be read. | With the v4 patch, `PcdUfsPrdtEntrySize = 128` would match DESCTYPE 3. TensorG2Pkg never changes DESCTYPE itself. |
| **IO coherency:** `dma-coherent`, with SYSREG_HSI2 + 0x710 bits 1:0 set by Linux | yes | yes | A coherent registration is wrong unless those bits are set. | Non-coherent by default. Coherent mode is optional and sets the bits. |
| **S2MPU (`s2mpu_hsi2` at `0x145E0000`):** all UFS DMA is checked by a stage-2 MPU. Linux/pKVM programs it. | n/a | yes | If ABL leaves it restricted to its own buffers, or blocking, every DMA from UfsPassThruDxe faults. The likely symptom is that the first NOP OUT never completes (UTRLDBR stays set, or OCS shows an error). Whether ABL leaves it open is **unknown**. | No. Map and dump the S2MPU registers if NOP OUT times out. Programming it is out of scope. |

### MdeModulePkg patch: `MdeModulePkg-UfsHcPlatformV4.patch`

This patch implements the following proposal. It is kept as a patch file
because changing MdeModulePkg needs the user's or a maintainer's approval.
Apply it with `git apply Silicon/Google/TensorG2Pkg/Drivers/TensorG2UfsDxe/MdeModulePkg-UfsHcPlatformV4.patch`.

TensorG2UfsDxe detects the patched header at compile time, by checking for
`EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK`, and opts in automatically:

* `Quirks = PcdUfsHcQuirks`, which is 0 for gs201, plus
  `EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK` when `PcdUfsNexusTypeFixup` is
  set.
* `MaxDataLenPerPrd = PcdUfsMaxDataLenPerPrd`, which defaults to 4096 as in
  Linux.
* `PrdtEntrySize = PcdUfsPrdtEntrySize`, which defaults to 0 (16 bytes).

Without the patch, it falls back to the `Write()` wrapper and 256 KiB PRDs.

**Backward compatibility:** UfsPassThruDxe reads the new fields only when
`Version >= 4`, and calls the new callback phase only when the platform
sets `EDKII_UFS_HC_QUIRK_PRE_TRANSFER_CALLBACK`. A platform rebuilt against
the new header (with `Version = 4` and the new fields zero-initialised)
behaves exactly like version 3. With no flags set, the helpers return the
values the code used before (`DivU64x32 (x, 4)`, `UFS_MAX_DATA_LEN_PER_PRD`,
`sizeof (UTP_TR_PRD)`, OCS == 0), so the generated UTRDs are bit-identical.
One new check rejects a request whose encoded `PrdtL` would not fit in 16
bits. With default settings this cannot trigger: at most
2^32 / 2^18 = 16384 entries.

The patch extends `EDKII_UFS_HC_PLATFORM_PROTOCOL` to **version 4** and
keeps every existing field unchanged:

```c
#define EDKII_UFS_HC_QUIRK_PRDT_BYTE_GRANULARITY   BIT0  // UTRD offsets/lengths in bytes
#define EDKII_UFS_HC_QUIRK_INVERTED_LIST_CLEAR     BIT1  // UTRLCLR/UTMRLCLR: 1 = clear
#define EDKII_UFS_HC_QUIRK_OCS_FATAL_WITH_RESPONSE BIT2  // OCS FATAL + valid response = success

typedef struct {
  UINT8     Slot;
  UINT8     TransactionType;   // UPIU code of the command descriptor
  UTP_TRD   *Trd;
  VOID      *CmdDescHost;
} EDKII_UFS_HC_TRANSFER_INFO;

// new EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE value, appended:
//   EdkiiUfsHcPreTransfer   -- CallbackData = EDKII_UFS_HC_TRANSFER_INFO *

struct _EDKII_UFS_HC_PLATFORM_PROTOCOL {
  ...existing version 3 fields...
  UINT32    Quirks;            // EDKII_UFS_HC_QUIRK_*
  UINT32    MaxDataLenPerPrd;  // 0 = UFS_MAX_DATA_LEN_PER_PRD (256 KiB); Exynos: 4096
  UINT32    PrdtEntrySize;     // 0 = sizeof (UTP_TR_PRD) (16); Exynos FMP DESCTYPE 3: 128
};
```

UfsPassThruDxe changes (all in `UfsPassThruHci.c`), each gated on
`mUfsHcPlatform->Version >= 4`:

1. Add two helpers: `UfsSetTrdLayout (Private, Trd, RuO, RuL, PrdtO, PrdtEntries)`,
   which writes dwords, or bytes under `PRDT_BYTE_GRANULARITY`, and
   `UfsGetRespUpiuOffset (Private, Trd)`. Use them where UTRDs are filled
   (`UfsCreateScsiCommandDesc`, `UfsCreateDMCommandDesc`,
   `UfsCreateNopCommandDesc`; around lines 550, 643 and 704 today) and
   where `RuO`/`PrdtO` are read back (around lines 934, 1288, 1545, 1585
   and 2359).
2. Replace `UFS_MAX_DATA_LEN_PER_PRD` and `sizeof (UTP_TR_PRD)` in the PRDT
   sizing and filling code (`UfsInitUtpPrdt`, `UfsCreateScsiCommandDesc`)
   with `MaxDataLenPerPrd` and `PrdtEntrySize`. Zero-fill the extra bytes of
   larger entries, which keeps the FMP fields "no crypto".
3. In `UfsStopExecCmdOnSlot` (and a future UTMRL equivalent), write
   `BIT0 << Slot` instead of `Data & ~(BIT0 << Slot)` under
   `INVERTED_LIST_CLEAR`.
4. Wherever success is decided from `Trd->Ocs == 0`, also accept
   `OCS == 0x7` (FATAL ERROR) under `OCS_FATAL_WITH_RESPONSE` when the
   response UPIU has a non-zero `Response` or `Status` byte, as
   `[ML-CORE]` `ufshcd_transfer_rsp_status()` does.
5. In `UfsStartExecCmd`, before the UTRLDBR write, call
   `Callback (Handle, EdkiiUfsHcPreTransfer, &Info)`. TensorG2UfsDxe would
   then set the NEXUS bit there and drop the `Write()` wrapper.

These changes are small and local. They would also make gs101
(`PcdUfsHcQuirks = 0x7`: `PRDT_BYTE_GRAN`, inverted CLR and OCS) and other
Exynos and ExynosAuto UFS hosts usable with the generic stack.

In the patch as written, the helpers are named `UfsHcHasQuirk`,
`UfsGetMaxDataLenPerPrd`, `UfsGetPrdtEntrySize`, `UfsTrdEncodeLength`,
`UfsTrdDecodeLength`, `UfsTrdEncodePrdtLength`, `UfsTrdDecodePrdtLength`
and `UfsIsScsiOcsSuccess`. `UfsStartExecCmd()` gains a `CmdDescHost`
parameter, which all three of its callers pass, so that the pre-transfer
callback can report the transaction type. The inverted-clear quirk is
applied to UTRLCLR in `UfsStopExecCmd()`. UfsPassThruDxe never issues task
management requests, so UTMRLCLR is not used.

## First-boot checklist

* Check the "at entry" register dump. HCE, HCS (expect `0xF` in bits [3:0]
  if ABL left the link up), `HCI_TXPRDT_ENTRY_SIZE` (expect `0x8000000C` or
  `0x0000000C`) and the NEXUS registers.
* If `UfsPassThruDxe` reports "Ufs Sending NOP IN command Error", suspect the
  S2MPU, the DMA type, or `IE`/`IS` state left by ABL.
* If NOP and QUERY work but block reads larger than 4 KiB fail, the
  4 KiB PRDT limit is real. Apply the v4 patch, which uses 4 KiB PRDs by
  default, or as an experiment try `PcdUfsPrdtEntrySizeLog2 = 18`.
* The boot log line "TensorG2Ufs: platform protocol v4, quirks ..." confirms
  that the patched UfsPassThruDxe is in use. The "v3 only" warning means the
  fallback is active.
