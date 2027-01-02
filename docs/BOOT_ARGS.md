# TB710FU macOS 27.3 Boot Arguments Reference

This document lists the kernel boot arguments used by the Lenovo TB710FU (`SM8650Q-AB`, Adreno 750, 3200×2000 panel, 8 GiB LPDDR5X) macOS 27.3 (`26C5035r`, XNU `12377.121.6`) port.

## Current desktop and ALS

Use `python3 tools/tb710fu_bootargs.py --check` for the current board or add
`--extra tb710fu-als=1` for the sensor-enabled desktop. Keep
`sched_preemption_disable_debug_mode=0` and `interrupt-masked-debug-mode=0`.
On the v15 development kernel, dropping the former selected mode 2 with a
120000-tick threshold (5 ms). The corrected v15 boot read back both modes as 0.

The current `board.toml` takes 962 bytes, or 976 with `tb710fu-als=1`.
The two-volume-key Accessibility Shortcuts gesture defaults to enabled.
To turn it off, add `tb710fu-accessibility-keys=0` (991 bytes in total, or
1005 with ALS). Check the exact configuration before packaging:

```sh
python3 tools/tb710fu_bootargs.py --check --extra 'tb710fu-als=1 tb710fu-accessibility-keys=0'
```

All four variants keep `fb-gamma=2` and both timeout settings. The loader can
omit the redundant gamma argument when an ALS configuration would otherwise
reach the 1020-byte limit. The older 1017-byte ALS readback and
`DefaultColorSpaceIsSRGB=Yes` belong to the earlier profile. Verify
`kern.bootargs`, `kern.sched_preemption_disable_debug_mode` and
`kern.tb710fu_als_status` on each new image.

## 1. Historical graphical desktop baseline (`pl93` / `pl94`, 5 GiB RAM)

```text
-v serial=3 debug=0x14e kt_fixed_zones=120 -no_slto_panic use_contiguous_hint=0
native-source-storage=1 native-ufs-root=1 tb710fu-cdc=1 kc-segment-release=0
tb710fu-root-partition=unixnu smp=1 armcpu-spi-ipi=1 armcpu-self-ipi=1
exec-log=1 sheng-data-persist=2 data-persist=2 apfs-boot-shim=1
disable-watchdogd=1 aks=1 aks-sls=3 no-lc=1 timebase-hz=24000000
kern.maxvnodes=65536 ml-timeout-sched-preemption=0
sched_preemption_disable_debug_mode=0
tb710fu-gop=1 offline-legacy-gop=1 offline-legacy-validate=1
offline-legacy-transfer=1 offline-legacy-pm=1 offline-legacy-phase=4
offline-legacy-register=1 offline-legacy-cpu-present=1
vsync=120 vsync-fixed=1
adsp=2 battery=1
gpu-metal=1 gpu-power=9 gpu-addon=1 fb-half=2
text-fixup0=dyld_shared_cache_arm64e.03,5de1134,08060037,1f2003d5
tb710fu-touch=3 tb710fu-keys=1
```

> **Required ADT companion settings** (also recorded in `board.toml`):
> - `/chosen/darwinboot-memory-size = 0x140000000` (5 GiB usable RAM with the 5 GiB `RAM_High` UEFI `boot_b`, `out/uefi-5g-45995333298/boot.img`)
> - `/product/artwork-display-gamut = "sRGB"` and `/product/ideal-screen-colorspace = "sRGB"` (prevents `WindowServer` from selecting 64-bit wide-gamut `'&w4a'` surfaces)

---

## 2. Argument Reference by Subsystem

### Core Kernel, Storage, Memory & Debug
| Argument | Value | Purpose |
|---|---|---|
| `-v serial=3 debug=0x14e` | — | Verbose kernel log and serial output routed through `tb710fu-cdc=1` (`COM5`). |
| `tb710fu-cdc=1` | `1` | Enables the DWC3 USB CDC ACM serial console (`COM5`). Interactive commands: `disp`, `reboot`, `edl`. Always open `COM5` with `DtrEnable=true` and `RtsEnable=true`. |
| `native-source-storage=1 native-ufs-root=1` | `1` | Enables native Qcom UFS storage and mounts the APFS root container from `tb710fu-root-partition=unixnu`. |
| `tb710fu-data-partition=<GPT name>` | Unset | Defaults to the root partition. A distinct name selects a separate non-overlapping partition for persistent Data, logs and exports. This selects an existing layout and does not migrate data. |
| `sheng-data-persist=2 data-persist=2` | `2` | Mounts the persistent APFS Data volume on UFS without wiping it. Pass `data-reset=1` **only** when intentionally re-initializing Data from `data.dbr`. |

For the persistent UFS profile, set both keys under `[payload.adt]`.
`packed_data_ramdisk = true` keeps the DBRDISK1 seed mapped at
`/chosen/memory-map/PackedRAMDisk`. `persistent_data = true` tells UniXNU
to omit `/chosen/ephemeral-storage`.
A conflicting temporary storage flag can prevent usermanagerd from initializing
the persona manager at login. Inspect the packaged `kernel.macho.adt` when
reusing a carrier. Updating the kernel alone leaves the old tree in place.
RAM-only profiles must retain their own storage policy.

> **`data-reset=1` must never stay in a package that ships to the device.**
> `NativeRamBlock.cpp` reads it on *every* boot (`discardRequested()`:
> `v == 1 || v == 2`) and drops the overlay's persisted pages, so Data silently
> reverts to the `data.dbr` seed each time the tablet restarts. Use it for a
> single recovery flash — to clear a corrupt display preference, for example —
> then immediately reflash the same image without it. `package_stage4.py`
> already passes `--no-data-reset`; only reach for the lower-level
> `package_pl16_v6.py` when a reset is genuinely wanted.
| `apfs-boot-shim=1` | `1` | Stages `/usr/libexec/apfs_boot_util` shim from the addon. |
| `disable-watchdogd=1` | `1` | Arms the kernel guard for a critical exit by `watchdogd` on this board. Leaves the launchd database and Remote Login untouched. |
| `disable-jobs` | absent | Optional comma-separated first-boot job labels. Only seeds a missing launchd database. Existing XML or binary preferences win. |
| `aks=1 aks-sls=3` | `1 / 3` | Enables `AppleKeyStore` software state provider. |
| `no-lc=1` | `1` | Skips launch constraints enforcement for unsigned/port daemons. |
| `smp=1 armcpu-spi-ipi=1 armcpu-self-ipi=1` | `1` | Enables 8-core SMP bring-up and SPI/self IPI delivery. |
| `timebase-hz=24000000` | `24000000` | Sets ARM generic timer frequency (24 MHz on SM8650). |
| `kern.maxvnodes=65536` | `65536` | Prevents `vnode: table is full` jetsam kills under full macOS desktop. |
| `sched_preemption_disable_debug_mode=0` | board override `0` | Turns off the preemption-disable debug check. The older `ml-timeout-sched-preemption` flag was dropped in `46d551b`. |
| `kt_fixed_zones=120 -no_slto_panic use_contiguous_hint=0 kc-segment-release=0` | — | XNU memory/prelink stability flags required on arm64e macOS 27.3. |
| `exec-log=1` | `1` | Logs process `exec`/`exit` lines to serial console for diagnostics. |

### Display (`GopFramebuffer` / `NativeLegacyDisplay`)
| Argument | Value | Purpose |
|---|---|---|
| `tb710fu-gop=1` | `1` | Starts TB710FU `IOMobileFramebuffer` GOP display adapter (also disables `vc-text=1` console overwrite). |
| `tb710fu-gop-settle=<ms>` | `10000` | pl95: minimum delay from CDC start before the display thread may call `native_tb710fu_gop_display_start()`, on top of the COM5 drain/fallback gate. Keeps `IOMobileGraphicsFamily`/`IOSurface` load out of the pre-root / early `launchd` dyld shared-cache window. Debug override only; `0` disables the hold. |
| `offline-legacy-gop=1 offline-legacy-validate=1 offline-legacy-transfer=1 offline-legacy-pm=1 offline-legacy-phase=4 offline-legacy-register=1 offline-legacy-cpu-present=1` | `1 / 4` | Enables the full `NativeLegacyDisplay` lifecycle (GOP mapping, swap validation, CPU scanout copy, power management, registration). |
| `vsync=120 vsync-fixed=1` | `120 / 1` | Publishes 120 Hz display timing and fixed refresh cadence. |
| `fb-half=2` | `2` | Encoded half-float LUT mode (fallback if any half-float `'RGhA'` frame is presented). |
| `text-fixup0=dyld_shared_cache_arm64e.03,5de1134,08060037,1f2003d5` | — | Signed-text fixup in `QuartzCore` `IOMFBDisplay::framebuffer_pixel_format` (`26C5035r`): NOPs the `vmm-present` -> `'RGhA'` branch so `WindowServer` presents 8-bit BGRA (`'&BGA'`, 25.6 MB instead of 51.2 MB). |

### GPU (`Tb710fuGpu` / Adreno 750 + `NativeAdrenoMetal`)
| Argument | Value | Purpose |
|---|---|---|
| `gpu-power=9` | `9` | Full Adreno 750 bring-up ladder: stages 1–9 (GCC/GPUCC clocks, CX/GX GDSCR, SMMU CB0 4 KiB tables, GMU firmware + HFI, ZAP secure exit, CP ring, NativeAdrenoABI v2 live). |
| `gpu-metal=1` | `1` | Publishes `AGXAccelerator` (`MetalPluginName=NativeAdrenoMetal`, `MetalPluginClassName=NativeAdrenoMetalDevice`) and serves `AGXDeviceUserClient`. |
| `gpu-addon=1` | `1` | Stages `/Library/GPUBundles/NativeAdrenoMetal.bundle` (13 files) and shader cache from the combined `GpuAddon` payload. |

### ADSP & Battery (`Tb710fuAdsp` + `Tb710fuPower`)
| Argument | Value | Purpose |
|---|---|---|
| `adsp=2` | `2` | Boots SM8650 ADSP (`adsp.mbn` + `adsp_dtb.mbn` from addon) and brings up SMEM/SMP2P/IPCC/PMIC GLINK (`adsp=1` is read-only probe). |
| `battery=1` | `1` | Publishes `IOPMPowerSource` from `qcom_battmgr` over PMIC GLINK. |
| `usb-sdp-ma` | omitted | After USB 2.0 configuration, automatic SDP input requests are bounded by the firmware maximum and 500 mA. Set `usb-sdp-ma=0` to leave the firmware limit unchanged. |
| `armcpu-psci-idle` | `2` | Adaptive PSCI power-down for idle secondary cores, including while the display is on. Set `armcpu-psci-idle=0` to disable this idle path. |
| `platform-sleep` | `1` | Enable platform standby when the PSCI conduit and wake path are available. See [field measurements](../tools/tb710fu-field/README.md#battery-only-idle-and-sleep-intervals). |

### Prelinked Peripheral Drivers (Opt-In)
| Subsystem | Boot Argument(s) | Status |
|---|---|---|
| **Touchscreen** (`Tb710fuInput`) | `tb710fu-touch=1..3` (`1`=snapshot, `2`=engine, `3`=full active) | Prelinked; enabled in `pl94-5g-srgb-input`. |
| **Side Keys** (`Tb710fuInput`) | `tb710fu-keys=1` (`0`=off, `1`=on) | Prelinked; enabled in `pl94-5g-srgb-input`. |
| **Backlight / Thermal / Platform** (`Tb710fuPlatformServices`) | `backlight=1` / `thermal=1` / `platform-svc=1` (see `package/Tb710fuPlatformServices/Tb710fuPlatformStage.h`) | Prelinked; default off, ready for staged hardware verification. |
| **Audio** (`Tb710fuAudio`) | `audio=1..12` (plus optional `audio-rate`, `audio-tdm-*`, `audio-gpr-*`) | Prelinked; default off, ready for staged hardware verification. |
| **Wi-Fi 7** (`Tb710fuWifi`) | `wifi=1..5` (optional `wifi-smmu-bank=N`) | Prelinked; default off, ready for staged hardware verification. |
| **Bluetooth** (`Tb710fuBluetooth`) | `bt=1..3` (optional `tb710fu-bt-log`, `tb710fu-bt-speed`, `tb710fu-bt-fw`, `tb710fu-bt-bdaddr`) | Prelinked; default off, ready for staged hardware verification. |
| **USB-C OTG / USB3** (`Tb710fuOtg`) | `tb710fu-otg=0..2` (default `1` UCSI auto role switch), `tb710fu-otg-usb3=0..8` (default `8` SuperSpeed 5 Gbps with early-U3 enumeration resume; `0` forces USB2 fallback; runtime `kern.tb710fu_otg_usb3`) | Prelinked; enabled by default. |

---

## 3. Complete `tb710fu-*` Registry (`manifests/bootargs.toml`)

> Auto-checked bidirectionally against `PE_parse_boot_argn` in `package/` via `python3 tools/tb710fu_bootargs.py --check-registry`. Diagnostic flags (`Diag = yes`) are forbidden in release `board.toml` `kernel_args`.

| Name | Type | Default | Layer | Diag | Driver | Description |
|---|---|---|---|---|---|---|
| `tb710fu-144hz` | `u32` | `1` | L1 | no | `GopDisplaySupport.cpp` | Enable 144 Hz HFP-DFPS display mode support. |
| `tb710fu-accessibility-keys` | `u32` | `1` | L1 | no | `Tb710fuInput` | Hold both volume keys for Accessibility Shortcuts. Set to 0 to disable. |
| `tb710fu-als` | `u32` | `0` | L1.5 | no | `Tb710fuSensors,Tb710fuAdsp,Tb710fuInput` | Enable STK6B9X ambient light sensor and CoreBrightness auto-brightness. |
| `tb710fu-backlight` | `u32` | `0` | L1 | no | `GopDisplaySupport.cpp,Tb710fuInput` | Dual SY7758 panel backlight control mode (2 = active board profile). |
| `tb710fu-bt-bdaddr` | `string` | *(unset)* | L1.5 | no | `Tb710fuBluetooth` | Override WCN7850 Bluetooth MAC address (XX:XX:XX:XX:XX:XX). |
| `tb710fu-bt-fw` | `string` | *(unset)* | L1.5 | no | `Tb710fuBluetooth` | Override WCN7850 Bluetooth firmware image selection. |
| `tb710fu-bt-log` | `u32` | `0` | L1.5 | yes | `Tb710fuBluetooth` | Verbose Bluetooth HCI/UART diagnostic logging (disabled in release). |
| `tb710fu-bt-sleep` | `u32` | `0` | L1.5 | no | `Tb710fuBluetooth` | 0 clears the QCA in-band sleep and deep-sleep bits in NVM tags 17 and 27. Set 1 to keep the firmware settings. |
| `tb710fu-bt-speed` | `u32` | `3000000` | L1.5 | no | `Tb710fuBluetooth` | Bluetooth GENI UART baud rate override. |
| `tb710fu-bwmon` | `u32` | `1` | L1.5 | no | `Tb710fuCpuFreq.cpp` | Enable SM8650 hardware BWMON-LLCC/DDR memlat bandwidth voting. |
| `tb710fu-cam` | `u32` | `1` | L1.5 | no | `Tb710fuCamera` | Enable GC13A2/OV13B10 + Virtual UVC 1.1 camera service (0 disables). |
| `tb710fu-cdc` | `u32` | `0` | L1 | no | `Tb710fuUsbCdc` | Enable DWC3 USB CDC ACM serial console (COM5). |
| `tb710fu-cpufreq` | `u32` | `4` | L1.5 | no | `Tb710fuCpuFreq.cpp` | Dynamic 4-domain SM8650 EPSS + L3 CPUFreq governor mode (4 = full). |
| `tb710fu-cpufreq-cap` | `u32` | `0` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Manual CPUFreq frequency cap override in MHz for thermal/power testing. |
| `tb710fu-cpufreq-frame-ms` | `u32` | `250` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Frame-pacing CPUFreq boost window in milliseconds (tuning override). |
| `tb710fu-cpufreq-frame-pct` | `u32` | `42` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Base frame floor as a percentage of peak frequency in Performance mode. Balanced uses 25% and Saver uses 15%. |
| `tb710fu-cpufreq-min` | `u32` | `0` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Manual CPUFreq minimum floor override in MHz for experiments. |
| `tb710fu-cpufreq-peer` | `u32` | `1` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Enable peer-cluster CPU frequency support for sustained load when thermal samples permit. |
| `tb710fu-cpufreq-turbo` | `u32` | `1` | L1.5 | yes | `Tb710fuCpuFreq.cpp` | Allow A720 turbo OPP rows on EPSS domains d1 and d3 (0 disables them). |
| `tb710fu-dp` | `u32` | `1` | L1.5 | no | `GopDisplayStart.cpp,Tb710fuOtg` | Enable USB-C DisplayPort Alt Mode and the external framebuffer, including DP-to-HDMI docks. |
| `tb710fu-dp-always-reg` | `u32` | `1` | L1.5 | yes | `Tb710fuExternalDisplay.cpp` | Register the external framebuffer at boot for WindowServer enumeration. Set to 0 to defer registration until hotplug. |
| `tb710fu-dp-disable` | `u32` | `0` | L1.5 | yes | `GopDisplayStart.cpp,Tb710fuOtg` | Disable both the DP worker and the external framebuffer, overriding tb710fu-dp. |
| `tb710fu-gop` | `u32` | `0` | L1 | no | `GopDisplayStart.cpp` | Start TB710FU IOMobileFramebuffer GOP display adapter. |
| `tb710fu-gop-dpi` | `u32` | `0` | L1 | no | `GopDisplayStart.cpp` | Override reported panel DPI for GOP display. |
| `tb710fu-gop-frame` | `u32` | `0` | L1 | yes | `GopDisplaySupport.cpp` | Diagnostic GOP frame-level trace/override flag (disabled in release). |
| `tb710fu-gop-sample` | `u32` | `0` | L1 | yes | `GopDisplaySupport.cpp` | Diagnostic GOP frame sampling interval (disabled in release). |
| `tb710fu-gop-settle` | `u32` | `2000` | L1 | no | `Tb710fuUsbCdc` | Minimum settle delay (ms) after CDC start before GOP display start. |
| `tb710fu-gyro` | `u32` | `1` | L1.5 | no | `Tb710fuSensors` | Enable gyroscope/IMU sensor path. |
| `tb710fu-input-frames` | `u32` | `0` | L1 | yes | `Tb710fuInput` | Limit/dump raw touch input frames for bring-up diagnostics. |
| `tb710fu-input-verbose` | `u32` | `0` | L1 | yes | `Tb710fuInput` | Verbose touch/pogo input event logging (disabled in release). |
| `tb710fu-iris33` | `u32` | `1` | L1.5 | no | `Tb710fuIris` | Enable SM8650 Iris33 hardware video decode/encode driver. |
| `tb710fu-iris33-avd` | `u32` | `1` | L1.5 | no | `Tb710fuIris` | Enable native AppleAVD clear H.264/HEVC/HEIC decode bridge. |
| `tb710fu-keys` | `u32` | `0` | L1 | no | `Tb710fuInput` | Enable side power/volume hardware keys. |
| `tb710fu-llcc-cpuss` | `u32` | `1` | L1.5 | no | `Tb710fuCpuFreq.cpp` | Enable SM8650 LLCC CPUSS cache slice activation (SCID 1, 5120 KiB). |
| `tb710fu-otg` | `u32` | `1` | L1.5 | no | `Tb710fuOtg` | USB-C OTG host/device role switch mode (1 = UCSI auto). |
| `tb710fu-otg-usb3` | `u32` | `8` | L1.5 | no | `Tb710fuOtg` | USB 3.0 5 Gbps QMP PHY + xHCI mode (8 = SuperSpeed, 0 = USB2 fallback). |
| `tb710fu-perfctl` | `u32` | `1` | L1.5 | no | `Tb710fuCpuFreq.cpp` | Enable event-driven sched_perfcontrol (CLPC-lite) fast ramp hooks. |
| `tb710fu-sleep-depth` | `u32` | `3` | L1.5 | no | `Tb710fuSleepLpm.cpp` | Requested standby depth (0 WFI, 1 Core-C4, 2 Cluster-D4, 3 Cluster-E3). Check the wake route, PSCI results and hardware residency counters to verify the sleep reached. |
| `tb710fu-touch` | `u32` | `0` | L1 | no | `Tb710fuInput` | NT36532 SPI touch + Pogo keyboard/touchpad stage (3 = full active). |
| `tb710fu-touch-fuse` | `u32` | `0` | L1 | yes | `Tb710fuInput` | Diagnostic touch controller fuse/self-test override. |
| `tb710fu-touch-hz` | `u32` | `0` | L1 | yes | `Tb710fuInput` | Override continuous drag pacing at 30 to 240 Hz. Zero selects 60 Hz at GPU load of at least 15% and otherwise follows panel refresh up to 120 Hz. Contact transitions remain immediate. |
| `tb710fu-touch-irq` | `u32` | `1` | L1 | no | `Tb710fuInput` | Enable interrupt-driven NT36532 touch sampling (0 = polling fallback). |
| `tb710fu-touch-pointer` | `u32` | `0` | L1 | no | `Tb710fuInput` | Touch pointer mode override. |
| `tb710fu-ucsi` | `u32` | `1` | L1.5 | no | `Tb710fuPower` | Enable Qualcomm PMIC GLINK UCSI Type-C connector state machine. |
| `tb710fu-watchdog` | `u32` | `0` | L1.5 | yes | `Tb710fuWatchdog.cpp` | Diagnostic watchdog override flag (disabled in release). |
