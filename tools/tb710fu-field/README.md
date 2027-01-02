# TB710FU field checks

These standalone macOS tools compare two samples or two conversion routines.
They do not install a service, change a setting, or start a camera or microphone.
Keep local captures out of source control.

## Build and verify

Use Apple Silicon, Xcode, Python 3.11 or later and a checkout containing
`1c96a1597146200de30bc6d6c9feb02e5b18872f`, the pinned RAW10 and Iris reference.
Choose a new or empty output directory.

```sh
python3 -B scripts/build-tb710fu-field.py build/field
cd build/field
shasum -a 256 -c SHA256SUMS
./tb710fu-check --self-test
./tb710fu-compare --self-test
./tb710fu-target --self-test
```

The builder signs and verifies each arm64 binary locally. Check the revision,
tree, tracked changes, compiler and flags in `build.json`. Keep the directory
structure and verify the checksums again after transfer. The checksums cover
the tools, documentation and build manifest. Self-tests use synthetic inputs.

## Same-boot measurements

```sh
./tb710fu-check > before.json
# Perform one operation, then allow at least one second between samples.
./tb710fu-check > after.json
./tb710fu-compare --delta before.json after.json
```

The comparator needs board evidence in both samples, matching kernel and boot
UUIDs and increasing timestamps. It emits only listed counter differences.
A reset, missing field, changed display generation or changed H4 session can
invalidate individual counters. Missing optional DP or AWDL fields carry no
evidence about external display or transfer success. Display names never
supply counters. HID enumeration alone cannot establish delivery to a window.

For power use `./tb710fu-check --power` or `./tb710fu-check --power-watch 60`.
The latter prints changes for up to the requested number of seconds (1–3600).
Inspect the power cycle, external connection, UCSI role, charge phase,
charging flag, driver capacity and system percentage separately. An accepted
notification send, a firmware reply and an observed event are separate stages.
Compare `pdRequestMw`, `usbInputMw`, `currentMaxMa` and signed `batteryNetMw`.
A current limit cannot establish input current. When USB input is below
positive battery power the tool preserves the readings and flags the mismatch.
A request or a registry reading cannot verify the protocol on a cable.

## Battery-only idle and sleep intervals

Use two single samples on the tablet. Disconnect USB and chargers, wait for
a new battery cycle and record brightness, refresh rate, radios, accessories
and power mode. Keep those settings fixed for each comparison. Avoid polling
over SSH or CDC during the interval.

```sh
./tb710fu-check --power > before.json
# Leave the tablet idle or put it to sleep. After waking, wait for a fresh battery cycle.
./tb710fu-check --power > after.json
./tb710fu-compare --idle before.json after.json
```

The interval must stay within one boot, kernel and power mode. The tool checks
external power and charging independently, rejects a changed USB event counter,
and requires a new power cycle. Check `notifyQueued` and `notifyReplied` in
each power row. An unchanged event count carries little weight if setup
failed or was never acknowledged. Keep the cable disconnected throughout.
Two endpoints alone cannot rule out unreported power changes in between.
Keep `pmset -g batt` and the relevant sleep/wake
times from `pmset -g log` locally for comparison.

With the timestamped battery driver, the full registry read includes the awake and
continuous clocks from the latest completed publication. The two
`sample_age_*_ms` fields report its age at each endpoint. Wait for a fresh cycle
if the publication predates a sleep, is over 90 seconds old (a 60 second
refresh plus transport margin), is in progress, or the clock pair is missing
on only one side. A zero continuous stamp also rejects a cycle that crossed
sleep between the first GET and publication, or lacked fresh presence,
status, capacity or external power data. Allow the next complete refresh.
A pair of older snapshots remains comparable with both ages
reported as null. This measures software publication age. The fuel gauge may
have its own internal sampling delay.

The optional `standby` group comes from `kern.tb710fu_standby_status`. It
records completed backlight transitions under the driver lock. Saved
brightness and the WindowServer display state can both differ from this
reading. The driver maintains a cumulative counter on transitions and reads,
without a timer. Its awake clock excludes platform sleep.

- `dark_awake_seconds` and `lit_awake_seconds` partition that clock. They are
  independent of the sleep estimate below. `edges` also catches quick
  off/on reversals. `off_start` and `off_end` describe the two endpoints.
- `keep_start`, `keep_end` and `keep_changes` track the screen-off networking
  setting. Split runs if it changed. `ready_start` and `ready_end` describe
  board wake setup. The raw snapshots include its error code.
- `requests` counts key and cover requests to the power domain. `will`,
  `cancel` and `powered` count PM notifications. `entries` and `restores`
  count the platform path and the board callback. They do not measure
  duration. A cancelled request can blank the panel without reaching standby.
- The group is null with older kernels, unavailable endpoints, a new panel
  failure, an inconsistent transition count or clocks too far apart. Retain
  the raw battery interval but exclude it from backlight comparisons.
- `pogo_dark_waits` counts detached keyboard worker waits with
  GPIO81 detection shared by the key poller. Missing values are null.

The optional `sleepResidency` group in `--idle` uses two endpoint reads of
`kern.tb710fu_lpm_stats`. It requires completed board waits matching
`standby.entries` and `standby.restores` at both endpoints. Older kernels,
missing or reset counters, incomplete clock coverage and intervals with
no completed wait produce a null group. Battery results remain independent.

- `window_ms` covers the masked wait and its board preparation and restore,
  summed over `cycles`. The board approved suspending the polling tick on
  `armed` cycles. Each approval can lead to several PSCI attempts.
- `psci` counts attempts, reset-vector wakes, inline returns, errors and
  refused tick suspension. A normal E3 return can be inline. Neither the
  absence of a reset wake nor a successful PSCI call measures residency.
- `apss_ms`, `adsp_ms`, `aosd_ms`, `cxsd_ms` and `ddr_ms` come from the
  respective subsystem or RPMh accumulated times. Divide each separately
  by `window_ms` to estimate its share of the window. These states overlap.
  Independent rounding can add 1 ms. A zero is a measured zero. A null
  means the channel lacked a trustworthy pair for at least one cycle.
  An initially empty APSS record qualifies only if two stable reads on
  each side show one complete entry and exit inside the armed window
  and the accumulated ticks match that duration exactly.

The optional `penSleep` group is separate from the sleep clocks and power
source. It takes numeric snapshots of `kern.tb710fu_pen_sleep_status` and
does not access reports. Keep pen support on at both endpoints. `enabled`
is the separate guard setting. A mid-run guard toggle, a wrap or a missing
counter invalidates this group. `settled` means no outstanding lease at
either endpoint and equal acquisition and release deltas. Check that
`acquired` actually increased. A settled run with no acquisition proves
nothing about the pointer. A positive `tickles` delta counts only the
specific HID fallback that the power domain ignored. The last result and
latency are shown only for a new attempt. The matching input driver reports
acquisition, release, timeout and cancellation separately.

The optional `idleStats` group reads `kern.tb710fu_idle_stats` only when a
snapshot is emitted. Both `--idle` and `--delta` return same-boot increments.
Use snapshots outside the measurement window. A live poll can change the
very CPU, network and display decisions under study.

The adaptive governor registers a read-only v2 snapshot. It samples existing
counters independently, without reading hardware or changing polling rates.

- `csw` sums per-CPU scheduler switch callbacks. `fast_up0` through `fast_up3`
  track successful scheduler boosts by EPSS domain (A520, A720-low, X4,
  A720-high).
- `cpu_dark_long` and `cpu_dark_short` count 1000 and 250 ms CPU wait
  selections. `gpu_dark` and `ssc_dark` count 1000 ms choices by the A750
  and sensor workers.
- `burst_waits`, `quiet_waits` and `wifi_dark` count associated 2 / 8 / 40 ms
  Wi-Fi intervals that reached the scheduler. The optional `cdc_dark_waits`
  counts longer CDC waits with confirmed detach. An absent CDC driver
  yields -1 in the raw sysctl and a null delta.

The tools also accept two v1 endpoints from earlier builds. That version
includes `idle_filtered`, `initiated_rises`, `quantum_up`, `lit_quiet_waits`,
`short_frame_tails`, `sparse_samples`, `display_rises` and separate
`ssc_dark_long` / `ssc_dark_retry` counts for 5 s / 1 s sensor waits.
Only the v2 snapshot has the per-domain boost counts and `ssc_dark`.

Events can interrupt a wait immediately. These counts cannot establish
elapsed time, hardware wakeups, energy or frame rate. Mixed or unsupported
versions, incomplete required fields and decreasing or out-of-range counters
make this group null while preserving battery and backlight evidence.

`reported_sleep_seconds` is the increase in continuous time beyond awake
Mach time. A dark panel alone does not establish sleep. Check this duration
against an independent clock, especially on builds missing wake-time clock
correction. Wall and continuous intervals must agree within two seconds.
Use the `gauge` readings from the per-cycle BatteryData dictionary. A missing
raw sample leaves mAh fields null even when an older top-level value exists.
`interval_mah_per_hour` divides positive net mAh loss by the entire gauge
interval in hours, including transitions. For two stamped endpoints,
`gauge_seconds` measures the time between completed battery publications
(`Tb710fuPowerSampleContinuousMs`). The `seconds` field measures the time
between snapshot commands. With two older snapshots, both ages are null and
`gauge_seconds` falls back to `seconds`. A flat or rising reading gives no
discharge rate.
Repeat long runs and compare intervals with similar awake time and starting
charge. The driver reports whole mAh. Each kernel needs its own pair.

## Paired media runs

```sh
./tb710fu-compare --bench > comparison.json
./libexec/iris-copy-paired --control
./libexec/iris-copy-paired --balanced
```

The benchmark checks synthetic RAW10 and Iris conversions before comparing
timings. It alternates which Iris binary runs first and rejects incomplete
groups or checksum mismatches. Use a fixed power source, display mode and
workload. Compare repeated paired runs against the baseline-only control.
A host result with `boardEvidence=false` measures the host CPU. The test
does not measure camera capture or hardware video decode.

## Native stylus

Use an unlocked desktop. `./tb710fu-target --pen-check` checks that the
driver exposes the 8191-range raw, first-contact and successfully delivered
peak counters. The base driver may lack these counters. The tool reports
incompatible data instead of treating it as a zero count. Compare
`sh pen-service.sh` and `sh pen-service.sh --chain` before and after the
test. Direct and nested thresholds belong to different registry layers.
An absent value is unknown.

Run `./tb710fu-target --pen-guide` for the window-only sequence. Tap the
center, then hover, tap lightly five times, tap normally five times, make
three stationary double-clicks, and drag once. Each stage compares driver
edges, AppKit window events and view callbacks. A pressure change or movement
alone does not count as a new click. AppKit click counts and the elapsed
time between two down events answer different questions.

Only `--pen-path SECONDS`, `--pen-guide-hid` and `--pen-prompts` request
shared access to the matching built-in SPI stylus. Keep other input devices
idle. The prompt sequence interleaves twenty short or long contacts at two
pressure levels. Lift after each contact even if the view missed it.
`--pen-prompts --fine-pressure` adds a separate ten-band summary. A change of
focus, a missing or interrupted report, a held tip, more than one contact,
a different peak bin in the driver or an unmatched edge invalidates that
prompt. A complete driver contact with zero window clicks remains observable.

Version 2 records HID pressure from 0 through 8191. Peak bands start at
0, 2048, 4096 and 6144. Fine bands start at 0, 64, 128, 256, 512, 1024,
2048, 4096, 6144 and 7168. The 6144 crossing count measures sustained or
repeated high pressure, without predicting an OS click threshold. Duration
bands start at 0, 40 and 180 ms. Only aggregates are printed. Do not pool
these results with older 4095-range experiments.
