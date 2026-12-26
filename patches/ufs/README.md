# TB710FU UFS adaptation

The active adapter exports `UniXNU/ShengUfs@8f7ea0f20edef952a62233275c2e1ac659f281e2`.
Both source storage and the isolated adapter use the ordered `PATCHES` tuple
in [the builder](../../scripts/build-tb710fu-ufs-adapter.py). Run the host
command below against that exact revision. Fetched caches stay unmodified.

See [boot compatibility](../../docs/TB710FU_BOOT_LAYOUT.md) before pairing a kernel with existing firmware.

## Current board series

- 0013–0017 adapt the controller, root and Data partitions, queue and DPU.
- 0018 pipelines large direct reads. 0019 keeps the board LUN4 boot-success handling.
- 0020 checks DMA reachability at the XNU translation granule. On 4 KiB
  kernels a 16 KiB-aligned virtual buffer and first physical address can
  hide three discontiguous pages. Each 4 KiB block must be translated
  before merging adjacent physical ranges. The aligned 16 KiB fast path
  applies only to kernels built with `XNU_ARM64_16K_PAGES=1`.
- 0021 waits for every issued read before returning a late mapping or issue
  failure. In the 257-block fixture the second request loses its mapping
  after the first doorbell. The queue must have no outstanding bits, busy
  slots or unreleased buffers on return.

The builder runs the command fixture twice, with the default 4 KiB flags
and with the board's 16 KiB flag. These tests reproduce descriptor and
queue errors in the production command code using simulated DMA. They do
not show which physical pages a specific tablet used during boot.

## Historical adaptation notes

The following numbered list describes the earlier
`UniXNU/ShengUfs@99d8bcd3e43dd24fc3c8437c67b5d4cc71ab94d0` port.
For a new build use the current builder and its pinned revision above.

1. `0001-sm8650-compatible.patch` accepts the board's exact DT compatible.
2. `0002-transactional-handoff.patch` plans the SMMU before stopping the idle
   firmware queue, snapshots both owners' register state and verifies rollback
   before resuming firmware DMA. A stale plan or unverified restoration keeps
   the queue stopped and panics. W1C interrupt status is cleared after the new
   queue is ready. Legacy firmware-list adoption and Sheng Wi-Fi/DPU options
   are refused on this board.
3. `0004-bringup-stage-trace.patch` writes stage lines from `start()`,
   `hostBringUp()` and `startRoot()` to the console capture ring using `printf`.
4. `0005-synchronous-bringup-checkpoints.patch` publishes 20 text checkpoints
   using the same optional live-log provider as SourceStorage. `ufsentry`
   appears in the footer before the first diagnostic print in `start()`.
   `ufsgate` precedes the provider gate. `ufsqown` covers firmware queue stop,
   SMMU programming and replacement queue start as one transition.
   The patch also removes the extra provider cast and four extra controller
   reads from the formatted probes. Run `tools/check_ufs_bringup_trace.py
   --source /path/to/pinned/ShengUfs` to verify placement, footer labels and
   the post-0002 behavior.
5. `0006-quiescent-sleep-replacement.patch` replaces the two `IOSleep` calls in
   `hostBringUp()` with `IODelay` loops after the post-wake stop.
6. `0007-quiescent-counter-spin.patch` replaces those loops and the command
   poll delay with a bounded `mach_absolute_time` spin: in a thread without a
   registered idle latency `IODelay` is itself a timer wait. `ufsspn`/`ufssetd`
   bracket the settle and `ufstur` precedes each LUN-ready attempt.
 7. `0008-runtime-root-partition.patch` makes the GPT partition carrying the root
    image a runtime value instead of the hardcoded "userdata", following the official
    vermeer dual-system fork: `RootLayout.h` uses `extern const char *gRootPartitionName`,
    `NativeUfs.cpp` defines it (default "userdata") and sets it from the
    `tb710fu-root-partition` boot argument at the start of `start()`, and the two
    RootLayout host tests define the symbol. A NUL-terminator check keeps a short
    name from matching a longer partition. This lets TB710FU keep Android's
    `userdata` and place the macOS root image in a separate `unixnu` partition;
    pass `tb710fu-root-partition=unixnu` for that layout. No transport, command,
    policy or error-string behaviour changes.
 8. `0003-minimal-source-runtime.patch` is selected only by the complete minimal
   source-storage archive builder. It disables the optional boot observer's
   declaration and call together when `TB710FU_UFS_NO_BOOT_OBSERVER=1`; it does
   not provide a no-op implementation. The isolated NativeUfs adapter uses
   patches 0001, 0002, 0004, 0005,
   0006, 0007, 0008 and 0009.
 9. `0009-quiet-command-probes.patch` keeps every command-path and spin probe
    but gates their output behind the `tb710fu-cmd-trace` boot argument: a
    retried bring-up used to scroll hundreds of screens of `cmd-*` lines and
    bury the stage that actually stopped. The `ufs*` stage tags and the
    CKPT-TEXT footer stay unconditional. The compile-time provider and the
    run-time accessor precede the `TransferPoll.h` and `RootCommands.h`
    includes, because `TransferPoll.h` resolves the call while its template
    body is parsed; a later definition is a device-build error the host
    harness never sees.
10. `0012-tb710fu-dpu-scanout.patch` gives the display's context bank a
    page-granular stage-1 table, enabled by this board's own
    `tb710fu-dpu-scanout` boot argument. Before it, `dpuEnable()` identity-mapped
    `0x80000000..0xffffffff` with two 1 GiB block descriptors: the display's
    framebuffer at `0xd5100000` was inside that range, so the fetch did not fault
    for being unmapped and the 0002 fault watch reported success while the display
    still fetched nothing. Group 2 keeps its identity block so the boot loader's
    scanout at `0xb8000000` still works; group 3 — on this board only the splash
    reservation — becomes a table over exactly `[0xd5100000, 0xd7c00000)`, the
    range the board ADT's `/reserved-memory/splash_region` declares. Ported from
    the same SoC's caihong port, which splices equivalent tables into the driver
    at build time; here it is a patch, so the source stays reproducible from this
    directory alone. Patch 0002 still refuses `sheng-wifi`, `sheng-dpu` and
    `sheng-dpu-scanout` by name, because those carry the other board's
    expectations; the TB710FU name reaches the same survey and the same table.
    Not yet verified on hardware.

The controller/GCC/SID facts come from the same-device Linux commit
`4d04410798b538fbe4b50664e3a66d9500a2ed31`, documented in
[`UFS_PORT.md`](../../docs/UFS_PORT.md). SMMUv2 register semantics follow ARM
IHI 0062D.c and the pinned official
[`ArmSmmu4KStreams.c`](https://github.com/UniXNU/ArmSmmu4K/blob/83969cd874503e65997ff7639f7dcf3d0a92cd17/ArmSmmu4KStreams.c):
sCR0.CLIENTPD is bit 0 (clear means clients enabled), IDR0.SMS is bit 27, and
EXIDENABLE is bit 3. This adapter refuses the extended-ID format. SMMUv3's
CR0.SMMUEN must not be used to interpret this SMMUv2 register.

The production SMMU and queue/command tests pass under Debian g++ 14.2.0 and
clang++ 19.1.7 with warnings treated as errors. Run the same patch/staging/test
path used by CI without requiring XNU compiler records:

```sh
CXX=clang++ python3 scripts/build-tb710fu-ufs-adapter.py \
  --host-tests-only --source /path/to/pinned/ShengUfs \
  --tree .work/ufs-host-validation
```

`build/tb710fu-ufs-adapter/host-tests.json` beneath that tree records compiler,
commands, patch hashes and input hashes. Tests use simulated MMIO and DMA;
they do not qualify TB710FU hardware. The separate static block-device ABI
audit is documented in `docs/SOURCE_STORAGE_ABI.md`. After the complete archive
build passed, the board selected `SOURCE_STORAGE=y` plus explicit archive and
startup integration; `NATIVE_UFS=n` keeps automatic personalities absent.
That integration requires its own native/prelink and runtime verification.
