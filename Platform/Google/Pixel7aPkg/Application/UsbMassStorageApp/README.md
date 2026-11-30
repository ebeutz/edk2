# UsbMassStorageApp: Pixel 7a UFS as a USB mass storage device

A UEFI application that exposes the phone's UFS logical units (LUNs) to a
PC over the USB-C port as a USB Mass Storage device: Bulk-Only Transport
(BOT 1.0) with the SCSI transparent command set. It runs on the standard
`EFI_USBFN_IO_PROTOCOL` (UEFI spec, `MdePkg/Include/Protocol/UsbFunctionIo.h`),
which `Silicon/Google/TensorG2Pkg/Drivers/Dwc3UsbDeviceDxe` provides in USB
device mode (`ENABLE_USB_DEVICE`).

**Status: untested on hardware.** The BOT/SCSI core has been unit-tested on
the build host only (see [Testing](#testing)). Exposing the phone's storage
read-write lets the PC destroy device-unique data. Read [LUN policy](#lun-policy)
before using `-rw-all` and before writing to LUN 0.

## Usage

```
UsbMassStorageApp [-ro] [-rw-all] [-lun <n>]...
```

| Option | Effect |
|---|---|
| (none) | Every UFS LUN is exposed. Data LUNs are read-write. Protected LUNs are read-only. |
| `-ro` | Every exposed LUN is read-only. This overrides `-rw-all`. |
| `-rw-all` | Protected LUNs are read-write too, and the per-range protection of the data LUN is lifted. **Dangerous**, see below. |
| `-lun <n>` | Expose only UFS LUN `n`. Repeat it to expose several LUNs. |
| `-h` | Print usage. |

The phone shows a status screen with these items:

- the USB state;
- one line per LUN: BOT LUN, UFS LUN, size, RO/RW, kind and the partition names from its GPT,
  plus a `partial RO: ...` line listing the write-protected areas of a writable LUN;
- totals and rates for bytes read and written;
- the last SCSI command.

Any key ends the session. Power works as Enter, and the volume keys and Esc
also count. If a command is still running, the app waits up to 5 s for it to
finish. Then it stops the USB controller, flushes the LUNs and reconnects the
UEFI drivers. **Eject or unmount the drives on the PC before pressing a key.**
Unplugging the cable does not end the session. The app keeps waiting for the
host to come back.

Each LUN shows up on the PC as a separate disk with its own GPT. On Linux you
get `/dev/sdX` with partitions `sdX1..N` named after the GPT entries, so
`lsblk -o NAME,PARTLABEL,SIZE` works. The UFS LUNs use 4096-byte logical
blocks, and the host sees the same block size.

### Behaviour on the UEFI side

- At start, the app connects all controllers, so the UFS stack enumerates its
  LUNs even when the app is launched straight from the boot menu.
- For each exposed LUN it calls `DisconnectController` and then opens BlockIo
  with `EFI_OPEN_PROTOCOL_EXCLUSIVE`. This detaches DiskIo, PartitionDxe and
  FAT, and keeps them detached. UEFI then holds no stale cache of anything the
  PC changes. If a LUN cannot be taken exclusively, for example because the
  Shell's current directory is on it, that LUN is exposed read-only.
- On exit the app closes BlockIo and calls `ConnectController(..., TRUE)`, so
  the partitions and file systems are re-read as the PC left them. In the
  Shell, run `map -r` afterwards.
- The 5-minute BDS watchdog is disabled while the app runs.

## LUN policy

Only whole UFS LUNs are exposed. These are the `EFI_BLOCK_IO_PROTOCOL`
handles that are not logical partitions and whose device path ends in a UFS
node (`MSG_UFS_DP`). UFS well-known LUNs (bit 7 of the LUN set) are never
exposed. This covers REPORT LUNS, UFS DEVICE, RPMB and, in particular, the
BOOT W-LUN, which aliases whichever boot LU is active. Partitions and USB
disks are never exposed. At most 16 LUNs are exposed, since `bCBWLUN` is 4
bits wide.

The default read-only/read-write decision is made per LUN from the partition
names in that LUN's own GPT. The header and entry-array CRCs are checked.

| Class | Rule | Default |
|---|---|---|
| boot firmware | Has any of `bl1 pbl bl2 bl31 abl tzsw gsa gsa_bl1 ldfw dram_train dpm gcf trusty bootloader` (with or without `_a`/`_b`) | read-only |
| device data | Has any of `devinfo pinfo blenv mfg_data` | read-only |
| data | Has `userdata` or `super` and none of the above | read-write |
| unknown | No valid GPT, or none of the above | read-only |

Expected result on lynx, from the gs201 evidence below:

| UFS LUN | Contents | Default |
|---|---|---|
| 0 | persist, klog, misc, frp, efs, efs_backup, modem_userdata, metadata, fips, boot/init_boot/vendor_boot/vendor_kernel_boot/dtbo/vbmeta*/pvmfw/modem `_a`/`_b`, super, userdata | RW |
| 1 | boot LU A: bl1_a, pbl_a, bl2_a, dram_train_a, abl_a, bl31_a, tzsw_a, gsa_a, ldfw_a, dpm_a | RO |
| 2 | boot LU B: the same with `_b` | RO |
| 3 | devinfo, pinfo, blenv, mfg_data | RO |

### Per-range write protection on writable LUNs

A writable LUN still refuses writes to some block ranges, unless `-rw-all`
is given:

- The primary GPT area, from LBA 0 (protective MBR) to the end of the
  partition entry array, or to `FirstUsableLBA - 1` if that is further.
- The backup GPT area, from the backup entry array, or `LastUsableLBA + 1`
  if that is lower, to the last LBA. The area at `AlternateLBA` is also
  protected if the header points somewhere else.
- Every partition named `efs`, `efs_backup`, `efs_config`, `modem_userdata`,
  `persist`, `frp`, `fips`, `mfg_data`, `devinfo`, `pinfo` or `blenv`.

These partitions hold per-device data that no factory image restores (IMEI
and modem calibration, sensor calibration, anti-theft state). The
gs201-sepolicy gives each of them its own block-device type, the gs201
fstabs mount efs, efs_backup, modem_userdata and persist as per-device file
systems, and none of them is in the Pixel factory images. `userdata`,
`super`, `metadata`, `misc`, `klog` and the A/B images stay writable.

On the expected lynx layout, LUN 0 therefore shows
`partial RO: GPT,persist,frp,efs,efs_backup,modem_userdata,fips`.

How a refused write behaves:

- Any WRITE (6/10/12/16) that touches a protected block fails with CHECK
  CONDITION, DATA PROTECT / WRITE PROTECTED (0x07/0x27/0x00).
- No data is written. Per BOT case 9, the bulk OUT pipe is halted and the
  CSW residue is the full host length.
- Reads are not restricted. MODE SENSE does not report the LUN as
  write-protected, because most of it is writable.
- In practice a PC can still read everything and write inside `userdata`,
  `super` and the A/B images. It cannot repartition the LUN or format over
  the device-unique partitions. Writing a new partition table is refused,
  and partitioning tools report an I/O error.
- If a range cannot be recorded (more than 16 ranges, or a denylisted
  partition with an invalid range), the whole LUN is exposed read-only
  instead.

Overwriting the boot LUNs (`-rw-all`) can hard-brick the phone.

Sources:

- Pixel boot HAL, AOSP `device/google/gs-common/bootctrl/aidl/BootControl.cpp`.
  It switches slots with the UFS `bBootLunEn` attribute ("0x1 => Boot LU A =
  enabled, Boot LU B = disable"), so the boot chain lives on the two UFS boot
  LUs. `DevInfo.h` in the same directory defines the `devinfo` A/B data.
- AOSP `device/google/gs201-sepolicy/whitechapel_pro/file_contexts`, which
  lists every by-name block device of the gs201 phones (lynx included).
- AOSP `device/google/gs201/conf/fstab.*`, for the file systems on LUN 0.
- Pixel Fold (felix, also gs201) dump by the `sandrrei/ubuntu-touch-pixel-fold`
  project on GitHub (`docs/03-backup-procedure.md`, `docs/logs/`). It records
  `sda` as ~256 GB holding a 31-entry GPT from `persist` to `userdata`,
  `sdb` and `sdc` as 32 MiB each, and `sdd` as 4 MiB. Its `fastboot getvar
  all` output lists the boot-chain partitions in two `_a`/`_b` groups,
  followed by `devinfo`, `pinfo`, `blenv` and `mfg_data`.

The lynx layout itself has not been verified, so no LUN numbers are
hard-coded. If lynx differs, the GPT-based rule still applies.

## Integration (coordinator)

DSC (`Platform/Google/Pixel7aPkg/Pixel7a.dsc`), in `[Components]`:

```
!if $(ENABLE_USB_DEVICE) == TRUE
  Platform/Google/Pixel7aPkg/Application/UsbMassStorageApp/UsbMassStorageApp.inf
!endif
```

The app needs only MdePkg libraries the platform already maps: BaseLib,
BaseMemoryLib, DebugLib, DevicePathLib, MemoryAllocationLib, PrintLib,
UefiApplicationEntryPoint, UefiBootServicesTableLib and UefiLib.

FDF (`Platform/Google/Pixel7aPkg/Pixel7a.fdf`), in the main FV next to the
other applications:

```
!if $(ENABLE_USB_DEVICE) == TRUE
  INF Platform/Google/Pixel7aPkg/Application/UsbMassStorageApp/UsbMassStorageApp.inf
!endif
```

The build must also include `Dwc3UsbDeviceDxe` producing
`EFI_USBFN_IO_PROTOCOL`, and the UFS stack (`ENABLE_UFS`). Do not include the
EmbeddedPkg fastboot USB transport in the same build, because both want the
controller.

### Boot menu entry

The coordinator adds the boot option for the app in the Pixel 7a platform
code. The app's `FILE_GUID` is `BFAA6F08-B98D-429C-BC8E-D8FC141A4F15`.
Options such as `-ro` can be passed from the Shell, or from a boot option's
optional data written as a UCS-2 command line.

## EFI_USBFN_IO_PROTOCOL usage (contract with Dwc3UsbDeviceDxe)

The app follows the UEFI specification. Where the specification is silent, it
makes the assumptions marked *(assumption)* below.

1. `SetEndpointPolicy(1, Tx, ZeroLengthTermination, FALSE)` is called before
   `StartController`, and errors are ignored. `StartController` is called
   next, and `EFI_ALREADY_STARTED` is accepted. Then come
   `AllocateTransferBuffer` and `ConfigureEnableEndpoints`.
2. Descriptors:
   - device: class 0, bcdUSB 2.00, string indices 1, 2 and 3;
   - one configuration, self-powered, 100 mA;
   - one interface: class 0x08, subclass 0x06, protocol 0x50;
   - bulk IN `0x81` and bulk OUT `0x01`, `wMaxPacketSize` 512.

   Per the spec, the driver substitutes the right packet sizes for the
   negotiated speed (64 at full speed), so no separate full-speed set is
   passed. The VID/PID come from `GetVendorIdProductId` when it succeeds,
   otherwise `0x0525:0xA4A5`.
3. *(assumption)* The driver answers the standard requests itself:
   `GET_DESCRIPTOR`, including strings 1, 2 and 3 from its `GetDeviceInfo`
   data, plus `SET_ADDRESS`, `SET_CONFIGURATION`, `GET_STATUS` and
   `CLEAR/SET_FEATURE`. A host `CLEAR_FEATURE(ENDPOINT_HALT)` must be visible
   through `GetEndpointStallState`. If the driver passes `CLEAR_FEATURE`
   up as a SETUP message instead, the app clears the halt itself.
4. Class requests arrive as `EfiUsbMsgSetupPacket`.
   - Get Max LUN (0xFE) is answered with `Transfer(0, Tx, 1 byte)`. The driver
     handles the status stage.
   - *(assumption)* For the no-data Bulk-Only Mass Storage Reset (0xFF), the
     app completes the status stage with `Transfer(0, Tx, 0 bytes)`. If the
     driver completes no-data status stages by itself, set
     `Ep0ZlpForNoData = FALSE` in `UsbMassStorageAppEntryPoint`.
   - Unsupported requests get `SetEndpointStallState(0, dir, TRUE)`.
5. `EndpointIndex` is the endpoint number (1). `Transfer` is asynchronous and
   completes through `EventHandler` with `EfiUsbMsgEndpointStatusChangedTx/Rx`.
   An Rx completes when the buffer is full or a short packet arrives. A
   partial completion is allowed: the app queues the remainder. The CBW is
   received into a 512-byte buffer. Data-stage requests are block multiples
   of up to `min(GetMaxTransferSize, 1 MiB)`, double-buffered.
6. The app never queues a transfer on a halted endpoint. It waits until
   `GetEndpointStallState` reports the halt cleared. It halts only endpoints
   with no transfer pending.
7. `AbortTransfer` may or may not produce an "aborted" completion. Both cases
   are handled.
8. All buffers come from `AllocateTransferBuffer`. The app asks for 4 KiB
   more than it needs and uses a 4 KiB-aligned pointer inside the allocation.
   *(assumption)* The driver accepts pointers inside an allocation that are
   not its start, and accepts arbitrary offsets for partial re-queues.
9. Bus events: Reset aborts the command and re-arms the CBW receive. Detach
   and Attach only update the status screen. Speed sets the packet size.

BOT error handling follows BOT 1.0 sections 6.6 and 6.7:

- Invalid or not-meaningful CBW: both pipes halt and are re-halted until a
  reset recovery.
- Phase errors: CSW status 2.
- Hi>Di, Hi>Dn and Hi<>Do: the bulk IN pipe is halted before the CSW.
- Ho>Do, Ho>Dn and Ho<>Di: the bulk OUT pipe is halted.
- Residues: computed as BOT requires.
- Case 13 (Ho<Do): the partial data is received and discarded.

## SCSI commands

The app implements these commands:

- TEST UNIT READY
- REQUEST SENSE (fixed format)
- INQUIRY: standard data, plus VPD pages 0x00, 0x80 (serial
  `PIXEL7A-UFS-LUNnn`) and 0x83 (T10 vendor ID designator)
- READ CAPACITY(10), and READ CAPACITY(16) through SERVICE ACTION IN(16)
- READ(6/10/12/16) and WRITE(6/10/12/16)
- MODE SENSE(6/10): caching page 0x08 and all pages (0x3F). WCE is set, so
  hosts send SYNCHRONIZE CACHE. The WP bit is set for read-only LUNs, and
  saved values return 0x39.
- PREVENT ALLOW MEDIUM REMOVAL
- START STOP UNIT: load and eject. An eject sets the LUN's state to "ejected",
  which reports NOT READY / MEDIUM NOT PRESENT.
- SYNCHRONIZE CACHE(10/16), which calls `FlushBlocks`
- READ FORMAT CAPACITIES
- VERIFY(10/16): BYTCHK=0 only

Other opcodes return CHECK CONDITION, ILLEGAL REQUEST, INVALID COMMAND
OPERATION CODE (0x20). Writes to a read-only LUN return DATA PROTECT /
WRITE PROTECTED (0x27). LUNs are reported as removable (RMB=1), so hosts
offer "eject".

## Source layout

| File | Contents |
|---|---|
| `UsbMassStorageApp.c` | Options, UFS LUN discovery, exclusive open/reconnect, buffers, status screen, main loop. |
| `UmsBot.c` | Descriptors and the BOT state machine (CBW/data/CSW, the 13 cases, stalls, class requests, bus events). |
| `UmsScsi.c` | SCSI command set. |
| `UmsLunPolicy.c` | GPT parsing and LUN classification. |
| `UmsInternal.h` | Shared definitions. |

`UmsBot.c`, `UmsScsi.c` and `UmsLunPolicy.c` use only MdePkg headers,
BaseLib, BaseMemoryLib and DebugLib, so they compile on the build host.

## Testing

The three core files were built on x86_64 Linux with gcc, with
`-include Uefi.h -I MdePkg/Include -I MdePkg/Include/X64` and small libc-based
stubs for the library functions. The test harness had three parts:

- a fake `EFI_USBFN_IO_PROTOCOL`, which flags any transfer queued twice or on
  a halted endpoint, and any halt set with a transfer pending;
- a host model behaving like Linux usb-storage: CBW, data stage, clear-halt
  on stall, CSW retry, and reset recovery;
- RAM-disk BlockIo instances with read and write error injection.

The harness exercised the following:

- descriptors and Get Max LUN;
- every SCSI command above and its sense data;
- multi-megabyte READ/WRITE round trips through the double buffers;
- read and write errors in mid-transfer;
- writes to a read-only LUN;
- all 13 BOT cases;
- invalid and not-meaningful CBWs, and halts re-asserted until reset recovery;
- bus reset during a data stage, and detach/attach;
- GPT classification;
- per-range protection: writes to the MBR, the GPT header and entries, the
  backup GPT, persist and efs, and writes spanning their edges, are refused
  with the right sense, residue and halt, and leave the data untouched;
  writes to adjacent blocks of metadata and userdata succeed, reads are not
  restricted, and `-rw-all` lifts the protection. A range-list overflow or
  an invalid efs range protects the whole LUN. A mutation test that
  disables the range check makes 166 checks fail.

These ran in 5 configurations: 8 KiB, 64 KiB and 1 MiB buffers; 512 and
4096-byte blocks; partial transfer completions; with and without "aborted"
messages; and CLEAR_FEATURE handled by the driver or forwarded. Results: 827
checks, 0 failures, also clean under AddressSanitizer and UBSan. The harness
lives outside the repository.

## Caveats

- Untested on hardware. It depends on `ENABLE_UFS` producing ScsiDisk BlockIo
  for the UFS LUNs, and on Dwc3UsbDeviceDxe's `EFI_USBFN_IO_PROTOCOL`
  matching the assumptions above.
- USB 2.0 only, which is all the protocol supports. High-speed bulk tops out near 40 MB/s,
  so this is the upper bound.
- One bulk transfer at a time per direction. BlockIo, not BlockIo2, is used.
  The double buffering overlaps storage access with the USB transfer of the
  other buffer.
- No UNIT ATTENTION after reset and no MODE SELECT. WRITE SAME, UNMAP and
  TRIM are not supported.
- While the app runs, UEFI cannot use the exposed LUNs. Leaving the app while
  the PC still has a file system mounted can corrupt that file system,
  exactly like pulling a USB stick.
