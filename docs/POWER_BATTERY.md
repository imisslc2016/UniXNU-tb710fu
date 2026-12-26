# Power Modes, Battery & ADSP Transport

## 1. Native macOS Energy Modes (`tb710fu-power-mode`)

macOS System Settings (**Battery → Energy Mode**) and `pmset powermode` map to `kern.tb710fu_power_mode` (`0` = Automatic, `1` = Low Power, `2` = High Power), controlling CPU/DDR budgets, idle wakeups, and GPU floor in `Tb710fuCpuFreq` and `Tb710fuA750` while keeping thermal throttling active.

Install and verify via [`tools/tb710fu-controls/`](../tools/tb710fu-controls/):

```sh
sudo pmset -c powermode 2   # AC: 0=Auto, 1=Low, 2=High
sudo pmset -b powermode 0   # Battery: 0=Auto, 1=Low, 2=High
/usr/local/bin/tb710fu-power-mode --status
sysctl kern.tb710fu_power_mode
```

The LaunchDaemon `/Library/LaunchDaemons/com.tb710fu.power-mode.plist` starts before login and keeps `kern.tb710fu_power_mode` synchronized with `pmset` changes.

## 2. Battery & Charger Hardware Architecture

Publish `AppleRawExternalConnected` alongside `ExternalConnected` whenever
the controller has a known external supply state. A full battery or a weak
USB port can have external power and no positive battery current. Use the
same connection bit for both keys. Preserve the last published value if
the supply state is unavailable.

For a board check, sample `pmset -g batt` alongside `ioreg -r -c Tb710fuBattery -l`.
Compare both connection properties and `CurrentCapacity` against the system
percentage while it changes. Repeat with the cable detached and while
charging. The connection bit neither selects a power profile nor measures
charger input. The tested USB-connected discharge path tracked the gauge.
An earlier charging session stalled at 47% in the system view. Recheck the
rising percentage under the same charger before closing that case.

TB710FU has no direct AP-side fuel-gauge or charger ADC node; battery and USB-C PD telemetry are served by the ADSP over PMIC GLINK (`PMIC_RTR_ADSP_APPS`, remote-pid 2, `qcom_battmgr` protocol):

- **Property table (board-specific, from `qti_battery_charger.ko`)**: `status=0`, `present=2`, `capacity=4`, `volt_now=7`, `curr_now=9`, `chg_ctrl_lim=10`, `chg_ctrl_lim_max=11`, **`temp=12`**, `chg_counter=14`, `cycle_count=15`, `chg_full_design=16`, `chg_full=17`, `ttf_avg=19`, `tte_avg=20` (shifted by +1 vs SM8550 `sheng` from index 10 onward).
- **Notifications**: `0x30`/`0x32`/`0x34` (property family), `0x80` (status), `0x81` (slow info refresh), `0x83` (charging state). Occasional `-110` (`ETIMEDOUT`) responses skip a single field without dropping the last valid charger state.
- **UCSI**: Enabled alongside `battery=1` (disable with `tb710fu-ucsi=0`) for connector change refreshes and USB-C PD status (`ioreg -r -c Tb710fuBattery -w0`, CDC `power` command).

## 3. Package Layout & ADSP Addresses (`package/Tb710fuAdsp/`, `package/Tb710fuPower/`)

- **`package/Tb710fuPower/`**: `Tb710fuBattmgr.c` (codec), `Tb710fuPowerLink.h` (transport contract), `Tb710fuBattery.cpp` (`IOPMPowerSource` + PMIC-GLINK `AppleSMC`).
- **`package/Tb710fuAdsp/`**: `QcomSmem`/`Smp2p`/`Glink`/`Qmp`/`Rpmh`/`Mdt` + `Tb710fuAddon.c` (`NGPUADD2` reader) + `Tb710fuAdspFirmware.c` + `Tb710fuAdsp.cpp`.
- **SM8650 Constants**: PAS `1` (`adsp.mbn`), DTB PAS `0x24` (`adsp_dtb.mbn`), SMEM `0x81d00000 + 0x200000` (TCSR hwlock 3), SMP2P `443/429`, IPCC `0x406000` (SPI 229, LPASS client 3), AOSS QMP `0x0c300000 + 0x400`, Apps RSC `0x17a20000` DRV2 (TCS `+0xd00`, SPI 5), `cmd-db` `0x81c60000`, `adspslpi` `0x9df00000 + 0x4080000`, `q6-adsp-dtb` `0x9de80000 + 0x80000`, GLINK items `478/479/480`.
- **Firmware**: `adsp.mbn` + `adsp_dtb.mbn` are carried compressed in the `vendor_boot` boot addon (`EFI/UniXNU/firmware/Adsp/`) with `/private/var/firmware/qcom/sm8650/xiaoxin/gt/` VFS fallback.

## 4. Boot Arguments & Verification

- `adsp=1` (read-only survey) / `adsp=2` (start ADSP + GLINK, required for battery/audio/sensors).
- `battery=1` (enable `IOPMPowerSource` + UCSI), `tb710fu-ucsi=0` (disable UCSI), `adsp-fw=DIR` (override firmware path), `usb-sdp-ma=N` (`0..3000` mA SDP limit, default `0`).
- **Host test**:
  ```sh
  python3 scripts/check-tb710fu-power-host.py
  ```
- **Limits**: When `adsp=2` or firmware is absent, `Tb710fuBattery` refuses to invent percentages (`native_battery_stats[0]` records `-1`/`-2`).
