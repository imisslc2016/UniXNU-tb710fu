# L2 Minimal XNU GPU ABI Patch Series (`patches/xnu/gpu-abi/`)

This directory isolates the kernel-side GPU ABI and SM8650 stability patches layered strictly **on top of** `patches/xnu/core/` and `patches/xnu/platform/` (`board.toml` applies `"device:patches/xnu/gpu-abi/series"` after `"device:patches/xnu/platform/series"`).

All other macOS 27.3 GPU kernel infrastructure (`zzy-native-gpu-addon-mount`, `zzw-native-adreno-sandbox-grant`, `zzwb-native-sandbox-grant-set-properties`, `offline-native-gpu-broker`, `macos-gpu-bundles`, `gpubundle-system-extensions-view`, `gpucache-system-shader-cache-view`, `gpupool-device-pager-close`) is already supplied upstream by `UniXNU/UniXNU@0c1bac3d` (`arch:arm64e` + `os:macos-27.3-26C5035r`).

## Patch Inventory
- `0001-tb710fu-adreno-pmap-user-mappings.patch` — Exports `native_pmap_user_mappings(ppnum_t, void **, uint64_t *, char *)` in `osfmk/arm/pmap/pmap.c` (gated by `XNU_TB710FU_GPU_ABI=1`) so `drivers/Adreno740/NativeAdrenoMemory.cpp` can audit 4 KiB CPU user aliases before releasing wired GPU pages.
- `0002-tb710fu-scanout-writecombine.patch` — Maps stock TB710FU `/reserved-memory/splash_region` (`0xd5100000..0xd7c00000`) as Normal Non-Cacheable / Write-Combine (`CACHE_ATTRINDX_WRITECOMB | SH_OUTER_MEMORY`) in `osfmk/arm/pmap/pmap.c` (gated by `XNU_TB710FU_GPU_ABI=1`) so GOP scanout copies avoid uncached Device-nGnRnE stalls.
- `0003-tb710fu-bindfs-rootless-label.patch` — Propagates Sandbox `rootless_protect=1` on boot-time read-only `bindfs` mirrors (`bsd/miscfs/bindfs/bind_vfsops.c`) and hides `MNT_UNION` from kexts on read-only `bindfs` (`bsd/vfs/kpi_vfs.c`) so `gpu-bundle-system=1` passes `gpu_bundle_find_trusted` for sandboxed macOS 27.3 Metal clients (Wallpaper, OSD, ControlCenter, WebKit).
- `0004-tb710fu-smp-secondary-ttbr-clean.patch` — Flushes `cpu_ttep` to PoC before secondary PSCI `CPU_ON` in `osfmk/arm64/cpu.c` (gated by `XNU_TB710FU_GPU_ABI=1 && !CONFIG_SPTM`) so SM8650 secondary CPUs never read stale/zero TTBR1 with MMU/D-cache off.
- `0005-tb710fu-workloop-and-pmap-batch.patch` — Keeps `IOInterruptEventSource` / `AppleUSBRequestCompleter` active under arm64e type-discriminated member function pointers (`iokit/Kernel/IOWorkLoop.cpp`) and enables 128-page `pmap_remove_options()` batching.
- `0006-tb710fu-verified-cryptex-auth.patch` — Recognizes `VerifiedRoot` read-only IPSW APFS volumes (`OS`, `SystemOS`, `AppCryptex`) in `FSIOC_AUTH_FS` and AMFI launch constraints while keeping writable/unverified volumes enforcing. *(Architecture note: non-GPU auth semantics; candidate for future move to `patches/xnu/platform/` after CI verification.)*
- `0007-tb710fu-cpu-idle.patch` — Exports `tb710fu_cpu_idle_mach(int cpu)` in `osfmk/kern/recount.c` for SM8650 4-domain EPSS + L3 DVFS. Shares the live idle-time calculation with processor statistics and skips the active usage snapshot. The PSCI idle hooks remain in `platform/0028`.

## Hygiene Rules
- Never modify `patches/xnu/core/` to fix GPU ABI or driver issues.
- Zero legacy Vulkan, Turnip, `metal2vulkan`, or `Tb710fuGpu` hooks.
