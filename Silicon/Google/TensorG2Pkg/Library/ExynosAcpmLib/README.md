# ExynosAcpmLib: PMIC access through ACPM on Google Tensor G2 (gs201)

**Status: nothing in this directory has run on hardware.** The code builds
(DEBUG and RELEASE, GCC AARCH64). It also passes a host-side simulation that
models the APM SRAM queues, the mailbox, an ACPM firmware and an S2MPG12
register file. Treat every address and protocol detail below as unverified
until you have done the on-device procedure at the end of this file.

On gs101 and gs201 the application processor (AP) has no bus to the PMICs.
The PMICs are S2MPG12 (main) and S2MPG13 (sub) on gs201, and S2MPG10 and
S2MPG11 on gs101. Firmware called ACPM, running on the APM Cortex-M core,
owns the SPEEDY/I3C bus. The AP asks ACPM for register reads and writes
through queues in the APM SRAM and wakes it through the AP2APM mailbox.

| Module | What it is |
|---|---|
| `Library/ExynosAcpmLib` | `ExynosAcpmLib` (BASE). Polled IPC client for the PMIC channel: `AcpmPmicRead`, `AcpmPmicBulkRead`, `AcpmPmicWrite`, `AcpmPmicBulkWrite`, `AcpmInitialize` and `AcpmQuiesce`. |
| `Library/S2mpgRealTimeClockLib` | `RealTimeClockLib` instance for `DXE_RUNTIME_DRIVER`, built on the S2MPG12 RTC. Consumed by `EmbeddedPkg/RealTimeClockRuntimeDxe`. |
| `Library/S2mpgPowerKeyLib` | `S2mpgPowerKeyLib` (BASE). Provides `S2mpgPowerKeyPressed()`, `S2mpgPowerKeyInit()` and `S2mpgPowerKeyRead()`. |
| `Include/Library/ExynosAcpmLib.h` | Public API, gs201 address defaults and timeouts. |
| `Include/Library/S2mpgPowerKeyLib.h` | Public API and the power-key GPIO defaults. |
| `Include/S2mpg12.h` | The S2MPG12 registers these libraries use. |
| `Library/ExynosAcpmLib/ExynosAcpmInternal.h` | SRAM layout, mailbox registers and message format. |

The code was written independently from a description of the protocol. The
Linux sources listed under Sources were used as reference only, and no GPL
code was copied.

## 1. IPC protocol

### 1.1 Shared SRAM

The ACPM "framework" descriptor (`struct acpm_framework` in the Google
headers, `struct acpm_shmem` in mainline Linux) is at `SRAM + initdata`. The
library reads three of its 32-bit fields:

| Offset | Field | Use |
|---|---|---|
| 0x08 | `ipc_channels` | SRAM offset of the channel descriptor array |
| 0x0C | `num_ipc_channels` | All channels, including CP and GNSS (logged only) |
| 0x18 | `ipc_ap_max` | Number of AP channels, which are the first entries of the array |

Each channel descriptor is 72 bytes (`struct ipc_channel`, or
`struct acpm_chan_shmem` in mainline). All fields are 32-bit, and every
offset stored in a descriptor is relative to the SRAM base. The queue names
are from the APM's point of view.

| Offset | Field | Meaning for the AP |
|---|---|---|
| 0x00 | `id` | Channel id, which is also the doorbell bit |
| 0x0C | `type` | 1 = queue, 2 = buffer. Only queue channels are accepted. |
| 0x10 | `rx_rear` | Request queue REAR. The APM advances it when it consumes a request. |
| 0x14 | `rx_front` | Request queue FRONT. The AP writes it. |
| 0x18 | `rx_base` | Request queue entries |
| 0x28 | `tx_rear` | Response queue REAR. The AP writes it. |
| 0x2C | `tx_front` | Response queue FRONT. The APM writes it. |
| 0x30 | `tx_base` | Response queue entries |
| 0x34 | `q_len` | Number of entries in each queue |
| 0x38 | `q_elem_size` | Bytes per entry. At least 16 are needed. |
| 0x44 | `ap_poll` | 1 = the AP polls, so the APM raises no interrupt to the AP. |

The library checks the table before it uses it. The channel count must be
between 1 and 32. Every offset must be aligned and inside the SRAM. `qlen`
must be between 2 and 64, `mlen` between 16 and 256 and a multiple of 4, and
every queue index must be below `qlen`. If a check fails, the library returns
`EFI_NOT_FOUND` or `EFI_UNSUPPORTED` and never writes anything.

### 1.2 One transaction

1. The library masks CPU interrupts for the whole exchange (see 1.4).
2. It drains the response queue: it skips every entry and sets REAR to
   FRONT. If an earlier request timed out, it first waits, bounded, for the
   firmware to go idle.
3. It waits, bounded, until a slot is free. With `next = (front + 1) % qlen`,
   it requires all of the following:
   - `next != request REAR`. This keeps one slot free, as mainline does.
   - `next != response FRONT`. This is the mainline rule.
   - `(front + 2) % qlen != response FRONT` when `qlen >= 3`. This is the
     rule in the Google driver.
4. It allocates a sequence number (see 1.4) and puts it in `cmd[0]` bits
   21:16.
5. It writes 4 words to `request base + front * mlen`, then runs a memory
   fence and sets request FRONT to `next`.
6. It rings the doorbell by writing `BIT(id)` to mailbox `INTGR1` (+0x40).
7. It polls every 20 µs, for up to 100 ms. On each poll it consumes every
   response, keeps the one whose sequence number matches, and discards any
   others.
8. It acknowledges the AP-side pending bit by writing `BIT(id)` to `INTCR0`
   (+0x24), as the Google driver does. `INTMR0` is never touched.

### 1.3 PMIC message (4 × u32)

| Word | Bits | Request | Response |
|---|---|---|---|
| cmd[0] | 15:12 | bus: 0 = main, 1 = sub | echoed (not relied on; a mismatch is logged once) |
| | 11:8 | type (register block) | |
| | 7:0 | register | |
| | 21:16 | sequence number 1..63 | same |
| cmd[1] | 7:0 | function: 0 read, 1 write, 2 update, 3 bulk read, 4 bulk write | |
| | 15:8 | write value, or count for bulk | read value |
| | 23:16 | update mask | |
| | 31:24 | | return code: 0 OK, 1 read failed, 2 write failed |
| cmd[2] | | bulk bytes 0..3 (LSB first) | bulk read bytes 0..3 |
| cmd[3] | | bulk bytes 4..7, or a time stamp in ms for single accesses | bulk read bytes 4..7 |

A bulk transfer moves at most 8 bytes. Register types for the S2MPG12 are
listed in `S2mpg12.h`: 0 common, 1 PM, 2 RTC, 0xA meter, 0xC GPIO.

### 1.4 Sequence numbers and concurrency

- The sequence number is 6 bits and 0 is never used. The library allocates
  numbers round robin. Each instance of the library starts at its own point,
  taken from the system counter. Any number whose request timed out, and
  whose response has not been seen, is skipped. When that late response
  arrives it is recognised, discarded and the number is released.
- The library is linked statically into several drivers (RTC and keys), so
  each has its own copy of the state. Every transaction runs with CPU
  interrupts masked from step 1 to step 8. On UEFI's single CPU this makes
  transactions of different drivers strictly sequential. Every queue index is
  re-read from SRAM and never cached.
- If a request times out (request slot 50 ms, response 100 ms), the result
  is `EFI_TIMEOUT`. After 2 consecutive timeouts the instance marks ACPM dead
  and fails every later call with `EFI_DEVICE_ERROR` immediately, so key
  polling never stalls.
- After ExitBootServices the OS owns ACPM. `AcpmQuiesce()`, which the RTC
  library calls from its ExitBootServices handler, waits (bounded) until the
  firmware has consumed every request and drains the response queue. The
  Linux driver then finds clean queues and cannot mistake a stale UEFI
  response for its own; it starts its own sequence numbers from scratch.
  Nothing in these libraries touches ACPM after ExitBootServices.

## 2. gs201 addresses and their confidence

C = confirmed for gs201 from Google's gs201/lynx sources. I = inferred from
gs101 or from driver logic. G = guess.

| Item | Value | Conf. | Source |
|---|---|---|---|
| AP2APM mailbox | `0x18210000` (4 KiB) | C | gs201.dtsi `acpm_ipc` reg[0] "AP2APM MAILBOX" |
| APM SRAM | `0x18500000`, size `0x48000` | C | gs201.dtsi `acpm_ipc` reg[1] "APM SRAM" |
| initdata offset | `0xA000` | C | gs201.dtsi `initdata-base = <0xA000>`. The mainline gs101 value is the same. |
| PMIC channel id | 2 | C | gs201-pmic.dtsi `s2mpg12mfd`/`s2mpg13mfd` `acpm-ipc-channel = <2>`. The mainline gs101 value is the same. |
| Bus field | 0 = S2MPG12, 1 = S2MPG13 | C | s2mpg12-core.c `channel = 0`, s2mpg13-core.c `channel = 1` |
| Doorbell | `INTGR1` (+0x40) = `BIT(id)` | C | Google acpm_ipc.h `APM_INTGR = INTGR1` and acpm_ipc.c `apm_interrupt_gen`. The mainline gs101 mailbox driver does the same. |
| AP pending clear and status | `INTCR0` +0x24, `INTSR0` +0x2C | C | Google acpm_ipc.h |
| Framework and channel layout | see 1.1 | C | Google fw_header/framework.h. Mainline exynos-acpm.c has the identical layout. |
| PMIC message format | see 1.3 | C | Google acpm_mfd.h and acpm_mfd.c. Mainline exynos-acpm-pmic.c is identical. |
| Meaning of return codes 1 and 2 | read/write failed | I | Mainline error map; Google driver messages |
| Timeouts | 100 ms response, 50 ms slot | I | Mainline uses 100 ms and 500 ms; the 50 ms slot timeout is our own choice |
| ACPM is usable at UEFI time (clocks on, firmware running) | | G | ABL runs before us and ACPM runs from power-on. Linux enables no clock for this mailbox on gs201. |
| Memory map | Both windows are inside the platform's 0 to 1 GiB device window | C | `PcdPeripheralWindowBase/Size` in Pixel7a.dsc |

For comparison, gs101 (mainline gs101.dtsi) uses mailbox `0x17610000`, SRAM
`0x02039000` (`0x40000`), initdata `0xA000` and channel 2. **Do not use the
gs101 addresses on gs201.**

## 3. S2MPG12 registers used

| Purpose | (bus, type, reg) | Notes | Conf. |
|---|---|---|---|
| Chip id | (0, 0x0, 0x0B) `COMMON_CHIPID` | Logged by the power-key init | C |
| Power key level | (0, 0x1, 0x0A) `PM_STATUS1` bit 0 `PWRON` | 1 = pressed | C for the register and bit, I for the polarity |
| RTC control | (0, 0x2, 0x00) `RTC_CTRL` | bit 0 `BCD_EN`, bit 1 `MODEL24`. Linux programs `0x02` (binary, 24 h). | C |
| RTC update | (0, 0x2, 0x01) `RTC_UPDATE` | bit 0 `RUDR` (latch for reading), bit 1 `WUDR` (commit time), bit 2 `FREEZE`, bit 4 `AUDR` | C |
| RTC time | (0, 0x2, 0x06..0x0C) | `SEC MIN HOUR WEEK DAY MON YEAR`. Binary. `WEEK` is one-hot (Sunday = bit 0). `HOUR` bit 6 = PM, and Linux sets it for hours 12 and later even in 24 h mode. `YEAR` = year − 2000. | C |

Polarity of `PWRON`: the Google `s2mpg12-irq.c` reads `STATUS1 & PWRON` to
order the release and press edges when both interrupt bits are pending.
`PWRONR` (INT1 bit 1) is reported as a press by `s2mpg12-key.c`. The logic
only makes sense if `PWRON = 1` means the key is pressed now.

## 4. Safety rules (enforced in ExynosAcpmLib)

- **Writes have an allow-list.** Only the main PMIC (bus 0), RTC block
  (type 2), registers `RTC_UPDATE` (0x01) and `MSEC..YEAR` (0x05..0x0C) can
  be written. Everything else returns `EFI_ACCESS_DENIED` before any IPC.
  This includes regulator, buck and LDO registers, `RTC_CTRL`, the sub PMIC
  and every other block.
- **Some reads are refused** because the registers clear on read. Reading
  them would silently acknowledge PMIC interrupts the OS expects to see. The
  refused ranges are COMMON 0x01 and 0x05..0x08 (IBI0..3), PM 0x00..0x05
  (INT1..INT5, plus S2MPG10 INT6), METER 0x00..0x01 and GPIO 0x00..0x01.
- **The power key is strictly read-only** (one `STATUS1` read), and so is
  the GPIO path (one MMIO read of DAT, CON checked, never reconfigured).
- **RTC GetTime writes once.** It writes `RTC_UPDATE` (RUDR 0 → 1, with
  WUDR and AUDR written as 0, a no-op, and every other bit preserved). This
  is required so the PMIC latches fresh counters; both Linux drivers do it on
  every read. Build with `-DS2MPG_RTC_LATCH_ON_READ=FALSE` for a strictly
  read-only GetTime that may return stale time. Boot-time GetTime reads the
  PMIC at most once a minute (`S2MPG_RTC_REFRESH_INTERVAL_S`) and serves the
  rest from the generic timer.
- **RTC SetTime is the only intentional PMIC write.** It writes the 7 time
  registers in one bulk write, then makes a WUDR 0 → 1 edge. It refuses with
  `EFI_UNSUPPORTED` when `RTC_CTRL` is not binary 24 h, because it never
  reprograms `RTC_CTRL`, and when the time is outside 2000..2099.
- **Every wait is bounded:** 50 ms for a request slot, 100 ms for a
  response, 100 ms to settle, 5 × 1 ms for WUDR. ACPM is declared dead after
  2 consecutive timeouts. The power key is disabled after 3 consecutive
  failures.
- Interrupts are masked for at most about 250 ms in the worst case, during a
  settle followed by a timeout. A normal exchange takes tens of µs (unmeasured).

## 5. RTC library (S2mpgRealTimeClockLib)

- **Boot time.** `LibRtcInitialize` reads the PMIC once and caches a pair:
  UTC seconds and the generic-timer count when they were read. `LibGetTime`
  returns the cached seconds plus the elapsed generic-timer time, and
  re-reads the PMIC when the cached value is more than 60 s old. The PMIC
  holds UTC, as Linux writes it. TimeZone and Daylight are applied in the
  same way as `PL031RealTimeClockLib`. `LibSetTime` writes the PMIC and
  updates the cache.
- **Runtime.** This is the conservative choice. ACPM belongs to the OS, so
  `GetTime` is served from the cached value plus the generic timer (no MMIO,
  no DEBUG output). `SetTime`, `GetWakeupTime` and `SetWakeupTime` return
  `EFI_UNSUPPORTED`. The platform should publish an `EFI_RT_PROPERTIES_TABLE`
  that does not set `EFI_RT_SUPPORTED_SET_TIME`, `_GET_WAKEUP_TIME` or
  `_SET_WAKEUP_TIME`; no module in this tree does that yet. The runtime clock
  is only as good as the counter: it does not count across system suspend,
  and an OS that changes the time through its own PMIC driver is not seen.
- **ACPM down.** `LibRtcInitialize` still returns `EFI_SUCCESS`, so that
  RealTimeClockRuntimeDxe installs the RTC architectural protocol that DXE
  needs. `LibGetTime` then returns `EFI_DEVICE_ERROR` while there is no
  cached value; if there is one, it serves that. To get a usable clock
  without the PMIC, select the virtual RTC at build time:

  ```
  !if $(PMIC_RTC) == TRUE
    RealTimeClockLib|Silicon/Google/TensorG2Pkg/Library/S2mpgRealTimeClockLib/S2mpgRealTimeClockLib.inf
  !else
    RealTimeClockLib|EmbeddedPkg/Library/VirtualRealTimeClockLib/VirtualRealTimeClockLib.inf
  !endif
  ```

  A library class maps to exactly one instance, so the choice cannot be made
  at run time.

## 6. Power key (S2mpgPowerKeyLib)

- `S2mpgPowerKeyPressed()` reads `STATUS1.PWRON` through ACPM by default
  (`S2MPG_PWRKEY_SOURCE_ACPM`).
- **GPIO alternative.** gs201-common.dtsi puts `gpa10-0` ("PMIC_PWRON_OD_L")
  in the `key_power` pin group: EINT function (0xF), pull-up, used by
  `gpio_keys`. No gpio-keys button reads that pin; the power key event comes
  from the PMIC driver. The net name says it is the open-drain, active-low
  PWRON line that also goes to the PMIC. Mainline gs101 (Pixel 6) reads its
  power key exactly this way, as `gpio-keys` `<&gpa10 1 GPIO_ACTIVE_LOW>`.
  So on gs201, `gpa10-0` very probably reflects the key (conf. I/G).
  - DAT: `0x180D00E4` bit 0, where 0 means pressed. CON: `0x180D00E0` bits
    3:0, which must be 0x0 (input) or 0xF (EINT). Bank `gpa10` sits at
    +0xE0 in GPIO_ALIVE `0x180D0000` (pinctrl-gs201.c, gs201.dtsi).
  - Select it with `-DS2MPG_PWRKEY_SOURCE=S2MPG_PWRKEY_SOURCE_GPIO` once
    the on-device check below passes. It costs one MMIO read instead of an
    IPC with interrupts masked.
  - Caveat: if ABL did not enable the pull-up, the pin may float when the
    key is released. The PMIC side normally pulls PWRONB up, but that is not
    verified.
- `S2mpgPowerKeyRead(Source, &Pressed)` reads one explicit source, which is
  useful for comparing the two paths. `S2mpgPowerKeyInit()` logs the chip
  id and both readings in DEBUG builds.

How the platform key driver should use it:

1. Call `S2mpgPowerKeyInit()` once in the driver entry point.
2. In the existing periodic poll of the volume keys (for example every
   20–50 ms, timer event at TPL_CALLBACK or TPL_NOTIFY), call
   `S2mpgPowerKeyPressed()`.
3. Debounce: require 2 equal samples.
4. On the press edge, queue `EFI_INPUT_KEY { ScanCode = SCAN_NULL,
   UnicodeChar = CHAR_CARRIAGE_RETURN }`.

Do not act on a long press. Holding the power key for several seconds
triggers the PMIC's own reset, which is outside our control.

## 7. Integration

DEC, to be added by the package owner. Building works without these entries,
but they document the classes:

```
[LibraryClasses]
  ExynosAcpmLib|Include/Library/ExynosAcpmLib.h
  S2mpgPowerKeyLib|Include/Library/S2mpgPowerKeyLib.h
```

Platform DSC `[LibraryClasses]`. `TimerLib`, `TimeBaseLib` and
`UefiRuntimeLib` are already mapped in Pixel7a.dsc.

```
  ExynosAcpmLib|Silicon/Google/TensorG2Pkg/Library/ExynosAcpmLib/ExynosAcpmLib.inf
  S2mpgPowerKeyLib|Silicon/Google/TensorG2Pkg/Library/S2mpgPowerKeyLib/S2mpgPowerKeyLib.inf
  RealTimeClockLib|Silicon/Google/TensorG2Pkg/Library/S2mpgRealTimeClockLib/S2mpgRealTimeClockLib.inf
```

The FDF needs no new lines: `RealTimeClockRuntimeDxe` is already in
Pixel7a.fdf, and the libraries are linked into existing drivers.

These `#define`s should become PCDs. Each can be overridden today with `-D`:

| Define | Default | Header |
|---|---|---|
| `TENSOR_G2_ACPM_MAILBOX_BASE` | `0x18210000` | ExynosAcpmLib.h |
| `TENSOR_G2_ACPM_SRAM_BASE` | `0x18500000` | ExynosAcpmLib.h |
| `TENSOR_G2_ACPM_SRAM_SIZE` | `0x48000` | ExynosAcpmLib.h |
| `TENSOR_G2_ACPM_INITDATA_OFFSET` | `0xA000` | ExynosAcpmLib.h |
| `TENSOR_G2_ACPM_PMIC_CHANNEL_ID` | `2` | ExynosAcpmLib.h |
| `EXYNOS_ACPM_RESPONSE_TIMEOUT_US` | `100000` | ExynosAcpmLib.h |
| `EXYNOS_ACPM_TX_SLOT_TIMEOUT_US` | `50000` | ExynosAcpmLib.h |
| `S2MPG_RTC_PMIC_BUS` | `0` | S2mpgRealTimeClockLib.c |
| `S2MPG_RTC_LATCH_ON_READ` | `TRUE` | S2mpgRealTimeClockLib.c (feature flag) |
| `S2MPG_RTC_REFRESH_INTERVAL_S` | `60` | S2mpgRealTimeClockLib.c |
| `S2MPG_PWRKEY_SOURCE` | `0` (ACPM) | S2mpgPowerKeyLib.h |
| `TENSOR_G2_PWRKEY_GPIO_CON` | `0x180D00E0` | S2mpgPowerKeyLib.h |
| `TENSOR_G2_PWRKEY_GPIO_DAT` | `0x180D00E4` | S2mpgPowerKeyLib.h |
| `TENSOR_G2_PWRKEY_GPIO_PIN` | `0` | S2mpgPowerKeyLib.h |

## 8. On-device test procedure

Run these steps in order and stop at the first surprise. Use a DEBUG build
with the log visible (UART or pstore).

1. **Read the SRAM table by hand** (UEFI Shell, 32-bit MMIO reads only):
   ```
   mm 0x1850A008 -w 4 -MMIO -n      # channel array offset, expect < 0x48000
   mm 0x1850A018 -w 4 -MMIO -n      # AP channel count, expect a small number (1..32)
   ```
   Then, with `D = 0x18500000 + offset + 2*72` (assuming index = id), read
   `D+0x00` (expect 2), `D+0x0C` (expect 1), `D+0x34` (qlen) and `D+0x38`
   (mlen, expect 16 or more). If the Shell faults on these reads, the window
   is not mapped or not accessible: stop.
2. **Boot with the power-key library in the platform key driver.** Expect
   log lines like these:
   `ExynosAcpm: ch 2 type 1 poll 1 qlen … mlen …`,
   `S2mpgPowerKey: main PMIC CHIPID 0x..`,
   `S2mpgPowerKey: PMIC STATUS1 says released`,
   `S2mpgPowerKey: GPIO gpa10-0 says released`.
   Reboot while holding the power key (or volume-down plus power, as your
   flow allows) and check that both report "pressed". A timeout, or
   "unusable PMIC channel descriptor", means the addresses or the layout are
   wrong.
3. **Power key as Enter.** In the boot menu, press and release the power key
   repeatedly: exactly one Enter per press. If the GPIO and ACPM readings
   agreed in step 2, rebuild with the GPIO source and repeat.
4. **RTC read.** In the Shell, run `date` and `time`. They must match UTC as
   set by Android (Settings shows local time; compare with
   `adb shell date -u` taken just before rebooting into UEFI). Run them again
   after 2 minutes: they must advance correctly, which exercises the
   refresh. Do **not** test `SetTime` until reads are proven.
5. **RTC write.** Turn off automatic time in Android first. Run
   `time 12:00:00`, then `time` to read it back, reboot to Android and check
   `adb shell date -u`. Then restore the correct time.
6. **Hand-over.** Boot Linux or Android from UEFI and check dmesg for ACPM
   errors (`acpm_ipc`, `Invalid seq_num`, timeouts) and for the s2mpg12 RTC
   probe. Check that `hwclock -r` (or the RTC sysfs files) works.

## 9. Known risks and open questions

- No hardware validation of anything: the addresses, the APM SRAM layout as
  seen by the firmware that ships on lynx, the response format, and the
  `PWRON` polarity.
- The mailbox clock gating and the accessibility of the APM SRAM to the
  non-secure world at UEFI time are assumed (Linux accesses both from EL1).
- `ap_poll = 0` on the PMIC channel is tolerated with a warning, and the
  queue is still polled. The Google driver would use interrupts there.
- Cross-driver sequence-number reuse is only probabilistically avoided
  (instances are seeded separately, transactions are atomic, and late
  responses are collected before every request). A response arriving more
  than 100 ms late during another driver's transaction could in principle be
  matched to the wrong request.
- RTC GetTime writes `RTC_UPDATE`; see the safety rules.
- The runtime RTC is derived from the generic timer and will drift or miss
  suspend time. OSes are expected to use their own PMIC RTC driver.
- The power-key GPIO path is unverified. See section 6.

## Sources

- Google, Pixel 7a kernel, branch `android-gs-lynx-6.1-android16`:
  - `kernel/devices/google/gs201`: `dts/gs201.dtsi` (`acpm_ipc`, `pinctrl_0`),
    `dts/gs201-pmic.dtsi` (`s2mpg12mfd`, `s2mpg13mfd`), `dts/gs201-common.dtsi`
    (`key_power`, `gpio_keys`), `dts/gs201-pinctrl.dtsi`.
  - `kernel/google-modules/soc/gs`: `drivers/soc/google/acpm/acpm_ipc.c`,
    `acpm_ipc.h`, `acpm_mfd.c`, `fw_header/framework.h`;
    `include/soc/google/acpm_ipc_ctrl.h`, `acpm_mfd.h`;
    `drivers/mfd/s2mpg12-core.c`, `s2mpg12-irq.c`, `s2mpg13-core.c`;
    `drivers/rtc/rtc-s2mpg12.c`; `drivers/input/keyboard/s2mpg12-key.c`;
    `include/linux/mfd/samsung/s2mpg12-register.h`, `rtc-s2mpg12.h`;
    `drivers/pinctrl/gs/pinctrl-gs201.c`.
- Linux mainline (gs101): `drivers/firmware/samsung/exynos-acpm.c`,
  `exynos-acpm-pmic.c`, `drivers/mailbox/exynos-mailbox.c`,
  `drivers/mfd/sec-acpm.c`, `drivers/rtc/rtc-s5m.c`,
  `include/linux/mfd/samsung/rtc.h`, `s2mpg10.h`,
  `arch/arm64/boot/dts/exynos/google/gs101.dtsi`,
  `gs101-pixel-common.dtsi`.
