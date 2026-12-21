# AppleAVD & Iris33 Video Interoperability

TB710FU provides boot-enabled SM8650 Iris33 (`vpu33_4v.mbn`) hardware video decode/encode via `package/Tb710fuIris/`, exposing both native `AppleAVD` (`IOUserClient`) for Safari/ImageIO and `VtParavirt` (`VTDecompressionSession` / `VTCompressionSession`).

## Supported Paths & Guarantees

- **Clear Hardware Decode (`AppleAVD` + `VtParavirt`)**: Progressive H.264 (AVC), HEVC Main, HEVC Main10 (`P010 → p420`), and compatible HEVC Main Still Picture single images.
- **Tiled HEIC** requests software fallback at Create. The hardware queue cannot accept concurrent tiles for a shared destination. Check Appearance rendering, output pixels, and CPU time on the tablet before treating fallback as verified.
- **Clean Software Fallback**: Unsupported profiles (e.g. Profile 4 / alpha planes) return `kIOReturnUnsupported` (`0xe00002c7`) without secondary cleanup errors so macOS falls back cleanly to software decode.
- **Session Isolation & Memory Safety**: Per-connection `IOUserClient` state, bounded copyin from owning task, strict IOSurface/canvas bounds validation, and explicit VPU/IOSurface cache maintenance.
- **Camera Coexistence**: `Tb710fuCamera` pre-reserves DMA at `+3s` and starts at `+18s` after Iris33 settles (`phase=2 stage=6 err=0 fault=0`).

## Controls & Runtime Diagnostics

```sh
sysctl kern.tb710fu_iris33_avd        # 1=enabled, 0=disabled, 2=registering, <0=init failed
sysctl -n hw.tb710fu_iris33_status    # vtpv / avd / video picture, session & error counters
```

- Boot-arg `tb710fu-iris33-avd=0` disables boot-time `AppleAVD` registration (manual opt-in later via `sudo sysctl kern.tb710fu_iris33_avd=1` while Safari is closed).
- See [`docs/VIDEO_IRIS.md`](VIDEO_IRIS.md) for Safari 144 Hz rendering flag and inline decode verification.

## Offline Host Tests & On-Device Checks

Run all `AppleAVD` / `Iris` C++17 host suites with ASan/UBSan:

```sh
set -eu
tmp=$(mktemp -d)
for f in avd_sequence avd_worker avd_mapping avd_create avd_frames avd_replay avd_wire avd_transfer iris_access_unit iris_picture; do
    clang++ -std=c++17 -pthread -Wall -Wextra -Werror -fsanitize=address,undefined \
        -fno-sanitize-recover=all -Ipackage/Tb710fuIris/qcom-iris/kernel \
        "scripts/tests/tb710fu_${f}_test.cpp" -o "$tmp/$f"
    "$tmp/$f"
done
```

On-device Safari & HEIC regression checks:

```sh
python3.13 scripts/tests/tb710fu_safari_inline.py /path/to/4k.mp4 240 --scroll --timing-only
clang -fobjc-arc -O2 scripts/tests/tb710fu_heic_tiles.m -o /tmp/tb710fu-tiles \
  -framework Foundation -framework ImageIO -framework CoreGraphics
/tmp/tb710fu-tiles "/Library/User Pictures/Flowers/Whiterose.heic" 2
/tmp/tb710fu-tiles "/System/Library/Desktop Pictures/iMac Blue.heic" 72
```

## Limits

- `tb710fu_heic_tiles` requires hardware delivery for its pass result. For a tiled image that falls back, compare the pixel digest against a trusted decode and check for no accepted AVD tiles or CPB timeouts. Do not count fallback as a hardware pass.
- Protected/DRM playback and non-zero 10-bit canvas offsets are not qualified; software fallback remains required for unsupported profiles.
- Key maintenance entry points: `AvdSequence.h` (SPS/profile validation), `AvdQueue.inc` (canvas bounds & cache sync), `VtParavirt.cpp` (registration & lifecycle).

The optional second line iris33-reject in hw.tb710fu_iris33_status counts tiled HEVC refusals at Create (tiles), Submit Busy due to a held destination (target), exhausted output buffers (output) or failed frame reservation (reserve), sequence discontinuities (gap) and five-second queue stalls (timeout). Measure deltas in isolation. A refusal alone cannot verify that ImageIO rendered a fallback image. No client data or addresses are recorded.
