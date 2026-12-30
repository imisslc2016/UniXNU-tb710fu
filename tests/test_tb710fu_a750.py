"""Replay the A750 driver's actual wait paths with ordered device events."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


PACKAGE = Path(__file__).resolve().parents[1] / "package"
GPU = PACKAGE / "Tb710fuA750"
DRIVER = (GPU / "Tb710fuA750Driver.cpp").read_text(encoding="utf-8")


def section(start, end):
    i = DRIVER.index(start)
    return DRIVER[i:DRIVER.index(end, i)]


def run(*parts):
    with tempfile.TemporaryDirectory() as tmp:
        cpp = Path(tmp) / "a750.cpp"
        cpp.write_text("\n".join(parts), encoding="utf-8")
        exe = cpp.with_suffix(".exe")
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        flags = shlex.split(os.environ.get("CXXFLAGS", ""))
        subprocess.run([*compiler, *flags, "-UNDEBUG", "-std=c++17", "-I", str(PACKAGE),
                        str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


class A750WaitTests(unittest.TestCase):
    def test_dcvs_job_wake_and_idle_intervals(self):
        cpu = (PACKAGE / "Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")
        run(r"""
#include <cassert>
#include <cstdio>
#include "Tb710fuPowerPolicy.h"
#include "Tb710fuA750/Tb710fuA750DcvsSource.h"
using wait_result_t = int;
using event_t = void *;
enum { THREAD_WAITING, THREAD_UNINT, NSEC_PER_MSEC, THREAD_AWAKENED, THREAD_CONTINUE_NULL,
       AdrenoHfiSuccess };
uint64_t gInteractionStart, gPolicyChanged;
uint32_t native_gpu_dcvs[4], gGpuResetting;
bool gGraphicsLive = true;
""", section("uint32_t gDcvsState =", "struct GpuLlccSliceState"), r"""
enum Scenario { Quiet, Off, DarkJob, DarkControl, Relight, TurnOff, BeforeWait, AtWait, WhileBlocked, Pending, Locked,
                Hot, Invalid, Touch, Display, Forced, Reset, Busy, Single, NextSubmit, AfterSnapshot,
                Unretired, Unknown, Pair, TouchJob, FenceJob,
                SlowDisplay, Finished, AlmostBusy, Warm, Override, NoBcl, OffDisplay, OldWait, ShortSample };
struct End {};
struct Simulation {
    uint64_t time;
    unsigned delays[10], steps, wakes, clears, votes, issued, reads, firstVote;
    int mode;
    Scenario test;
    bool lit;
} s;
extern "C" void native_adreno_display_fence_wait();
struct IOMemoryMap { uintptr_t getVirtualAddress() { return 1; } void release() {} } map;
IOMemoryMap *mapMmio(uint64_t, int) { return &map; }
int current_thread() { return 1; }
void thread_terminate(int) { assert(false); }
bool hfiHealthy() { return true; }
int hfiCoreRead32(unsigned reg, uint32_t &v) {
    v = 1;
    if (reg == 0x1f844u && s.test == Busy) v = uint32_t((s.time / 1000) * 19);
    if (reg == 0x1f844u && s.test >= SlowDisplay && s.steps) {
        // One busy interval only. Later ticks must not see a fresh wait.
        const unsigned pct = s.test == AlmostBusy ? 85 : 88;
        v += 19200u * (s.test == ShortSample ? 2 : 16) * pct / 100;
    }
    return 0;
}
int hfiCoreWrite32(unsigned, uint32_t) { assert(false); return 1; }
unsigned hfiExchange(unsigned, const uint32_t *, unsigned, uint32_t &, uint32_t &) {
    assert(false); return 1;
}
bool sendDcvsVote(unsigned level) {
    if (!s.votes++) s.firstVote = level;
    assert(level <= 12);
    return true;
}
void PE_parse_boot_argn(const char *, unsigned *out, unsigned) { *out = 1; }
int tb710fu_power_mode() { return s.mode; }
bool readGpuTemperature(uintptr_t, int &t) {
    ++s.reads;
    t = s.test == Hot || s.test == Warm ? 830 : 500;
    return s.test != Invalid || s.reads == 1;
}
uint64_t mach_absolute_time() { return s.time; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
extern "C" uint64_t tb710fu_touch_last_mach() { return s.test == Touch || s.test == TouchJob ? s.time : 0; }
extern "C" bool tb710fu_backlight_is_off() {
    return s.test == Off || s.test == OffDisplay || s.test == DarkJob || s.test == DarkControl ||
        (s.test == Relight && !s.lit) || (s.test == TurnOff && s.steps >= 2);
}
static void wakeIdleDcvs(bool);
extern "C" void tb710fu_a750_job_submitted();
extern "C" bool sheng_sched_has_active_gpu_render();
void burst() {
    s.time += 1000000;
    ++s.issued;
    for (int k = 0; k < 8; ++k) tb710fu_a750_job_submitted();
}
bool native_adreno_fences(uint32_t *sub, uint32_t *ret) {
    *sub = s.issued;
    *ret = s.issued - (s.test == Pending || s.test == Unretired || (s.test == Relight && s.issued > 20) ||
                       (s.test >= SlowDisplay && s.test != Finished));
    if (s.test == BeforeWait && s.steps == 1) burst();
    if (s.test == AfterSnapshot && s.steps == 5) {
        burst();
        assert(sheng_sched_has_active_gpu_render());
    }
    return s.test != Locked && !(s.test == Unknown && s.steps > 1);
}
void delay(unsigned ms) {
    if (s.steps == (s.test >= Single && s.test < SlowDisplay ? 9u : 5u)) throw End{};
    s.delays[s.steps++] = ms;
}
void IOSleep(unsigned ms) { delay(ms); s.time += ms * 1000000ull; }
void thread_wakeup(event_t e) { assert(e == &gInteractionStart); ++s.wakes; }
void clear_wait(int, int) { ++s.clears; }
int assert_wait_timeout(event_t, int, unsigned ms, int) {
    delay(ms);
    if (s.steps == 2 && s.test == AtWait) burst();
    return THREAD_WAITING;
}
void thread_block(int) {
    if (s.steps == 2 && s.test == Relight) {
        // A dark fence cannot set a UI hint. A relight must interrupt the
        // one-second wait and the next sample must see the unretired job.
        assert(s.delays[1] == 1000 && gDcvsIdleArmed && gDcvsDarkWaits == 1);
        burst();
        native_adreno_display_fence_wait();
        assert(!s.wakes && !gDcvsDisplayWaitMach);
        s.time += 20000000;
        s.lit = true;
        tb710fu_interaction_started(s.time);
        return;
    }
    if (s.steps == 5 && s.test == NextSubmit) {
        assert(gDcvsSparseSamples && sheng_sched_has_active_gpu_render());
        burst();
        assert(sheng_sched_has_active_gpu_render());
        return;
    }
    if (s.steps == 6 && s.test == AfterSnapshot) assert(sheng_sched_has_active_gpu_render());
    if (s.steps == 2 && (s.test == DarkJob || s.test == DarkControl || s.test == TurnOff)) {
        const auto end = s.time + s.delays[1] * 1000000ull;
        burst();
        assert(!s.wakes && gDcvsIdleArmed && !gInteractionStart);
        if (s.test == DarkControl) wakeIdleDcvs(false);
        else s.time = end;
    } else if (s.steps == 1 && s.test >= Single) {
        s.time += s.test == ShortSample ? 2000000ull : 16000000ull;
        s.issued += s.test == Pair ? 2 : 1;
        if (s.test >= FenceJob && s.test != OldWait) native_adreno_display_fence_wait();
    } else if (s.steps == 2 && s.test == WhileBlocked) burst();
    else s.time += s.delays[s.steps - 1] * 1000000ull;
    gGpuResetting = s.test == Reset && s.steps == 2;
}
""", cpu[cpu.index('static void signalGovernor('):
         cpu.index("void detectCpuDomains() {")],
            section('extern "C" bool sheng_sched_has_active_gpu_render(void)', "// ---- Stage 13:"),
            section('extern "C" void tb710fu_a750_job_submitted(void)',
                    'const TbPower::GpuSample *tb710fu_dcvs_sample()'), r"""
void check(Scenario test, unsigned second, int mode = TbPower::Balanced) {
    s = {}; s.test = test; s.mode = mode; s.time = 1000000000; s.issued = 20;
    gPolicyChanged = gInteractionStart = gDcvsIdleArmed = gGpuResetting = 0;
    gDcvsForceLevel = test == Forced || test == Override ? 4u : 0;
    gDcvsDisplayWaitMach = test == Display || test == OldWait ? s.time : 0;
    gDcvsBcl = test == NoBcl ? 2 : 1;
    gDcvsDarkWaits = gDcvsDisplayRises = gDcvsSparseSamples = 0;
    try { dcvsWorker(nullptr, 0); } catch (End &) {}
    if (test >= Single) {
        if (test < SlowDisplay) {
            assert(sheng_sched_has_active_gpu_render());
            if (test == NextSubmit || test == AfterSnapshot) {
                assert(gDcvsSparseSamples && !s.wakes);
                return;
            }
            const bool sparse = test == Single && mode != TbPower::Performance;
            assert(bool(gDcvsSparseSamples) == sparse);
            assert(gDcvsSample.sparseAfter(1000000000, s.time, 32000000) == sparse);
        } else {
            assert(s.firstVote == second);
            assert(gDcvsDisplayRises == (test == SlowDisplay && mode == TbPower::Balanced));
            if (test == OffDisplay) assert(!s.wakes && !gDcvsDisplayWaitMach);
        }
        return;
    }
    assert(s.delays[0] == 16 && s.delays[1] == second);
    if (test == Relight) {
        assert(s.lit && s.wakes == 1 && s.delays[2] <= 16 && s.votes);
        assert(sheng_sched_has_active_gpu_render() && !gDcvsSparseSamples);
        return;
    }
    if (test == BeforeWait || test == AtWait || test == WhileBlocked || test == DarkControl) {
        assert(s.wakes == 1 && s.clears == (test == BeforeWait || test == AtWait) && s.delays[2] == 6);
    } else assert(!s.wakes && !s.clears);
    if (test == Quiet || test == Off) {
        // Saver's first 16 ms tick leaves 64 ms of the TSENS budget.
        const unsigned steady = mode == TbPower::Saver ? 80u : second;
        assert(!s.votes && s.delays[2] == steady && s.delays[4] == steady);
    }
    if (test == Busy || test == Touch || test == Display || test == Forced) assert(s.votes);
    if (test == Reset || test == Invalid) assert(s.delays[2] == 16);
}
int main() {
    check(Quiet, 48); check(Quiet, 64, TbPower::Saver);
    check(Quiet, 48, TbPower::Performance); check(Off, 1000);
    check(BeforeWait, 48); check(AtWait, 48); check(WhileBlocked, 48);
    check(WhileBlocked, 64, TbPower::Saver);
    check(DarkJob, 1000); check(DarkControl, 1000); check(Relight, 1000); check(TurnOff, 48);
    check(Pending, 16); check(Locked, 16); check(Hot, 16);
    check(Invalid, 48); check(Reset, 48);
    check(Touch, 6); check(Display, 6); check(Forced, 16); check(Busy, 16);
    check(Single, 0); check(Single, 0, TbPower::Saver); check(Single, 0, TbPower::Performance);
    check(NextSubmit, 0); check(AfterSnapshot, 0);
    check(Unretired, 0); check(Unknown, 0); check(Pair, 0); check(TouchJob, 0); check(FenceJob, 0);
    check(SlowDisplay, 8); check(SlowDisplay, 4, TbPower::Saver);
    check(Finished, 6); check(AlmostBusy, 6); check(Warm, 6); check(Override, 4);
    check(NoBcl, 0); check(OffDisplay, 0); check(OldWait, 6); check(ShortSample, 6);
}
""")

    def test_ring_completion_registration(self):
        run(r"""
#include <cstdint>
#include <cassert>
using event_t = const volatile void *;
enum { THREAD_WAITING = 1, THREAD_UNINT, THREAD_AWAKENED, THREAD_CONTINUE_NULL,
       NSEC_PER_USEC };
struct NativeAdrenoRingClock {
    void *cookie;
    uint64_t (*now_us)(void *);
    int (*idle)(void *);
};
uint64_t mach_absolute_time() { return 0; }
void absolutetime_to_nanoseconds(uint64_t, uint64_t *ns) { *ns = 0; }
bool ml_get_interrupts_enabled() { return true; }
bool ml_at_interrupt_context() { return false; }
int preempt, mode, arms, wakes, clears, blocks, fallback;
int get_preemption_level() { return preempt; }
int current_thread() { return 1; }
void IODelay(unsigned us) { assert(us == 100); ++fallback; }
void thread_wakeup(event_t) { ++wakes; }
void clear_wait(int, int) { ++clears; }
int assert_wait_timeout(event_t, int, int, int);
int thread_block(int);
""", section("volatile uint32_t gGpuIrqReady", "// Diagnostic report strings"),
            section("const NativeAdrenoRingClock kRingClock", "// ---- Stage 2:"),
            "void completion(uint32_t st) {",
            section("    native_adreno_gpu_interrupt(st);", "static volatile uint32_t gGpuResetting")
            .split("\n", 1)[1], r"""
constexpr uint32_t done = 1u << 20;
int assert_wait_timeout(event_t e, int how, int duration, int scale) {
    assert(e == &gGpuIdleEvent && how == THREAD_UNINT);
    assert(duration == 1000 && scale == NSEC_PER_USEC);
    ++arms;
    if (mode == 1) completion(done);             // Before wait registration returns.
    if (mode == 2) return 0;                     // Registration refused.
    if (mode == 3) {                             // Two simultaneous waiters.
        mode = 1;
        kRingClock.idle(nullptr);
    }
    if (mode == 4) completion(2);               // Unrelated interrupt.
    return THREAD_WAITING;
}
int thread_block(int) {
    ++blocks;
    if (mode == 5) completion(done);
    return 0;
}
int main() {
    kRingClock.idle(nullptr);
    gGpuIrqReady = 1;
    preempt = 1;
    kRingClock.idle(nullptr);
    assert(!arms && fallback == 2);
    preempt = 0;
    completion(done);
    assert(!wakes);
    gGpuIdleEvent = uint64_t(UINT32_MAX) << 32;
    mode = 1;
    kRingClock.idle(nullptr);
    assert(gGpuIdleEvent == 0 && clears == 1 && wakes == 1 && !blocks);
    mode = 2;
    kRingClock.idle(nullptr);
    assert(!blocks && !uint32_t(gGpuIdleEvent));
    mode = 3;
    kRingClock.idle(nullptr);
    assert(clears == 3 && wakes == 2 && !blocks && !uint32_t(gGpuIdleEvent));
    mode = 4;
    kRingClock.idle(nullptr);
    assert(blocks == 1 && wakes == 2);
    mode = 5;
    kRingClock.idle(nullptr);
    assert(blocks == 2 && wakes == 3 && !uint32_t(gGpuIdleEvent));
}
""")

    def test_hfi_and_oob_interrupt_snapshot(self):
        registers = (GPU / "ShengGmuSource.h").read_text(encoding="utf-8")
        run(r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
""", "\n".join(line for line in registers.splitlines()
               if line.startswith(("#define REG_GMU_", "#define SHENG_GMU_CM3_FATAL_MASK",
                                   "#define SHENG_GMU_AO_FATAL_MASK"))), r"""
enum AdrenoHfiStatus { AdrenoHfiSuccess, AdrenoHfiWaitError, AdrenoHfiEmpty,
                       AdrenoHfiTimeout, AdrenoHfiCorrupt };
using IOReturn = unsigned;
enum { kIOReturnSuccess, kIOReturnIOError, kIOReturnTimeout, kIOReturnNotReady,
       kGpuCcBase, kGpuCcBytes, kGxCfgGdsc, NSEC_PER_MSEC };
struct Map { uintptr_t getVirtualAddress() { return 0; } void release() {} };
using IOMemoryMap = Map;
Map map;
Map *mapMmio(unsigned, unsigned) { return &map; }
#define OSSafeReleaseNULL(p) ((p) = nullptr)
char gRepGx[128];
struct { int hfi; } gGmuDevice;
uint32_t gSmmuGlobalFault, gSmmuGmuFault;
constexpr uint32_t oob = 1u << 31, fatal = SHENG_GMU_CM3_FATAL_MASK;
struct Bus {
    uint32_t irq[16], ao, reset, gx, fail;
    unsigned reads, infos, clears, polls, requests, sends, waits;
    bool empty;
} b;
uint64_t mach_absolute_time() { return 1; }
void clock_interval_to_deadline(int, int, uint64_t *d) { *d = 2; }
void IOSleep(unsigned) { ++b.waits; }
void IODelay(unsigned) { ++b.waits; }
int hfiCoreRead32(uint32_t reg, uint32_t &v) {
    if (++b.reads == b.fail) return 1;
    switch (reg) {
    case REG_GMU_CM3_SYSRESET: v = b.reset; break;
    case REG_GMU_HFI_CTRL_STATUS: v = 1; break;
    case REG_GMU_AO_HOST_INTERRUPT_STATUS: v = b.ao; break;
    case REG_GMU_GMU2HOST_INTR_INFO:
        v = b.infos < 16 ? b.irq[b.infos] : 0; ++b.infos; break;
    case REG_GMU_AO_AHB_FENCE_CTRL: v = 0; break;
    default: assert(false);
    }
    return 0;
}
int hfiCoreWrite32(uint32_t reg, uint32_t v) {
    if (reg == REG_GMU_GMU2HOST_INTR_CLR) b.clears |= v;
    else { assert(reg == REG_GMU_HOST2GMU_INTR_SET); ++b.requests; }
    return 0;
}
uint32_t mmioRead32(uintptr_t, int) { return b.gx; }
unsigned ShengGmuPerfVote(unsigned, unsigned *) { return 0; }
AdrenoHfiStatus AdrenoHfiSend(int *, unsigned, const uint32_t *, size_t, uint32_t *) {
    ++b.sends; return AdrenoHfiSuccess;
}
AdrenoHfiStatus AdrenoHfiPoll(int *, uint32_t *, size_t, size_t *, uint32_t *) {
    ++b.polls;
    if (b.empty) { b.empty = false; return AdrenoHfiEmpty; }
    return AdrenoHfiSuccess;
}
""", section("bool hfiHealthy(", "const NativeAdrenoRingClock kRingClock"),
            section("AdrenoHfiStatus hfiExchange(", "int stageGmuFirmwareAndHfi("),
            section("IOReturn stageGxPowerUp()", "// ---- Stage 8:"), r"""
AdrenoHfiStatus send() {
    uint32_t hdr = 0, err = 0;
    return hfiExchange(30, nullptr, 0, hdr, err);
}
int main() {
    b = {}; b.irq[1] = 1;
    assert(send() == AdrenoHfiSuccess && b.reads == 8 && b.infos == 2);
    assert(b.polls == 1 && b.clears == 1 && !b.waits);
    b = {}; b.irq[1] = 4; b.irq[2] = 1; b.irq[3] = 1; b.empty = true;
    assert(send() == AdrenoHfiSuccess && b.polls == 2 && b.waits == 2 && b.reads == 16);
    for (unsigned i = 1; i <= 8; ++i) {
        b = {}; b.irq[1] = 1; b.fail = i;
        assert(send() == AdrenoHfiWaitError && !b.polls && !b.clears);
    }
    b = {}; b.irq[1] = fatal | 1u;
    assert(send() == AdrenoHfiWaitError && !b.polls && !b.clears);
    b = {}; b.ao = SHENG_GMU_AO_FATAL_MASK;
    assert(send() == AdrenoHfiWaitError && !b.sends);
    b = {}; b.reset = 1;
    assert(send() == AdrenoHfiWaitError && !b.sends);
    b = {}; gSmmuGmuFault = 1;
    assert(send() == AdrenoHfiWaitError && !b.reads);
    gSmmuGmuFault = 0;
    assert(send() == AdrenoHfiTimeout && b.waits == 1005 && b.infos == 1006);

    // GX preflight, HFI preflight + ACK, stale OOB check, then OOB response.
    for (uint32_t invalid : {oob, fatal, oob | fatal}) {
        b = {}; b.irq[2] = 1; b.irq[3] = invalid;
        assert(stageGxPowerUp() == kIOReturnIOError && !b.requests);
    }
    b = {}; b.irq[2] = 1; b.irq[4] = oob | fatal; b.gx = 1u << 16;
    assert(stageGxPowerUp() == kIOReturnIOError && b.requests == 1);
    b = {}; b.irq[2] = 1; b.irq[4] = oob;
    assert(stageGxPowerUp() == kIOReturnTimeout && b.waits == 200);
    b = {}; b.irq[2] = 1; b.irq[5] = oob; b.gx = 1u << 16;
    assert(stageGxPowerUp() == kIOReturnSuccess && b.infos == 6 && b.waits == 1);
    assert(b.clears == (oob | 1u));
}
""")


if __name__ == "__main__":
    unittest.main()
