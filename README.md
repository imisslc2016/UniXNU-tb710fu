# TB710FU · Native macOS 27.3 on Lenovo Xiaoxin Pad Pro GT

Clean-room [UniXNU](https://github.com/UniXNU/UniXNU) port bringing native **macOS 27.3 (`26C5035r`, arm64e)** to the **Lenovo Xiaoxin Pad Pro GT (`TB710FU`, Qualcomm Snapdragon 8 Gen 3 / `SM8650Q-AB` 6-core)** — booting from internal UFS APFS into a **60/120/144 Hz zero-copy 4-pipe DPU + Adreno 750 NativeMetal** desktop with **5 Gbps USB 3.0 OTG**, **Iris33 hardware H.264/HEVC decode & encode**, **four-speaker AudioReach playback & dual-mic capture**, **Lenovo 3-pin Pogo keyboard & touchpad**, **STK6B9X auto-brightness & gravity auto-rotate**, **front & rear Virtual UVC camera**, **native Wi-Fi 7 & Bluetooth**, **NT36532 touchscreen**, and **ADSP GLINK battery telemetry**.

> **Status**: [`STATUS.md`](STATUS.md) · **Build & Flash Skill (中文)**: [`docs/skills/tb710fu-build-flash/SKILL.md`](docs/skills/tb710fu-build-flash/SKILL.md) · **Sponsor**: [赞赏码](assets/sponsor/reward-qrcode.png) · [说明](docs/SPONSOR.md)

See [CPU and GPU idle policy](docs/PERFORMANCE_IDLE.md) for the automatic
mode, thermal limits and the read-only counters.

## Hardware Target

| Component | Lenovo TB710FU Specification |
| --- | --- |
| **SoC** | Qualcomm Snapdragon 8 Gen 3 (`SM8650Q-AB`, 6-core: 1× X4 + 3× A720 + 2× A520) |
| **GPU** | Qualcomm Adreno 750v2 (`0x43051401`, GMU + HFI + SMMU, DCVS up to 903 MHz, zero Vulkan / zero Turnip) |
| **Display** | 11.1" 3200 × 2000 60/120/144 Hz LCD (`lenovo,nt36532-wqhd`), 4-pipe zero-copy DPU direct scanout (`VIG0..3`), dual SY7758 backlight (`0x2e`) |
| **Video Codec** | SM8650 Iris33 VPU (`vpu33_4v.mbn`) + native `AppleAVD` & `VtParavirt` H.264/HEVC/HEIC decode & encode |
| **USB / OTG** | SM8650 DWC3 + QMP USB 3.0 5 Gbps PHY + `AppleUSBXHCI` bridge + UCSI automatic Host/Device switching |
| **Input & Pogo** | NT36532 SPI touchscreen (`spi@a90000`), SPMI keys, `COM5` virtual keyboard, and Lenovo 3-pin Pogo keyboard/touchpad (`QUP1_SE7`) |
| **Sensors & Controls** | STK6B9X ALS & gravity/accel over ADSP SSC (`Tb710fuSensors`, `sensors.pack`) + `OPDTouchControl` / `OPDUnlock` / `tb710fu-power-mode` |
| **Audio** | Four AW88461 smart amps (`0x34`–`0x37`) + WCD9395 dual analog mics over ADSP AudioReach 48 kHz stereo DMA |
| **Wi-Fi 7 & BT** | WCN7850 (`17cb:1107` PCIe0 + Stage-1 SMMU + `IO80211Controller` / `unixnu-wpa_supplicant`) & QUP2 SE6 3 Mbaud UART Bluetooth |
| **Storage & Power** | Internal UFS APFS (`ufshc@1d84000`), PMK8550/PM8550 ADSP GLINK `IOPMPowerSource` & `AppleSMC` |
| **OS Profile** | `macos-27.3-26C5035r` (`UniXNU/UniXNU@0c1bac3d51a3009dca1708b15a5198f4b43d057a`) |

## Hardware-Verified Subsystems

| Subsystem | Verified Details |
| --- | --- |
| **UEFI, UFS & Boot** | Clean-room UEFI ([`unixnu-tb710uefi`](https://github.com/limingerf/unixnu-tb710uefi)), internal UFS APFS System + persistent Data (`/` capacity forwarding), `boot_b=0x7F` retry-safe GPT, `COM5` CDC-ACM console/shell, FairPlay/Mac App Store (`acm_fastsim=1`, `vmm-hide`), PlayCover (`no-lc=1`) |
| **Display & Adreno 750 (`NativeMetal`)** | 3200×2000 60/120/144 Hz zero-copy DPU (`copy=0`), NativeMetal V2 (`0001`–`0048`: GMEM DS-clear fusion, flat TLS SDS dedup, small-buffer view pool, IOSurface prefault, blit byte-range hazards + 32 B `CP_MEMCPY` coalescing), OpenGL 4.1 & MoltenVK; MCPE 16-chunk up to 114.3 FPS static / 80.1 FPS active, 0 faults |
| **CPU/GPU DVFS & Power Modes** | `Tb710fuCpuFreq` (`tb710fu-cpufreq=4`) + `Tb710fuA750` thermal taper (`84–91°C`) + `tb710fu-power-mode` LaunchDaemon syncing `pmset powermode` (`0/1/2`) to `kern.tb710fu_power_mode` |
| **Video Codec (`Iris33`)** | Native `AppleAVD` clear H.264/HEVC (Main/Main10)/HEIC decode + `VtParavirt` decode/encode (`phase=2 stage=6 err=0 fault=0`) |
| **USB 3.0 OTG & Camera** | 5 Gbps enumeration in 254 ms, 89–90 MB/s auto-mount, clean CDC return (`tb710fu-otg-usb3=0` fallback); Front GC13A2 & Rear OV13B10 Virtual UVC 1.1 auto-enabled at `+18s` (`tb710fu-cam=0` to disable) |
| **Pogo Keyboard, Touch & Sensors** | Lenovo 3-pin Pogo keyboard & touchpad (`ldob1`/`ldob8` RPMh rails, `QUP1_SE7` 921600 `owb_ppp`), NT36532 touch (`tb710fu-touch=3`), STK6B9X auto-brightness (`tb710fu-als=1`) & gravity rotation (`OPDTouchControl`) |
| **Wi-Fi 7, Bluetooth & Audio** | `wifi=5` with cold-boot `airportd` auto-join (>1 GB, 0 drops); `bt=4` native Control Center Bluetooth; 4-speaker `TB710FU Speakers` (persistent volume/mute) + dual-mic `Tb710fuAudio.driver` HAL |
| **Backlight, Battery & Standby** | Dual SY7758 backlight (`tb710fu-backlight=2`), ADSP GLINK battery/`AppleSMC` (`adsp=2 battery=1`), `platform-sleep=1` single-press Power/Hall wake |

## Repository Layout

| Path | Responsibility |
| --- | --- |
| `board.toml`, `configs/`, `hardware.toml`, `soc/` | Pinned TB710FU board profile, SM8650Q-AB 6-core topology, canonical boot-args (`< 1024 B`), and XNU defconfig |
| `assets/verified/`, `assets/sponsor/` | Verified `NGPUADD2` runtime addon, TrustCache, `sensors.pack`, `SHA256SUMS.txt`, and sponsor QR |
| `docs/` | Subsystem references: `HARDWARE.md`, `BOOT_ARGS.md`, `MEMORY_MAP_8GB.md`, `GPU_REFERENCE_A750.md`, `VIDEO_IRIS.md`, `APPLE_AVD.md`, `MINECRAFT_AND_UI.md`, `WIFI_WCN7850.md`, `BLUETOOTH_WCN7850.md`, `AUDIO_AW88461_ADSP.md`, `INPUT_TOUCH_KEYS.md`, `PLATFORM_BACKLIGHT_RTC.md`, `POWER_BATTERY.md`, `USB_CDC_PORT.md`, `UEFI_PORT.md`, `FLASH_UFS.md`, `SOURCE_STORAGE_ABI.md`, `PROGT_PERIPHERALS.md`, `SPONSOR.md` |
| `package/`, `hal/`, `tools/` | Board XNU archives (`Tb710fuA750`, `Tb710fuIris`, `Tb710fuOtg`, `Tb710fuWifi`, `Tb710fuBluetooth`, `Tb710fuInput`, `Tb710fuSensors`, `Tb710fuCamera`, `Tb710fuAdsp`, `Tb710fuPower`, `Tb710fuAudio`, `Tb710fuUsbCdc`, `Tb710fuSourceStorage`, `GopDisplay*`, `Tb710fuCpuFreq`), CoreAudio HAL, and `tb710fu-controls` |
| `scripts/`, `patches/`, `.github/workflows/` | Per-archive build scripts, host unit tests, scoped XNU/NativeMetal patches (`0001`–`0048`), and GitHub Actions workflows |

## Builds, B-Slot Updates & Host Checks

- **Agent Build & Flash Skill**: Follow [`docs/skills/tb710fu-build-flash/SKILL.md`](docs/skills/tb710fu-build-flash/SKILL.md) ([`build.md`](docs/skills/tb710fu-build-flash/references/build.md) / [`flash.md`](docs/skills/tb710fu-build-flash/references/flash.md)) for B-slot kernel/driver updates (`Check` → EDL `Backup` → `Apply` → readback & boot verify).
- **Cloud Workflows (`.github/workflows/`)**: `macos-kernel.yml` (native/prelink), `macos-prelink.yml`, `macos-gpu-addon.yml`, `macos-userdata.yml`, `uefi.yml`, `uefi-ufs.yml`.
- **Local Host Checks (Linux / WSL / macOS)**:
  ```sh
  python3 scripts/check-tb710fu-audio-host.py
  python3 scripts/check-tb710fu-input-host.py
  python3 scripts/check-tb710fu-wifi-host.py
  python3 scripts/check-gop-display-abi.py
  python3 scripts/check-gop-display-layout.py
  ```

## Key Technical Notes

- **4 KiB XNU vs. 16 KiB APFS `decmpfs`**: Never inject single-page `text-fixup` patches into compressed dyld shared cache pages on 4 KiB XNU (triggers `apfs_pagein` `error 94` `EAUTH`).
- **USB 3.0 OTG & CDC**: `Tb710fuOtg` defaults to `kern.tb710fu_otg_usb3=8` (5 Gbps); pass `tb710fu-otg-usb3=0` for USB 2.0 fallback.
- **WCN7850 Coexistence**: `Tb710fuBluetoothPower.c` must not pull `WLAN_EN` (GPIO 16) low while Wi-Fi PCIe is active.

## Credits & Sponsor

- **References**: [UniXNU](https://github.com/UniXNU/UniXNU), [breezeczz/UniXNU-caihong](https://github.com/breezeczz/UniXNU-caihong), [fakerUZI/tb710fu-macos](https://github.com/fakerUZI/tb710fu-macos), [progt measurements](docs/PROGT_PERIPHERALS.md).

<img src="assets/sponsor/reward-qrcode.png" alt="赞赏码 · 无名" width="220">

扫码赞赏，金额随意；赞赏纯属自愿，不换功能排期或技术支持。完整说明见 [`docs/SPONSOR.md`](docs/SPONSOR.md)。
