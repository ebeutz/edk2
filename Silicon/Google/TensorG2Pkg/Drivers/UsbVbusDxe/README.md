# UsbVbusDxe: USB-C VBUS source (OTG) for the Pixel 7a (lynx)

This driver lets UEFI power a bus-powered USB device, such as a keyboard or a
flash drive on an OTG adapter, from the Pixel 7a's USB-C port. It produces
`TENSOR_G2_USB_VBUS_PROTOCOL` (`Include/Protocol/TensorG2UsbVbus.h`).
`TensorG2UsbDxe` calls `SetVbus(TRUE)` after it switches DWC3 to host mode,
and calls `SetVbus(FALSE)` at ExitBootServices.

> **Status: nothing here has run on hardware.** All register values come from
> Google's Pixel kernel sources and device trees, listed below. The driver
> builds cleanly as DEBUG and RELEASE. Read "Risks" before the first boot.

Files:

| File | Purpose |
|---|---|
| `UsbVbusDxe.c` | Probe, `SetVbus`/`GetVbus`, ExitBootServices restore |
| `UsbVbusDxe.h` | Tunables (`UVB_*`; these are candidate PCDs) and driver state |
| `Max77759.h` | MAX77759 TCPC, PMIC/MAXQ and charger register facts |
| `../../Library/ExynosHsI2cLib/` | Polling HSI2C master (auto mode, repeated start, timeouts, bus recovery) |
| `../../Include/Library/ExynosHsI2cLib.h` | Library API |

## 1. Sources

All Google sources are on android.googlesource.com, on branch
`android-gs-lynx-6.1-android16`:

| Tag | Location |
|---|---|
| `[LYNX]` | `kernel/devices/google/lynx` `dts/`: `gs201-lynx-mp1_0.dts`, `gs201-lynx-common.dtsi`, `gs201-lynx-usecases.dtsi`, `gs201-lynx-charging.dtsi` |
| `[GS201]` | the `gs201/` dts copied in the same tree: `gs201-common-typec.dtsi`, `gs201-cloudripper-battery.dtsi`, `gs201-usi.dtsi`, `gs201-pinctrl.dtsi`, `gs201.dtsi`, `gs201-max20339-ovp.dtsi` |
| `[TCPC]` | `kernel/google-modules/soc/gs` `drivers/usb/typec/tcpm/google/`: `tcpci_max77759.c`, `tcpci_max77759_vendor_reg.h`, `google_tcpci_shim.c` |
| `[BMS]` | `kernel/google-modules/bms`: `max77759_charger.c`, `max77759_usecase.c`, `max77759_usecase.h`, `max77729_pmic.c`, `max77759_maxq.c`, `max77759_A1_regs.h`, `max77759_regs.h` |
| `[I2C]` | `kernel/google-modules/soc/gs` `drivers/i2c/busses/i2c-exynos5.c`, plus mainline Linux `drivers/i2c/busses/i2c-exynos5.c` |
| `[CMU]` | `kernel/google-modules/soc/gs` `drivers/soc/google/cal-if/gs201/cmucal-sfr.c` |
| `[PANTAH]` | `kernel/devices/google/pantah` `dts/` (Pixel 7/7 Pro): `gs201-ravenclaw-usecases.dtsi`, `gs201-ravenclaw-typec.dtsi` |
| `[TCPCI]` | mainline Linux `include/linux/usb/tcpci.h` (USB-IF TCPCI register map) |

The Linux sources are GPL and were used only as a reference for register
facts. The code in this driver and library is original and BSD-2-Clause-Patent.

Confidence labels: **C** means it is stated in the lynx sources (not measured).
**I-p7** means it is inferred from Pixel 7 or shared gs201 code. **G** means
it is a guess.

## 2. Chips, bus and addresses

| Item | Value | Conf. | Source |
|---|---|---|---|
| USB-C port controller | **MAX77759 TCPC**, I2C `0x25`, `compatible = "max77759tcpc"`. It is DRP with `try-power-role = "sink"`; its source PDO is 5 V / 900 mA. Its interrupt is `gpa9-7`, which is not used here. | C | `[GS201]` gs201-common-typec.dtsi, which `[LYNX]` gs201-lynx-common.dtsi includes through gs201-common.dtsi |
| PMIC / top block | **MAX77759 "MW"**, I2C `0x66` (DT node `max77729pmic@66`, commented "also as max77759 pmic"). `PMIC_ID` = `0x3B`. It hosts the MAXQ mailbox and GPIO5/GPIO6. | C | `[GS201]` gs201-cloudripper-battery.dtsi (included by lynx); `[BMS]` max77759.h |
| Charger | **MAX77759 charger**, I2C `0x69` (`max77759chrg@69`). It is the "main-charger" on lynx. | C | same; `[LYNX]` gs201-lynx-charging.dtsi |
| Fuel gauge | MAX77759 FG at `0x36`; not used here | C | same |
| OTG power path | **External boost only** (`max77759,ext-otg-only`). The boost is enabled by `bst-on = <&max777x9_gpio 4>` ("MW: OTG_BOOST_EN" = MAX77759 GPIO5, reached through MAXQ). It is switched onto VBUS by a load switch on the TCPC `EXT_BST_EN` pin (`extbst-ctl = <&max77759_tcpc_gpio 0>` = TCPC vendor register `0x92` bit 0). `extbst-mode = <&s2mpg12_gpio 4>` is used only for WLC+OTG on lynx (`max77759,wlc-otg-extbst-en`). | C | `[LYNX]` gs201-lynx-usecases.dtsi; `[BMS]` max77759_usecase.c |
| External boost IC part number | Unknown. A comment says "TPS61372 P1.1+" for `ext_bst_mode`. The typec DTS says "Extboost can only do ~1A", so the source PDO is limited to 900 mA. | G | `[BMS]` max77759_usecase.h; `[GS201]` gs201-common-typec.dtsi |
| Input OVP | `ovp-present`, SLG59H1313C (the DT comment calls it the "Default OVP IC"). It is controlled by `in-switch-gpio = <&max777x9_gpio 5 ACTIVE_LOW>` (MAX77759 GPIO6). Lynx does **not** include the MAX20339 OVP/load-switch node (`gs201-max20339-ovp.dtsi` is not in the include chain). | C | `[GS201]` gs201-common-typec.dtsi; `[LYNX]` include list |
| Wireless charger | Present: `p9xxx_gpio` is used for `cpout-ctl`/`cpout-en`. Plain USB OTG does not touch it. | C | `[LYNX]` gs201-lynx-usecases.dtsi, gs201-lynx-wcharger.dtsi |
| HSI2C instance | **hsi2c_13 @ `0x10D60000`** (PERIC1 USI13), compatible `samsung,exynos5-hsi2c`, `samsung,usi-i2c-v2`, bus speed 400 kHz, `default-clk = 200 MHz` | C | `[GS201]` gs201-usi.dtsi, gs201-cloudripper-battery.dtsi |
| USI mode select | `sysreg_peric1` `0x10C21000` + `0x14`, bits [2:0] = `0x4` (I2C) | C | `[GS201]` gs201-usi.dtsi; `[I2C]` `USI_I2C_SW_CONF` |
| USI_CON / USI_OPTION | HSI2C base + `0xC4` / `0xC8`. USI_CON bit 0 (RESET) must be 0. | C | `[I2C]` |
| Pins | `gpp25-0` (SCL) and `gpp25-1` (SDA), function 2. GPIO_PERIC1 is at `0x10C40000`; the gpp25 bank is at `+0xA0`. | C | `[GS201]` gs201-pinctrl.dtsi, gs201.dtsi; soc/gs pinctrl-gs201.c |
| IPCLK | CMU_PERIC1 `0x10C00000`. The USI13 IPCLK gate is at `+0x2050` and the PCLK gate at `+0x2054` (CG_VAL bit 21, MANUAL bit 20). QCH_CON is at `+0x3048`, MUX at `+0x660` and DIV at `+0x1818`. The driver only reads these. | C | `[CMU]` |
| ABL leaves hsi2c_13 clocked and configured | Probably true: ABL shows battery/charging state, so it must talk to the MAX77759. The driver logs the clock gates and the timing registers it finds, and keeps ABL's timing if it is non-zero. | G | inference |

### Pixel 7 (panther/cheetah) differences (I-p7)

`[PANTAH]` ravenclaw-usecases uses the same `bst-on`/`extbst-ctl`/`ext-otg-only`
settings. It differs from lynx in these ways:

- It has no `wlc-otg-extbst-en` and uses the `otg-fccm-vbatt-*` bounds. For
  plain OTG, Pixel 7 therefore also drives `extbst-mode` (S2MPG12 GPIO4,
  reached over ACPM, not I2C), depending on VBATT.
- It uses `bst-lsw-sequence` and `ls2-en` for reverse wireless charging.

This driver follows the lynx flow only. On a Pixel 7 the S2MPG12 FCCM step
would be missing.

## 3. Register sequences

All accesses are single-byte I2C register accesses on hsi2c_13. Every write
is logged at `DEBUG_INFO` as `UsbVbus: W <chip>[reg] old -> new (why)`.
Read-modify-writes are read back, and a mismatch is logged as a warning.

### 3.1 Probe (driver entry)

1. Read the CMU_PERIC1 USI13 gates. If a gate is forced off (`MANUAL=1,
   CG_VAL=0`), the driver does not touch the bus and the probe fails.
2. `ExynosHsI2cInit`:
   - If needed, set SW_CONF to I2C (`0x10C21014` [2:0] = 4).
   - Check the gpp25-0/1 mux and set it to function 2 if it is wrong.
   - Clear USI_CON.RESET if it is set.
   - Capture TIMING_FS1/2/3.
   - Set `CTL.SW_RST` and clear it again.
   - Write the captured timing back. If all three were 0, compute timing
     from 200 MHz and 400 kHz, as the Linux fast-mode formulas do.
   - Set `CTL = MASTER` and `CONF |= AUTO_MODE`.
3. TCPC: `VENDOR_ID` (expected `0x0B6A`, a warning only), `PRODUCT_ID` low byte
   = `0x59` (required) and `BCD_DEV`. Wait up to 2 s for
   `POWER_STATUS.UNINIT` = 0.
4. PMIC: `PMIC_ID` = `0x3B` (required). Also logs the revision, device ID and
   firmware revision.
5. Charger: reading `CHG_INT_OK` must succeed.
6. Save these registers:
   - TCPC: TCPC_CTRL `0x19`, ROLE_CTRL `0x1A`, POWER_CTRL `0x1C`,
     CC_STATUS `0x1D`, POWER_STATUS `0x1E`, VENDOR_EXTBST_CTRL `0x92` and
     VENDOR_USBSW_CTRL `0x93`.
   - Charger: CHG_CNFG_00 `0xB9`, \_06 `0xBF`, \_11 `0xC4`, \_12 `0xC5` and
     \_18 `0xCB`.
   - The MAXQ GPIO control byte (opcode `0x23`).
7. GPIO5 must be configured as an output. `max77759_gpio_set()` refuses
   otherwise, and this driver does the same.
8. If `POWER_STATUS.DBG_ACC_CON` is set (the SBU UART debug cable), the driver
   never touches the CC lines.

If any step fails, the protocol is still installed. `SetVbus(TRUE)` then
returns `EFI_DEVICE_ERROR`, and the reason is logged at entry and on every
call.

### 3.2 MAXQ opcode (used for GPIO5), from `[BMS]` max77759_maxq.c

1. `pmic[0x64] <- 0x80` clears UIC_INT1.APCMDRESI (write 1 to clear, as
   the Linux IRQ handler does).
2. Burst-write `pmic[0x81..] <- opcode, payload` (AP_DATAOUT0...).
3. `pmic[0xA1] <- 0x00` (AP_DATAOUT32) starts the command, because the
   request is shorter than 33 bytes.
4. Poll `pmic[0x64]` bit 7 for up to 200 ms. Linux waits for the
   interrupt, or sleeps 200 ms in poll mode. Then `pmic[0x64] <- 0x80`.
5. Read the reply from `pmic[0xB1..]`. Byte 0 must echo the opcode.
6. GPIO control byte: bit 2 = GPIO5 direction (1 = output), bit 3 = GPIO5
   value, bit 5 = GPIO6 direction, bit 6 = GPIO6 value. Read with opcode
   `0x23` (reply `[0x23, ctrl]`); write with opcode `0x24`, payload `ctrl`.
   Only the GPIO5 value bit is changed.

### 3.3 `SetVbus(TRUE)`

The calls run at `TPL_NOTIFY` and use only busy-wait delays.

**A. Pre-checks**, which return `EFI_NOT_READY` and change nothing. They
mirror the Linux interlocks: `max77759_get_otg_usecase()` returns
"buck_on with OTG" -EINVAL, and `ext_bst_en_gpio_set()` is vSafe0V-aware.

- If `tcpc POWER_STATUS.DBG_ACC_CON` is set, stop (debug accessory).
- If `POWER_STATUS.VBUS_DET` = 0, send `tcpc COMMAND <- 0x33`
  (ENABLE_VBUS_DETECT, as the generic TCPCI init does). This is undone later.
- If `POWER_STATUS.VBUS_PRES` = 1 or `chg CHG_INT_OK.CHGIN_OK` = 1, a charger
  or host is attached: return **EFI_NOT_READY**.
- If `CHG_INT_OK.WCIN_OK` = 1 (wireless charging), return EFI_NOT_READY.
  Lynx would need the separate USB_OTG_WLC_RX use case, which is not
  implemented.
- If `CHG_CNFG_00.MODE` is not 0, 4 or 5, return EFI_NOT_READY.
- If `EXTENDED_STATUS.VSAFE0V` = 0, return EFI_NOT_READY.

**B. CC attach.** This follows TCPM with `max77759_start_toggling()` and
`google_tcpci_shim_set_cc`/`set_polarity`.

- On the first call only (arming):
  - `tcpc POWER_CTRL` &= ~AUTO_DISCHARGE (bit 4)
  - `tcpc 0x92 <- 0` (EXTBST off "upon toggling", b/223078393)
  - `tcpc ROLE_CTRL <- 0x45` (DRP, Rp default, CC1 = CC2 = Rp)
  - `tcpc TCPC_CTRL |= 0x40` (EN_LK4CONN_ALRT)
  - `tcpc COMMAND <- 0x99` (LOOK4CONNECTION)
  - Poll CC_STATUS for up to 300 ms.
- On later calls, CC_STATUS is read once. `TensorG2UsbDxe` retries every 1 s
  on EFI_NOT_READY, and each retry costs a few I2C reads.
- CC_STATUS outcomes:
  - Still toggling: EFI_NOT_READY. Toggling stays armed.
  - ConnectResult = Rd, i.e. the partner is a source: EFI_NOT_READY. Toggling
    is not restarted while the partner remains, to avoid charger churn.
  - Rd on both CC lines (debug accessory): restore the CC lines to ABL's
    values and never touch them again.
  - Rd on exactly one CC:
    - `tcpc ROLE_CTRL <- 0x05` (Rp default on both, DRP off), then wait
      200 ms (tCCDebounce).
    - Re-check that Rd is still on that CC.
    - `tcpc ROLE_CTRL <- 0x0D` (CC1 Rp, CC2 open) or `0x07` (CC2 Rp, CC1 open).
    - `tcpc TCPC_CTRL <- 0x00` or `0x01` (ORIENTATION).
- Re-run the pre-checks in case a source appeared during the debounce.

**C. Power on.** This is the lynx `GSU_MODE_STANDBY -> GSU_MODE_USB_OTG`
transition (`max77759_mode_callback` → `max77759_set_insel` →
`gs101_to_usecase` → `gs101_standby_to_otg` → `gs101_otg_enable`, which takes
the `vin_is_valid < 0` path), preceded by the shim's `set_vbus(source=1,
sink=0)`:

1. Send `tcpc COMMAND <- 0x44` (DISABLE_SINK_VBUS), then
   `tcpc COMMAND <- 0x77` (SRC_VBUS_DEFAULT).
2. Insel, "all OTG cases MUST mask CHGIN":
   - If CHGPROT is locked, set `chg CHG_CNFG_06 |= 0x0C` (CHGPROT = 0b11,
     unlock).
   - `chg CHG_CNFG_12`: CHGINSEL (bit 5) = 0, WCINSEL (bit 6) = 1.
   - Restore `CHG_CNFG_06` CHGPROT to the saved value.
3. `chg CHG_CNFG_11 <- 0x00` (VBYPSET, 5000 mV: lynx has no
   `max77759,usb-otg-mv`, so the default is 5000).
4. `chg CHG_CNFG_18 |= 0x08` (OTG_V_PGM).
5. Set MAX77759 GPIO5 = 1 through MAXQ (OTG_BOOST_EN, external boost on).
   Then wait 5 ms.
6. Require `EXTENDED_STATUS.VSAFE0V` = 1. If VBUS is not at vSafe0V, the
   kernel toggles the input OVP here; this driver aborts instead. Then
   `tcpc 0x92 <- 0x01` (EXT_BST_EN: the load switch connects the boost to
   VBUS) and wait 30 ms.
7. `chg CHG_CNFG_00`: MODE (bits [3:0]) = 0 (ALL_OFF) and CP_EN (bit 5) = 0.
   The other bits are kept. With the external boost, the charger itself stays
   off.
8. Verify that `tcpc POWER_STATUS.VBUS_PRES` = 1 within 200 ms. The driver
   also logs SOURCING_VBUS, SRC_HI_VOLT and the VBUS voltage. If the check
   fails, it restores everything and returns `EFI_DEVICE_ERROR`.
9. `tcpc 0x93 <- 0x09` (USBSW_CONNECT, the D+/D- switch;
   `enable_data_path_locked()` does this for the host role).

Any failure in C restores everything from section 3.4 and returns
EFI_DEVICE_ERROR.

### 3.4 `SetVbus(FALSE)`, ExitBootServices and rollback

This follows the order of `gs101_to_standby()` from USB_OTG. Only the steps
that the enable path actually performed are undone.

1. `tcpc 0x93 <- saved`.
2. `tcpc 0x92 <- 0` (load switch off), then GPIO5 = 0 through MAXQ (boost
   off), then wait 100 ms. The power-path controls are always forced **off**,
   never restored to "on". If both writes fail, the driver stops at this point
   and leaves CHGIN masked.
3. `chg CHG_CNFG_00 <- saved`. Linux writes ALL_OFF here; this driver restores
   ABL's value instead.
4. `chg CHG_CNFG_11 <- saved`, then `CHG_CNFG_18.OTG_V_PGM <- saved`.
5. Unlock CHGPROT, then `CHG_CNFG_12` CHGINSEL/WCINSEL `<- saved`, then
   re-lock CHGPROT.
6. `tcpc COMMAND <- 0x66` (DISABLE_SRC_VBUS). If ABL had the TCPC sinking,
   also send `0x55` (SINK_VBUS).
7. `tcpc ROLE_CTRL`, `TCPC_CTRL` and `POWER_CTRL <- saved`. If ABL was
   DRP-toggling, send `COMMAND <- 0x99` to restart toggling.
8. If the driver enabled VBUS detection, send `COMMAND <- 0x22`.
9. Log the time to vSafe0V (at most 500 ms).

The driver's own ExitBootServices event runs at TPL_NOTIFY. `TensorG2UsbDxe`'s
handler runs at TPL_CALLBACK and also calls `SetVbus(FALSE)`. Both paths are
idempotent.

### 3.5 Deviations from the kernel (deliberate)

- **Skipped:** `gs101_wlc_en()` (p9xxx `cpout-en`), the OVP toggle
  (`ovp_operation`) and the BCL USB vote. They concern the wireless charger,
  the input OVP and thermal throttling, and are not part of the plain OTG
  power path. In the standby state, `cpout-en` is already 1.
- **Order on disable:** the kernel restores INSEL before it turns the boost
  off. This driver turns the power path off first.
- **Waiting:** MAXQ completion is polled instead of interrupt-driven.
- **No PD:** USB-PD is not used. The partner gets Rp default (500/900 mA),
  which is what an OTG adapter expects.

## 4. Requested PCDs (currently `#define`s in `UsbVbusDxe.h`)

Add these to `TensorG2Pkg.dec` under `[PcdsFixedAtBuild, PcdsPatchableInModule]`:

```
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusI2cBase|0x10D60000|UINT64|0x00000040
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusI2cUsiSwConfAddr|0x10C21014|UINT64|0x00000041
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusI2cGpioBankBase|0x10C400A0|UINT64|0x00000042
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusI2cBusHz|400000|UINT32|0x00000043
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusI2cSourceClockHz|200000000|UINT32|0x00000044
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusCmuPeric1Base|0x10C00000|UINT64|0x00000045
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusTcpcAddress|0x25|UINT8|0x00000046
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusPmicAddress|0x66|UINT8|0x00000047
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusChargerAddress|0x69|UINT8|0x00000048
gTensorG2PkgTokenSpaceGuid.PcdUsbVbusCcArmPollMs|300|UINT32|0x00000049
```

Also add this to `[LibraryClasses]`:

```
##  @libraryclass  Polling Exynos HSI2C (USI v2) I2C master.
ExynosHsI2cLib|Include/Library/ExynosHsI2cLib.h
```

## 5. On-device test procedure

1. Build DEBUG with `PcdDebugPrintErrorLevel` including `DEBUG_INFO`
   (`0x40`), plus `DEBUG_VERBOSE` (`0x00400000`) for the per-retry logs.
   Include `UsbVbusDxe` and `TensorG2UsbDxe` in the FV. The peripheral window
   `0x0`–`0x40000000` must be mapped as device memory; it already is in
   `Pixel7a.dsc`.
2. **Boot with nothing in the USB-C port.** That is, `fastboot boot`, then
   unplug the cable before DXE if your flow allows it. Otherwise expect
   "VBUS already present" while the PC is attached. Check the following in the
   log:
   - `CMU_PERIC1 USI13:` the gates are not forced off.
   - `HsI2c@0x10d60000: found ... FS1/FS2/FS3`. Non-zero values mean ABL
     configured the bus.
   - `TCPC 0x25: VID=0x0b6a PID=0x59`, `PMIC 0x66: PMIC_ID=0x3b` and the
     `saved:` line. Record these values: they are ABL's state.
   - `MAXQ GPIO control 0x..: GPIO5 out=0`.

   If the boot hangs at the first HSI2C access, the USI13 clock or power
   domain is off (see Risks).
3. **Negative test:** with a charger attached, the host driver's retry should
   log `not sourcing VBUS: VBUS already present` once. No `W` lines may appear
   except the optional `ENABLE_VBUS_DETECT`.
4. **Positive test:** attach an OTG adapter and a USB device that has an LED,
   or put a USB-C power meter between the phone and the adapter. Look for
   `sink (Rd) on CCx`, then the `W` lines of section 3.3 C, then
   `POWER_STATUS=0x.. (VBUS_PRES=1 ...) VBUS~5000 mV` and `VBUS is ON`. The
   meter should read about 5 V. A keyboard should enumerate in the shell
   (`devtree`, or by typing).
5. **Hot-plug:** start with nothing attached; the log shows "no partner yet"
   at VERBOSE level. Then plug in the adapter. Within about 1 s, VBUS should
   come up.
6. **Exit test:** run `exit` or boot an OS. Expect `restore (ExitBootServices)`,
   the `W` lines of section 3.4, `VBUS reached vSafe0V`, and an
   `after restore` dump that matches the `saved:` line. Check that the meter
   drops to 0 V. After Android boots, plug in a charger and confirm that it
   charges, and that OTG still works from Android.
7. **If VBUS_PRES never appears:**
   - Compare `reads back` warnings: CHGPROT may block a register.
   - Check the MAXQ reply (GPIO5 value bit 3 should be set after step 5) and
     `tcpc[0x92]`.
   - Check `FAULT_STATUS`.

   The driver rolls back by itself. Do not retry with modified values
   before you understand the logs.

## 6. Risks

- **Not run on hardware.** The register sequence comes from source code, not
  from measurements.
- **Clocks and power domain:** the driver assumes that ABL leaves PERIC1 and
  the USI13 clocks on. It only checks the manual gate bits. If PERIC1 is power
  gated, the first access can hang or abort. In that case the platform has to
  enable the clock first: CMU writes are not done here.
- **ABL timing:** if ABL never used hsi2c_13, the driver computes timing from
  an *assumed* 200 MHz IPCLK, the DT `default-clk` that Linux sets itself. A
  different real IPCLK gives a different SCL rate. The MUX/DIV values are
  logged so this can be checked.
- **MAXQ firmware:** GPIO5 is controlled by the MAX77759's internal MCU. If ABL
  has not left GPIO5 configured as an output, the driver refuses to proceed,
  as Linux does. The driver never changes the GPIO direction.
- **The effect of `SRC_VBUS_DEFAULT`** on the MAX77759 is unknown. It is sent
  only because the Google shim sends it. The real power path is the external
  boost and the load switch.
- **No overcurrent handling beyond hardware:** the external boost is limited to
  about 1 A. A device that draws more may trip the boost or the TCPC. The
  driver does not monitor this after `SetVbus(TRUE)` returns.
- **Debug UART cable:** a debug accessory is detected (DBG_ACC_CON, or Rd on
  both CC lines) and then left alone. Toggling, while it is armed, can briefly
  disturb an accessory that is attached later.
- **Charger watchdog:** if ABL enabled the charger watchdog
  (`CHG_CNFG_18.WDTEN`) and nobody services it, the charger may revert its
  configuration during a long UEFI session. That is out of scope here; the
  value is logged.
