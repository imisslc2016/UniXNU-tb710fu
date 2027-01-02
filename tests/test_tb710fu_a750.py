"""Replay the A750 driver's actual wait paths with ordered device events."""
import ast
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
    def test_first_submission_wakes_lit_idle_worker(self):
        # Compile the same accepted-job block as the pinned NativeAdrenoSubmit
        # view, including jobs with no compositor write targets.
        recipe = (PACKAGE.parent / "scripts/build-tb710fu-a750.py").read_text(encoding="utf-8")
        replacements = next(ast.literal_eval(n.value) for n in ast.walk(ast.parse(recipe))
                            if isinstance(n, ast.Assign) and any(
                                isinstance(t, ast.Name) and t.id == "submit_replacements"
                                for t in n.targets))
        hook = replacements["    recordSurfaceWrites(job->writes,job->write_count,job->writes_complete);\n"]
        cpu = (PACKAGE / "Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")
        stamps = cpu[cpu.index("uint64_t gInteractionStart ="):cpu.index("struct sysctl_oid gPowerModeOid")]
        stamps += cpu[cpu.index('extern "C" int tb710fu_latency_policy(void) {'):
                      cpu.index('extern "C" void tb710fu_cpu_sleep_prepare(')]
        waits = cpu[cpu.index("// The touch and display workloops"):cpu.index("void detectCpuDomains() {")]
        start = cpu.index("    const auto *gpuSample = tb710fu_dcvs_sample()")
        cursor = cpu[start:cpu.index("    uint64_t winNs =", start)]
        start = cpu.index("        bool resetFrames;")
        frames = cpu[start:cpu.index("        const uint64_t lastTouch =", start)]
        run(r"""
#include <cassert>
#include <cstdio>
#include "Tb710fuPowerPolicy.h"
#include "Tb710fuA750/Tb710fuA750DcvsSource.h"
using wait_result_t = int;
using event_t = void *;
enum { AdrenoHfiSuccess, THREAD_WAITING, THREAD_UNINT, NSEC_PER_MSEC, THREAD_AWAKENED,
       THREAD_CONTINUE_NULL };
uint32_t native_gpu_dcvs[4];
bool gGraphicsLive = true;
""", stamps, section("uint32_t gDcvsState =", "struct GpuLlccSliceState"),
            section("static volatile uint32_t gGpuResetting", "static void discardDcvsHistory()"), r"""
enum Scenario { Quiet, BeforeArm, AfterSnapshot, Enqueue, Blocked, DpBlocked, Dark, Blank,
                DpOff, Relight, RelightBurst, BetweenPolls, Standby, DpStandby, Reset, Pending,
                Locked, Touch, Busy, Forced, Hot, Display, Consecutive, NoBcl };
struct Stop {};
struct {
    Scenario test;
    int mode;
    uint64_t now;
    unsigned step, waits[3], issued, wakes, early, votes, writes;
    bool dark, dpActive;
} s;
struct IOMemoryMap { uintptr_t getVirtualAddress() { return 1; } void release() {} } map;
IOMemoryMap *mapMmio(uint64_t, int) { return &map; }
int current_thread() { return 1; }
void thread_terminate(int) { assert(false); }
void IOSleep(unsigned);
bool hfiHealthy() { return true; }
int hfiCoreRead32(unsigned reg, uint32_t &v) {
    v = reg == 0x1f844u && s.test == Busy ? uint32_t((s.now / 1000) * 19) : 1;
    return 0;
}
int hfiCoreWrite32(unsigned, uint32_t) { assert(false); return 1; }
unsigned hfiExchange(unsigned, const uint32_t *, unsigned, uint32_t &, uint32_t &) {
    assert(false); return 1;
}
bool sendDcvsVote(unsigned level) { ++s.votes; assert(level <= 12); return true; }
void PE_parse_boot_argn(const char *, unsigned *out, unsigned) { *out = 1; }
int tb710fu_power_mode() { return s.mode; }
bool readGpuTemperature(uintptr_t, int &t) { t = s.test == Hot ? 940 : 500; return true; }
uint64_t mach_absolute_time() { return s.now; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
extern "C" uint64_t tb710fu_touch_last_mach() { return s.test == Touch ? s.now : 0; }
extern "C" bool tb710fu_cpu_frame_idle() { return true; }
extern "C" bool tb710fu_backlight_is_off() { return s.dark; }
extern "C" bool tb710fu_dp_dpu_is_active() { return s.dpActive; }
void thread_wakeup(event_t e) { assert(e == &gInteractionStart); ++s.wakes; }
void clear_wait(int, int) { ++s.early; }
""", section('extern "C" void tb710fu_a750_job_submitted(void)',
             'extern "C" int tb710fu_a750_temp_deci_c(void)'), r"""
struct Write { uint64_t first_pa; };
struct Job { Write writes[1]; unsigned write_count; bool writes_complete; };
void recordSurfaceWrites(Write *, unsigned, bool) { ++s.writes; }
void tb710fu_dpu_ubwc_note_gpu_write(uint64_t, unsigned, unsigned) { assert(false); }
void submit() {
    s.now += 100000;
    Job accepted{}, *job = &accepted;
    unsigned value = ++s.issued, index = 0;
""", hook, r"""
}
void burst() { for (int i = 0; i < 8; ++i) submit(); }
void cpuFrameWindows() {
    s = {};
    const int mode = TbPower::Performance;
    const uint64_t ns = 12000000, frameAbs = 2 * ns, interactionAbs = 10 * ns;
    uint64_t frameEnd = 0, highFpsEnd = 0;
    TbPower::SubmitWindow submitWindow{};
""", cursor, r"""
    auto sample = [&] {
        const uint64_t t = s.now += ns;
        const bool screenOff = tb710fu_displays_off();
""", frames, r"""
    };
    submit(); sample();
    assert(frameEnd > s.now && !highFpsEnd);
    s.dark = true; burst(); s.dark = false; submit(); sample();
    assert(frameEnd > s.now && !highFpsEnd);  // A single new frame, not a pair.
    submit(); sample();
    assert(highFpsEnd > s.now);
    s.dark = true; burst(); s.dark = false; sample();
    assert(!frameEnd && !highFpsEnd);         // A whole dark interval between polls.
    s.dark = true; sample(); burst(); s.dark = false; sample();
    assert(!frameEnd && !highFpsEnd);         // Late dark work during an idle wait.
    s.dark = true; burst(); s.dark = false; burst(); sample();
    assert(frameEnd > s.now && highFpsEnd > s.now);
    s.dark = true; sample();
    assert(!frameEnd && !highFpsEnd);
    s.dpActive = true; submit(); sample();
    assert(frameEnd > s.now && !highFpsEnd);  // DP alone keeps submissions lit.
    s.dpActive = false; burst(); sample();
    assert(!frameEnd && !highFpsEnd);         // Disabling DP restores dark reset.
}
bool native_adreno_fences(uint32_t *sub, uint32_t *ret) {
    if (tb710fu_displays_off() || s.test == Touch || s.test == Busy || s.test == Forced || s.test == Hot)
        assert(!gDcvsIdleArmed);
    *sub = s.issued;
    *ret = s.issued - (s.test == Pending);
    if (s.step == 1 && s.test == AfterSnapshot) burst();
    return s.test != Locked;
}
int assert_wait_timeout(event_t event, int, unsigned ms, int) {
    if (s.step == 3) throw Stop{};
    if (ms > 6) assert(event == &gInteractionStart);
    s.waits[s.step++] = ms;
    if (s.step == 2 && s.test == Enqueue) burst();
    return THREAD_WAITING;
}
void thread_block(int) {
    if (s.step == 1 && (s.test == BeforeArm || s.test == BetweenPolls)) submit();
    if (s.step <= 2 && s.test == Consecutive) submit();
    if (s.step == 2) {
        if (s.test == Blocked || s.test == DpBlocked) { burst(); return; }
        if (s.test == BetweenPolls) { s.dark = true; burst(); s.dark = false; submit(); }
        if (s.test == Display) { ++s.now; native_adreno_display_fence_wait(); return; }
        if (s.test == Blank) s.dark = true;
        if (s.test == DpOff) s.dpActive = false;
        if (s.test == Standby || s.test == DpStandby) gGpuSleepCycle = 1;
        if (s.test == Reset) gGpuResetting = 1;
        if (tb710fu_displays_off() || (gGpuSleepCycle & 1u) || gGpuResetting) {
            burst();
            if (!gGpuResetting) native_adreno_display_fence_wait();
            assert(!s.wakes && !gDcvsDisplayWaitMach);
        }
        if (s.test == Pending || s.test == Locked || s.test == Touch ||
            s.test == Busy || s.test == Forced || s.test == Hot) assert(!gDcvsIdleArmed);
    }
    if (s.step == 3 && (s.test == Standby || s.test == DpStandby)) assert(gGpuSleepAck && !gDcvsIdleArmed);
    if (s.step == 3 && (s.test == Relight || s.test == RelightBurst)) {
        // Include dark work accepted after the last screen-off sample.
        if (s.mode == TbPower::Performance) burst();
        s.dark = false;
        tb710fu_interaction_started(++s.now);
        if (s.mode == TbPower::Balanced) submit();
        if (s.test == RelightBurst) burst();
        return;
    }
    s.now += s.waits[s.step - 1] * 1000000ull;
}
void IOSleep(unsigned ms) {
    assert(ms == 6);
    if (s.step == 3) throw Stop{};
    s.waits[s.step++] = ms;
    s.now += ms * 1000000ull;
}
""", waits, section('extern "C" bool sheng_sched_has_active_gpu_render(void)', "// ---- Stage 13:"), r"""
void check(Scenario test, unsigned second, int mode = TbPower::Balanced) {
    s = {}; s.test = test; s.mode = mode; s.now = 1000000000; s.issued = 20;
    const bool relight = test == Relight || test == RelightBurst;
    const bool dp = test == DpBlocked || test == DpOff || test == DpStandby;
    s.dark = test == Dark || relight || dp;
    s.dpActive = dp;
    gInteractionStart = gDcvsDisplayWaitMach = 0;
    gDcvsIdleArmed = 0;
    gGpuResetting = gGpuSleepCycle = gGpuSleepAck = 0;
    gDcvsForceLevel = test == Forced ? 4u : 0;
    gDcvsBcl = test == NoBcl ? 2u : 1u;
    try { dcvsWorker(nullptr, 0); } catch (Stop &) {}
    assert(s.waits[0] == 16 && s.waits[1] == second);
    assert(s.writes == s.issued - 20);
    assert(s.early == (test == AfterSnapshot || test == Enqueue));
    assert(s.wakes == (s.early || test == Blocked || test == DpBlocked || test == Display || relight));
    if (s.early || test == Blocked || test == DpBlocked) assert(s.waits[2] == 16);
    if (test == DpBlocked) assert(s.votes);
    if (test == Standby || test == DpStandby) assert(s.waits[2] == 2000);
    if (test == Dark || test == Blank || test == DpOff || test == Relight) assert(s.waits[2] == 1000 && !s.votes);
    if (test == RelightBurst) assert(s.waits[2] == 1000 && s.votes);
    if (test == BetweenPolls) assert(!s.votes);
    if (test == Quiet) assert(s.waits[2] == second && !s.votes);
    if (test == Touch || test == Display || test == Forced || test == Consecutive) assert(s.votes);
    assert(sheng_sched_has_active_gpu_render() == (test == Busy));
}
int main() {
    cpuFrameWindows();
    check(Quiet, 32); check(Quiet, 64, TbPower::Saver); check(Quiet, 24, TbPower::Performance);
    check(BeforeArm, 16); check(AfterSnapshot, 32); check(Enqueue, 32); check(Blocked, 32);
    check(DpBlocked, 32); check(Dark, 1000); check(Blank, 32); check(DpOff, 32);
    check(Relight, 1000); check(Standby, 32); check(DpStandby, 32); check(Reset, 32);
    check(Relight, 1000, TbPower::Performance); check(RelightBurst, 1000, TbPower::Performance);
    check(BetweenPolls, 16);
    check(Pending, 16); check(Locked, 16); check(Touch, 6); check(Busy, 16);
    check(Forced, 16); check(Hot, 16); check(Display, 32); check(Consecutive, 16); check(NoBcl, 40);
}
""")

    def test_ring_completion_registration(self):
        run(r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
using event_t = const volatile void *;
enum { THREAD_WAITING = 1, THREAD_UNINT, THREAD_AWAKENED, THREAD_CONTINUE_NULL,
       NSEC_PER_USEC, kGpuIrqSpi, TB_CP_RBBM_INT_0_STATUS, TB_CP_RBBM_INT_CLEAR_CMD };
struct NativeAdrenoRingClock {
    void *cookie;
    uint64_t (*now_us)(void *);
    int (*idle)(void *);
};
uint64_t mach_absolute_time() { return 0; }
void absolutetime_to_nanoseconds(uint64_t, uint64_t *ns) { *ns = 0; }
bool ml_get_interrupts_enabled() { return true; }
bool ml_at_interrupt_context() { return false; }
enum Scenario { Early, Refused, Nested, Unrelated, Blocked } scenario;
int preempt, arms, wakes, clears, blocks, fallback;
int get_preemption_level() { return preempt; }
int current_thread() { return 1; }
void IODelay(unsigned us) { assert(us == 100); ++fallback; }
void thread_wakeup(event_t) { ++wakes; }
void clear_wait(int, int) { ++clears; }
int assert_wait_timeout(event_t, int, int, int);
int thread_block(int);
constexpr uint32_t done = 1u << 20, TB_CP_A750_GPU_IRQ_MASK = done | 2u;
uint32_t status;
struct ShengGmuIo { void *cookie; int barrier(void *) const { return 0; } } io;
int cpRead32(void *, int, uint32_t *v) { *v = status; return 0; }
int cpWrite32(void *, int, uint32_t v) { assert(v == status); return 0; }
int armcpu_spi_mask(int, bool) { assert(false); return 1; }
void native_adreno_gpu_interrupt(uint32_t st) { assert(st == status); }
""", section("volatile uint32_t gGpuIrqReady", "// Diagnostic report strings"),
            section("const NativeAdrenoRingClock kRingClock", "// ---- Stage 2:"),
            section("void gpuInterruptHandler(void *cookie)", "static volatile uint32_t gGpuResetting"), r"""
void irq(uint32_t bits) { status = bits; gpuInterruptHandler(&io); }
int assert_wait_timeout(event_t e, int how, int duration, int scale) {
    assert(e == &gGpuIdleEvent && how == THREAD_UNINT);
    assert(duration == 1000 && scale == NSEC_PER_USEC);
    ++arms;
    if (scenario == Early) irq(done);            // IRQ before wait registration returns.
    if (scenario == Refused) return 0;
    if (scenario == Nested) {                    // Two registrations see the same IRQ.
        scenario = Early;
        kRingClock.idle(nullptr);
        assert(uint32_t(gGpuIdleEvent) == 1);
    }
    if (scenario == Unrelated) irq(2);
    return THREAD_WAITING;
}
int thread_block(int) {
    ++blocks;
    if (scenario == Blocked) irq(done);
    return 0;
}
int main() {
    kRingClock.idle(nullptr);
    gGpuIrqReady = 1;
    preempt = 1;
    kRingClock.idle(nullptr);
    assert(!arms && fallback == 2);
    preempt = 0;
    irq(done);
    assert(!wakes && gGpuIdleEvent == (1ull << 32));
    gGpuIdleEvent = uint64_t(UINT32_MAX) << 32;
    scenario = Early;
    kRingClock.idle(nullptr);
    assert(gGpuIdleEvent == 0 && clears == 1 && wakes == 1 && !blocks);
    scenario = Refused;
    kRingClock.idle(nullptr);
    assert(!blocks && !uint32_t(gGpuIdleEvent));
    scenario = Nested;
    kRingClock.idle(nullptr);
    assert(clears == 3 && wakes == 2 && !blocks && !uint32_t(gGpuIdleEvent));
    scenario = Unrelated;
    kRingClock.idle(nullptr);
    assert(blocks == 1 && wakes == 2);
    scenario = Blocked;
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
