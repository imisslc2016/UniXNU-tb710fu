"""Run the EPSS governor and perfcontrol callbacks with a model of the hardware slots."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


PACKAGE = Path(__file__).resolve().parents[1] / "package"
SOURCE = (PACKAGE / "Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")


def section(start, end):
    i = SOURCE.index(start)
    return SOURCE[i:SOURCE.index(end, i)]


PREAMBLE = r"""
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include "Tb710fuPowerPolicy.h"
struct IOMemoryMap;
struct IOSimpleLock { bool held; };
using IOInterruptState = bool;
using perfcontrol_class_t = int;
enum perfcontrol_event { CONTEXT_SWITCH, IDLE, QUANTUM_EXPIRY, PERFCONTROL_ATTR_UPDATE };
enum { PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY,
       PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_USER_INITIATED, PERFCONTROL_CLASS_UI,
       PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_REALTIME, PERFCONTROL_CLASS_KERNEL };
struct perfcontrol_thread_data {
    perfcontrol_class_t perfctl_class;
    uint64_t thread_id;
    uint64_t scheduling_latency_at_same_basepri;
};
struct perfcontrol_cpu_counters {};
constexpr unsigned kDomains = 4, kCpus = 6, kLutEntries = 40, kRegPerfState = 0x320;
unsigned gCpuDomain[kCpus] = {0, 3, 3, 1, 1, 2};
uint32_t gPeerRise[kDomains], gCurBusyPm[kDomains];
""" + section("int gPowerMode =", "uint64_t gInteractionStart") + r"""
uint64_t gInteractionStart;
""" + section("constexpr unsigned kDomainHwSlots", "// Runtime-populated") + section(
    "struct Window {", "struct LlccCpussState {"
) + section("unsigned gPerfCtlEnabled", "inline uint32_t rd32") + r"""
Window gDomain[kDomains];
Levels gLevels[kDomains];
IOSimpleLock locks[kDomains];
unsigned slots[kDomains][3], writes, attempts;
bool irqEnabled = true;
void (*beforeTry)();
void (*insideWrite)();
bool IOSimpleLockTryLock(IOSimpleLock *lock) {
    ++attempts;
    assert(lock);
    if (beforeTry) { auto f = beforeTry; beforeTry = nullptr; f(); }
    if (lock->held) return false;
    lock->held = true;
    return true;
}
void IOSimpleLockUnlock(IOSimpleLock *lock) { assert(lock->held); lock->held = false; }
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock) {
    const bool saved = irqEnabled;
    irqEnabled = false;
    assert(!lock->held);
    lock->held = true;
    return saved;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState saved) {
    assert(!irqEnabled);
    IOSimpleLockUnlock(lock);
    irqEnabled = saved;
}
void wr32Relaxed(uintptr_t d, unsigned reg, unsigned value) {
    assert(d < kDomains && (!gPerfVoteLock[d] || gPerfVoteLock[d]->held));
    const unsigned slot = (reg - kRegPerfState) / 4;
    assert(slot < kDomainHwSlots[d]);
    slots[d][slot] = value;
    ++writes;
    if (insideWrite) { auto f = insideWrite; insideWrite = nullptr; f(); }
}
void setup(unsigned d) {
    gDomain[d].va = d;
    gDomain[d].dcvsCtrl = 1;
    gLevels[d].count = 9;
    for (unsigned i = 0; i < 9; ++i) {
        // EPSS LUT filtering leaves gaps in the hardware indices.
        gLevels[d].index[i] = 2 * i + 1;
        gLevels[d].khz[i] = (i + 2) * 200000;
    }
    gPerfVoteLock[d] = &locks[d];
    gPerfDomainReady[d] = 1;
    gPerfCapLevel[d] = 8;
    gPerfIdleKnee[d] = 2;
    gPerfInLevel[d] = gPerfUiLevel[d] = 6;
    gPerfWiLevel[d] = 7;
}
void checkVote(unsigned d, unsigned i) {
    assert(!locks[d].held && irqEnabled);
    assert(gCurLevelIdx[d] == i);
    assert(gDomain[d].voted == gLevels[d].index[i]);
    assert(gDomain[d].votedKHz == gLevels[d].khz[i]);
    for (unsigned j = 0; j < kDomainHwSlots[d]; ++j)
        assert(slots[d][j] == gLevels[d].index[i]);
}
""" + section("void setDomainLevel(", "void updateWiActiveEnd(").replace(
    '__asm__ volatile("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);'
) + section("void perfctlCsw(", "void registerPerfControl(")


class CpuFreqTests(unittest.TestCase):
    def run_cpp(self, test):
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "epss.cpp"
            cpp.write_text(PREAMBLE + test, encoding="utf-8")
            exe = cpp.with_suffix(".exe")
            compiler = shlex.split(os.environ.get("CXX", "c++"))
            flags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*compiler, *flags, "-UNDEBUG", "-std=c++17", "-I", str(PACKAGE),
                            str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_unplugged_counters_preserve_64bit_totals(self):
        def provider(file, symbol):
            source = (PACKAGE / file).read_text(encoding="utf-8")
            prefix = 'uint32_t ' if file.endswith(".c") else 'extern "C" void '
            # Exercise the real readers when their independent drivers are present.
            # On the base branch supply simulated peripheral values to the real formatter.
            if prefix + symbol + '(' not in source:
                return {
                    "tb710fu_wifi_idle_counts": (
                        "void tb710fu_wifi_idle_counts(uint32_t *a, uint32_t *b, uint32_t *c) {"
                        " *a=gWifiBurstWaits; *b=gWifiQuietWaits; *c=gWifiDarkWaits; }"),
                    "tb710fu_ssc_idle_counts": (
                        "void tb710fu_ssc_idle_counts(uint32_t *a, uint32_t *b) {"
                        " *a=gSscDarkLong; *b=gSscDarkRetry; }"),
                    "tb710fu_cdc_dark_waits": (
                        "uint32_t tb710fu_cdc_dark_waits() { return gCdcDarkWaits; }"),
                }[symbol]
            start = source.index(prefix + symbol + '(')
            return source[start:source.index("\n}", start) + 2]
        self.run_cpp(r"""
#include <cerrno>
#include <cstdio>
#include <cstring>
struct sysctl_oid {};
struct sysctl_req { const void *newptr; char result[512]; };
int SYSCTL_OUT(sysctl_req *r, const char *str, size_t n) {
    assert(n <= sizeof r->result && n == strlen(str) + 1);
    memcpy(r->result, str, n);
    return 0;
}
uint32_t gDcvsSparseSamples=3, gDcvsDisplayRises=4, gDcvsDarkWaits=5;
uint32_t gWifiBurstWaits=6, gWifiQuietWaits=7, gWifiDarkWaits=8, gSscDarkLong=9, gSscDarkRetry=10;
uint32_t gLitQuietWaits=UINT32_MAX, gShortFrameTails=1, gDarkLongWaits=2, gDarkShortWaits=11;
uint32_t gCdcDarkWaits=UINT32_MAX;
""" + provider("Tb710fuA750/Tb710fuA750Driver.cpp", "tb710fu_a750_idle_counts")
            + "\n" + provider("Tb710fuWifi/Tb710fuWifiDriver.cpp", "tb710fu_wifi_idle_counts")
            + "\n" + provider("Tb710fuSensors/Tb710fuSensors.cpp", "tb710fu_ssc_idle_counts")
            + "\n" + provider("Tb710fuUsbCdc/CdcXnu.c", "tb710fu_cdc_dark_waits") + r"""
auto cdc = tb710fu_cdc_dark_waits;
#define tb710fu_cdc_dark_waits cdc
auto wifi = tb710fu_wifi_idle_counts;
auto sensors = tb710fu_ssc_idle_counts;
#define tb710fu_wifi_idle_counts wifi
#define tb710fu_ssc_idle_counts sensors
""" + section("struct DispatchTotals {", "void registerPerfStatus()") + r"""
int main() {
    gPerfCpu[0].switches = UINT32_MAX;
    gPerfCpu[1].switches = 2;
    gPerfCpu[0].idleFiltered = 12;
    gPerfCpu[5].initiatedRises = 14;
    gPerfCpu[2].quantumRises = 13;
    sysctl_req req{};
    auto read = [&] { return idleStatusControl(nullptr, nullptr, 0, &req); };
    req.newptr = &req;
    assert(read() == EPERM && !*req.result);
    req.newptr = nullptr;
    auto saved = wifi;
    wifi = nullptr;
    assert(read() == ENOTSUP && !*req.result);
    wifi = saved;
    assert(!read());
    assert(!strcmp(req.result, "v=1 csw=4294967297 idle_filtered=12 quantum_up=13 initiated_rises=14 "
        "lit_quiet_waits=4294967295 short_frame_tails=1 cpu_dark_long=2 cpu_dark_short=11 "
        "sparse_samples=3 display_rises=4 gpu_dark=5 burst_waits=6 quiet_waits=7 "
        "wifi_dark=8 ssc_dark_long=9 ssc_dark_retry=10 cdc_dark_waits=4294967295"));
    cdc = nullptr;
    assert(!read() && strstr(req.result, " cdc_dark_waits=-1"));
    sensors = nullptr;
    assert(read() == ENOTSUP);
}
""")

    def test_settled_needs_fresh_hardware_and_both_bandwidth_counters(self):
        self.run_cpp(r"""
constexpr uint64_t ms = 1000000ull, t = 161 * ms, peerMaxAge = 128 * ms;
TbPower::GpuSample gpu{};
TbPower::CpuPeerThermal thermal{};
const TbPower::GpuSample *tb710fu_dcvs_sample() { return &gpu; }
extern "C" bool tb710fu_a750_cpu_peer_ready(uint64_t stamp, uint64_t age) {
    return thermal.ready(stamp, age);
}
unsigned run(int fault, int mode = TbPower::Balanced) {
    const auto &thermalPol = TbPower::thermalPolicy(mode);
    bool sleeping = fault == 1, screenOff = false, darkPanel = false;
    bool fencesIdle = fault != 2, allDomainsQuiet = fault != 3, validBanks = fault != 4;
    int effWarmTemp = 820, cpuTemp = fault == 5 ? 700 : 500;
    struct { bool ready; } gBwmonLlcc{fault != 6}, gBwmonDdr{fault != 7};
    unsigned llccBwMbps = fault == 8 ? 400 : 399, ddrBwMbps = fault == 9 ? 400 : 399;
    unsigned downL3 = 0, downDdr = 0, down[kDomains] = {0, 0, 0, fault == 10};
    bool ready[kDomains] = {true, true, fault != 11, true};
    uint64_t ns = 16 * ms;
    uint64_t dt = ns, lastIdle[kCpus] = {0, 0, 0, 0, 0, 200 * ms};
    auto tb710fu_cpu_idle_mach = [&](int c) {
        return c == 5 && fault == 17 ? 100 * ms : lastIdle[c] + dt;
    };
""" + section("        uint64_t busy[kDomains] = {};", "        const bool hotMemory =") + r"""
    assert(!busy[2]);
    TbPower::CpuQuiet litQuiet{1000 * ms};
    gpu.publish(41 * ms, 231, fault == 12 ? 3 : 2, 520, true);
    thermal.update(fault == 13 ? ms : 33 * ms, true, true, false);
""" + section("        bool settled = !sleeping", "        if (gL3.va &&") + r"""
    if (fault == 14) downL3 = 1;
    if (fault == 15) downDdr = 1;
    if (fault == 16) downDdr = 3;
""" + section("        // Include downshifts", "    }\n}\n}  // namespace") + r"""
    return litQuiet.waitMs(mode, false, true, false);
}
int main() {
    assert(run(0) == 24 && run(0, TbPower::Saver) == 32);
    for (int i = 1; i <= 17; ++i) assert(run(i) == 16 && run(i, TbPower::Saver) == 16);
}
""")

    def run_governor(self, test):
        self.run_cpp(r"""
#include <cerrno>
using event_t = void *;
enum { THREAD_WAITING, THREAD_UNINT, NSEC_PER_MSEC, THREAD_AWAKENED, THREAD_CONTINUE_NULL };
struct sysctl_oid {};
struct sysctl_req { const void *newptr; int old = -1; int error = 0; };
int sysctl_handle_int(sysctl_oid *, int *mode, int, sysctl_req *r) {
    r->old = *mode;
    if (r->newptr) *mode = *static_cast<const int *>(r->newptr);
    return r->error;
}
constexpr uint64_t ms = 1000000ull;
uint64_t stamp = ms, gPolicyChanged, lastTouch;
uint32_t gSleeping;
unsigned wakes, clears, blocks, gLitQuietWaits, gShortFrameTails, gFrameWindows;
unsigned gDarkLongWaits, gDarkShortWaits;
int requestedMode = -1;
bool dark, known = true, injectWi;
uint32_t submitted, done;
TbPower::GpuSample gpu{};
bool delayPublisher;
uint64_t mach_absolute_time() {
    const auto sampled = stamp;
    if (delayPublisher) {
        delayPublisher = false;
        stamp += 7*ms;
        tb710fu_governor_policy_changed();
    }
    return sampled;
}
enum { WORK_INTERVAL_START, WORK_INTERVAL_UPDATE, WORK_INTERVAL_FINISH };
using perfcontrol_state_t = int;
struct Work { uint64_t deadline; int ctl; };
using perfcontrol_work_interval_t = Work *;
using perfcontrol_work_interval_instance_t = Work *;
void nanoseconds_to_absolutetime(uint64_t t, uint64_t *abs) { *abs = t; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
uint64_t tb710fu_touch_last_mach() { return lastTouch; }
const TbPower::GpuSample *tb710fu_dcvs_sample() { return &gpu; }
bool tb710fu_backlight_is_off() { return dark; }
bool native_adreno_fences(uint32_t *sub, uint32_t *ret) {
    *sub = submitted; *ret = done;
    return known;
}
void thread_wakeup(event_t e) { assert(e == &gInteractionStart); ++wakes; }
void IOSleep(unsigned n) { stamp += n * ms; }
void thread_block(int) { ++blocks; }
void clear_wait(int, int) { ++clears; }
int current_thread() { return 1; }
""" + section("int powerModeControl(", "void registerPowerMode()") + section(
            'extern "C" int tb710fu_power_mode(void) {', 'extern "C" void tb710fu_cpu_sleep_prepare('
        ) + section("void updateWiActiveEnd(", "void perfctlCsw(") + r"""
int switchTo(int mode) {
    sysctl_req req{&mode};
    return powerModeControl(nullptr, nullptr, 0, &req);
}
int setAutoTail(int enabled, int error = 0) {
    sysctl_req req{&enabled, -1, error};
    return autoShortTailControl(nullptr, nullptr, 0, &req);
}
int autoTail() {
    sysctl_req req{};
    assert(!autoShortTailControl(nullptr, nullptr, 0, &req));
    return req.old;
}
int assert_wait_timeout(event_t, int, unsigned n, int) {
    if (injectWi) {
        assert(gLitQuietArmed && n == 24);
        stamp += ms;
        Work work{stamp + 19*ms, WORK_INTERVAL_FINISH};
        perfctlWorkIntervalNotify(0, &work);
        perfctlWorkIntervalCtl(0, &work);
        assert(gWiActiveEnd == work.deadline && gLitQuietArmed && wakes == 2);
        work = {stamp + 17*ms, WORK_INTERVAL_START};
        perfctlWorkIntervalCtl(0, &work);
        assert(!gLitQuietArmed && wakes == 3 && !gInteractionStart);
        work = {stamp + 20*ms, WORK_INTERVAL_UPDATE};
        perfctlWorkIntervalCtl(0, &work);
        assert(gWiActiveEnd == work.deadline && wakes == 3);
        injectWi = false;
    } else if (requestedMode >= 0) {
        stamp += ms;
        assert(!switchTo(requestedMode));
        requestedMode = -1;
    } else stamp += n * ms;
    return THREAD_WAITING;
}
""" + section('static void signalGovernor(',
              "void detectCpuDomains()") + r"""
struct Governor {
    uint64_t lastT = stamp, frameAbs = 250*ms, frameEnd = 0, highFpsEnd = 0, interactionAbs = 0;
    uint64_t singleSince = 0, minFrameTail = 0, maxSparseAge = 32*ms;
    int mode = -1;
    uint32_t submits = 0;
    TbPower::SubmitWindow submitWindow{};
    TbPower::FrameStartup startup{};
    TbPower::CpuQuiet litQuiet{};
    bool deepIdle = false, fastPoll = false;
    bool sample() {
        for (;;) {
""" + section("        const bool darkPanel =", "        winNs += ns;") + section(
            "        // Background GPU jobs", "        uint64_t busy[kDomains] = {};"
        ) + r"""
            assert(!sleeping);
            (void)framePolicy;
            (void)fencesIdle;
            fastPoll = framing;
            return framing;
        }
    }
};
""" + test)

    def test_mode_change_during_wait_and_retired_frame_tail(self):
        self.run_governor(r"""
int main() {
    using namespace TbPower;
    assert(switchTo(4) == EINVAL && !switchTo(Balanced) && !wakes);
    Governor g;
    g.deepIdle = true;
    dark = true;
    requestedMode = Saver;
    assert(!g.sample() && g.mode == Saver && g.interactionAbs == 120*ms);
    assert(gDarkLongWaits == 1 && !gDarkShortWaits);
    assert(clears == 1 && !blocks && wakes == 1 && !gInteractionStart);
    dark = false;
    requestedMode = Balanced;
    assert(!g.sample() && g.mode == Balanced && g.interactionAbs == 300*ms);
    assert(clears == 2 && wakes == 2 && !gInteractionStart);
    gWiMaxHoldAbs = 33 * ms;
    g.litQuiet = {1000 * ms};
    injectWi = true;
    assert(g.sample() && clears == 3 && wakes == 3 && !gLitQuietArmed && !injectWi);
    assert(gLitQuietWaits == 1);
    gWiActiveEnd = 0;
    g.litQuiet = {};
    g.fastPoll = false;
    gInteractionStart = 0;
    assert(!setAutoTail(1));
    // Zero load alone is insufficient. Require a fresh sparse sample, a
    // current fence snapshot, completion and 120 ms in Automatic.
    submitted = 1;
    assert(g.sample() && g.minFrameTail == 120*ms);
    done = 1;
    for (int i = 0; i < 19; ++i) {
        gpu.publish(stamp, 422, 0, 620, true, true);
        assert(g.sample());
    }
    known = false;
    assert(g.sample());
    known = true;
    done = 0;
    assert(g.sample());
    done = 1;
    gpu.publish(stamp, 422, 0, 620, true);
    assert(g.sample());
    gpu.publish(stamp, 422, 0, 620, true, true);
    gWiActiveEnd = stamp + 10*ms;
    assert(g.sample() && !gShortFrameTails);
    assert(!g.sample() && gShortFrameTails == 1);
    submitted = done = 2;
    assert(g.sample());
    lastTouch = stamp;
    for (int i = 0; i < 24; ++i) {
        gpu.publish(stamp, 422, 0, 620, true, true);
        assert(g.sample() && gShortFrameTails == 1);
    }
    dark = true;
    assert(!g.sample() && !g.singleSince && !g.frameEnd);
    dark = false;
    lastTouch = 0;
    requestedMode = Performance;
    submitted = done = 3;
    assert(g.sample());
    for (int i = 0; i < 25; ++i) {
        gpu.publish(stamp, 422, 0, 620, true, true);
        assert(g.sample() && gShortFrameTails == 1);
    }
    assert(!switchTo(Saver));
    assert(!setAutoTail(0));
    submitted = done = 4;
    assert(g.sample() && g.minFrameTail == 64*ms);
    for (int i = 0; i < 10; ++i) {
        gpu.publish(stamp, 422, 0, 620, true, true);
        assert(g.sample());
    }
    gpu.publish(stamp, 422, 0, 620, true, true);
    assert(!g.sample() && gShortFrameTails == 2);
    requestedMode = Balanced;
    assert(!setAutoTail(1));
    submitted = done = 5;
    assert(g.sample());
    const auto start = stamp;
    for (int i = 0; i < 16; ++i) {
        gpu.publish(stamp, 422, 0, 620, true, true);
        assert(g.sample());
    }
    stamp += 3*ms; // the next poll adds another 6 ms
    submitted = done = 6;
    assert(g.sample() && gShortFrameTails == 2 && g.singleSince == stamp);
    assert(stamp == start + 105*ms);

    // A delayed publisher from before the last sample must not hide
    // a fresher panel edge that raced registration for a dark wait.
    const auto since = stamp + 2*ms;
    const auto beforeClear = clears, beforeBlock = blocks;
    delayPublisher = true;
    tb710fu_governor_policy_changed();
    assert(gPolicyChanged == since + 5*ms);
    tb710fu_governor_wait(1000, since);
    assert(clears == beforeClear + 1 && blocks == beforeBlock);
    tb710fu_interaction_started(stamp);
    tb710fu_interaction_started(since);
    assert(gInteractionStart == stamp);
}
""")

    def test_automatic_frame_release_switch_and_bursts(self):
        self.run_governor(r"""
int main() {
    using namespace TbPower;
    dark = true;
    assert(autoTail() == 0);
    assert(setAutoTail(-1) == EINVAL && setAutoTail(2) == EINVAL);
    assert(setAutoTail(1, EFAULT) == EFAULT && autoTail() == 0);
    assert(!setAutoTail(1) && autoTail() == 1);
    assert(!setAutoTail(0) && !wakes && !gPolicyChanged && !gInteractionStart);
    dark = false;
    auto sparse = [] { gpu.publish(stamp, 422, 0, 620, true, true); };
    auto submit = [] { done = ++submitted; };
    auto run = [&](int early, unsigned first, unsigned second) {
        assert(!setAutoTail(early));
        const auto count = gShortFrameTails;
        Governor g;
        g.submits = submitted;
        submit();
        assert(g.sample());
        // Replay the three blit patterns. Elapsed times are observation
        // gaps, including the 6 ms fast wait in each production sample.
        for (unsigned gap : {first, second}) {
            const uint64_t next = stamp + gap*ms;
            while (stamp + 12*ms <= next) {
                sparse();
                assert(g.sample());
            }
            stamp = next - 6*ms;
            submit();
            assert(g.sample() && stamp == next && gShortFrameTails == count);
        }
        const auto last = stamp;
        assert(g.frameEnd == last + 250*ms);
        for (int i = 0; i < 19; ++i) {
            sparse();
            assert(g.sample() && gShortFrameTails == count);
        }
        // A quick pair also activates the independent interaction floor.
        const bool release = early && first > 24 && second > 24;
        sparse();
        assert(g.sample() == !release && stamp == last + 120*ms);
        assert(gShortFrameTails == count + release);
        assert(g.frameEnd == (release ? 0 : last + 250*ms));
        if (!early && first > 24 && second > 24) {
            stamp = last + 243*ms;
            sparse();
            assert(g.sample() && stamp == last + 249*ms);
            assert(!g.sample() && gShortFrameTails == count);
        }
    };
    for (int early : {0, 1}) {
        run(early, 100, 12);
        run(early, 56, 56);
        run(early, 12, 100);
        run(early, 110, 106);
        // Between 120 and 250 ms a quiet gap can actually expose the
        // difference. Check the cached state just before the next job.
        for (unsigned gap : {125, 160, 230}) {
            Governor idle;
            idle.submits = submitted;
            submit();
            assert(idle.sample());
            const auto start = stamp;
            const auto count = gShortFrameTails;
            while (stamp + (idle.fastPoll ? 6 : 16)*ms < start + gap*ms) {
                const auto age = stamp - start;
                gpu.publish(stamp, 422, 0, 620, true, age > 34*ms && age <= 150*ms);
                idle.sample();
            }
            assert(bool(gFramingCached) == !early && gShortFrameTails == count + early);
            stamp = start + gap*ms;
            submit();
            assert(idle.sample() && idle.frameEnd == stamp + 250*ms);
        }
    }
    Governor g;
    g.submits = submitted;
    submit();
    assert(g.sample() && g.singleSince == stamp);
    const auto original = g.frameEnd;
    known = false;
    assert(!setAutoTail(0) && g.sample() && !g.singleSince);
    known = true;
    assert(!setAutoTail(1));
    stamp = original - 136*ms;
    sparse();
    assert(g.sample() && g.frameEnd == original && !g.singleSince);
    // Exactly at the configured deadline a natural expiry is not charged
    // as an early release, even with a fresh sparse sample.
    const auto count = gShortFrameTails;
    submit();
    assert(g.sample() && g.singleSince == stamp);
    stamp = g.frameEnd - 6*ms;
    sparse();
    assert(!g.sample() && !g.singleSince && gShortFrameTails == count);
    assert(!wakes && !gPolicyChanged && !gInteractionStart);
}
""")

    def test_x4_isolated_and_interactive_wakes(self):
        self.run_cpp(r"""
int main() {
    setup(2);
    setup(3);
    gQuietIdleAbs = 2000; // microseconds in this model
    gWiMaxHoldAbs = 33000;
    constexpr uint64_t now = 100000;
    perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, 45, 0};
    perfcontrol_thread_data ui{PERFCONTROL_CLASS_UI, 102, 0};
    auto wake = [&](unsigned expected, uint64_t gap = 2000, unsigned id = 5,
                    unsigned previousId = 45, bool handoff = false) {
        const unsigned d = gCpuDomain[id];
        gCurLevelIdx[d] = 0;
        auto &cpu = gPerfCpu[id];
        const uint64_t count = cpu.switches, filtered = cpu.idleFiltered;
        perfctlCsw(IDLE, id, now - gap, 0, &ui, &idle, nullptr, nullptr);
        auto off = handoff ? ui : idle;
        off.thread_id = previousId;
        perfctlCsw(CONTEXT_SWITCH, id, now, 0, &off, &ui, nullptr, nullptr);
        assert(cpu.switches == count + 2);
        assert(gCurLevelIdx[d] == expected);
        assert(cpu.idleFiltered == filtered + (expected == 0 ? 1 : 0));
    };
    wake(0);
    wake(0, 90000);
    wake(2, 1999);
    wake(2, 9000, 1); // A720, not X4
    wake(2, 9000, 5, 99); // missing switch
    wake(2, 9000, 5, 45, true);
    wake(2, 100000); // uninitialized last timestamp
    wake(2, uint64_t(-1)); // timestamp went backwards
    gPowerMode = TbPower::Performance;
    wake(2);
    gPowerMode = TbPower::Saver;
    wake(0);
    gPowerMode = TbPower::Balanced;
    ui.scheduling_latency_at_same_basepri = 1000;
    wake(2);
    ui.scheduling_latency_at_same_basepri = 999;
    wake(0);
    ui.perfctl_class = PERFCONTROL_CLASS_REALTIME; wake(2);
    ui.perfctl_class = PERFCONTROL_CLASS_ABOVEUI; wake(2);
    ui.perfctl_class = PERFCONTROL_CLASS_USER_INITIATED; wake(2);
    assert(gPerfCpu[5].initiatedRises == 1);
    gPowerMode = TbPower::Saver; wake(0);
    gPowerMode = TbPower::Performance; wake(2);
    assert(gPerfCpu[5].initiatedRises == 1);
    gPowerMode = TbPower::Balanced;
    gPerfCapLevel[2] = 1; wake(1, 90000);
    assert(gPerfCpu[5].initiatedRises == 2);
    gPerfCapLevel[2] = 8;
    gCurBusyPm[2] = 40; wake(2);
    gCurBusyPm[2] = 250; wake(6);
    gCurBusyPm[2] = 39;
    gFramingCached = 1; wake(6);
    gFramingCached = 0;
    gInteractionStart = now + 1; wake(2);
    gInteractionStart = now - 32999; wake(2);
    assert(gPerfCpu[5].initiatedRises == 2);
    gInteractionStart = now - 33000; wake(2);
    assert(gPerfCpu[5].initiatedRises == 3);
    gWiActiveEnd = now + 1;
    wake(6);
    ui.perfctl_class = PERFCONTROL_CLASS_UI; wake(7);
    gWiActiveEnd = 0; gScreenOffCached = 1; gCurLevelIdx[2] = 0;
    ui.perfctl_class = PERFCONTROL_CLASS_USER_INITIATED;
    perfctlCsw(IDLE, 5, now - 90000, 0, &ui, &idle, nullptr, nullptr);
    perfctlCsw(CONTEXT_SWITCH, 5, now, 0, &idle, &ui, nullptr, nullptr);
    assert(!gCurLevelIdx[2] && gPerfCpu[5].initiatedRises == 3);
    gScreenOffCached = 0;
    for (int cls : {PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_KERNEL,
                    PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY}) {
        ui.perfctl_class = cls;
        const unsigned prev = attempts;
        perfctlCsw(CONTEXT_SWITCH, 5, now, 0, &idle, &ui, nullptr, nullptr);
        assert(attempts == prev);
    }
}
""")

    def test_quantum_is_a_single_nonblocking_rise(self):
        self.run_cpp(r"""
int main() {
    setup(2);
    gQuietIdleAbs = 2000;
    gSustainedRunAbs = 8000;
    perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, 10, 0};
    perfcontrol_thread_data task{PERFCONTROL_CLASS_UI, 25, 0};
    auto &cpu = gPerfCpu[5];
    uint64_t timeout = 1234;
    auto start = [&] {
        perfctlCsw(IDLE, 5, 1000, 0, &task, &idle, nullptr, &timeout);
        perfctlCsw(CONTEXT_SWITCH, 5, 5000, 0, &idle, &task, nullptr, &timeout);
    };
    auto tick = [&](uint64_t now = 15000) {
        perfctlStateUpdate(QUANTUM_EXPIRY, 5, now, 0, &task, &timeout);
        assert(timeout == 1234);
    };
    tick();
    start();
    assert(cpu.idleFiltered == 1 && !writes);
    perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, 5, 15000, 0, &task, nullptr);
    perfctlStateUpdate(QUANTUM_EXPIRY, kCpus, 15000, 0, &task, nullptr);
    perfctlStateUpdate(QUANTUM_EXPIRY, 5, 15000, 0, nullptr, nullptr);
    tick(4999);
    tick(12999);
    task.thread_id = 26; tick();
    task.thread_id = 25;
    for (int cls : {PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_KERNEL, PERFCONTROL_CLASS_REALTIME,
                    PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_ABOVEUI,
                    PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY}) {
        task.perfctl_class = cls; tick();
    }
    task.perfctl_class = PERFCONTROL_CLASS_UI;
    gPerfDomainReady[2] = 0; tick();
    gPerfDomainReady[2] = 1;
    gPowerMode = TbPower::Saver; tick();
    gPowerMode = TbPower::Balanced;
    gScreenOffCached = 1; tick();
    gScreenOffCached = 0;
    assert(!attempts && !writes && !cpu.evaluated);
    gPerfCapLevel[2] = 4;
    tick(13000);
    checkVote(2, 4);
    gPerfCapLevel[2] = 8;
    tick(25000);
    assert(cpu.quantumRises == 1 && cpu.switches == 2 && cpu.started == 5000);
    assert(writes == 1 && gPerfFastUps[2] == 1);
    task.perfctl_class = PERFCONTROL_CLASS_USER_INITIATED;
    start();
    locks[2].held = true;
    tick();
    locks[2].held = false;
    tick(25000);
    assert(writes == 1 && cpu.quantumRises == 1);
    start();
    tick();
    checkVote(2, 6);
    assert(cpu.quantumRises == 2 && writes == 2);
    perfctlRaise(2, 8);
    start();
    tick();
    checkVote(2, 8);
    assert(cpu.quantumRises == 2 && cpu.switches == 8);
}
""")

    def test_domain_vote_arbitration(self):
        self.run_cpp(r"""
unsigned cur, down;
int main() {
    setup(3);
    setup(2);
    // A governor cap lands just before the scheduler acquires the lock.
    beforeTry = [] { assert(commitDomainVote(3, 1, 3, 3, false, 0, cur, down)); };
    perfctlRaise(3, 7);
    checkVote(3, 3);
    assert(gPerfFastUps[3] == 1 && writes == 6);
    // A competing boost during the first of three EPSS writes must never
    // split a vote. A different domain can still raise its own request.
    insideWrite = [] {
        assert(!irqEnabled && gCurLevelIdx[3] == 3);
        perfctlRaise(3, 8);
        perfctlRaise(2, 7);
    };
    assert(commitDomainVote(3, 5, 8, 3, false, 0, cur, down));
    checkVote(3, 5);
    checkVote(2, 7);
    assert(writes == 10 && gPerfFastUps[3] == 1);
    // A second fast writer cannot interleave either.
    insideWrite = [] { perfctlRaise(3, 8); };
    perfctlRaise(3, 7);
    checkVote(3, 7);
    assert(writes == 13 && gPerfFastUps[3] == 2);
    assert(!commitDomainVote(3, 1, 8, 2, true, 0, cur, down));
    assert(cur == 7 && down == 1);
    assert(commitDomainVote(3, 1, 8, 2, true, 0, cur, down));
    checkVote(3, 5);
    // A cap overrides both smoothing and the peer floor immediately.
    assert(commitDomainVote(3, 8, 1, 12, true, 2000000, cur, down));
    checkVote(3, 1);
    assert(down == 0);
    assert(commitDomainVote(3, 1, 5, 12, false, 1250000, cur, down));
    checkVote(3, 5);
    assert(cur == 1 && gPeerRise[3] == 1);
    gPerfCapLevel[3] = 8;
    beforeTry = [] { gScreenOffCached = 1; };
    perfctlRaise(3, 8);
    checkVote(3, 5);
    gScreenOffCached = 0;
    // No perfcontrol registration or allocation failure.
    gPerfVoteLock[3] = nullptr;
    gPerfDomainReady[3] = 0;
    assert(commitDomainVote(3, 0, 0, 1, false, 0, cur, down));
    perfcontrol_thread_data ui{PERFCONTROL_CLASS_UI, 1, 0};
    perfctlCsw(CONTEXT_SWITCH, 1, 100, 0, nullptr, &ui, nullptr, nullptr);
    checkVote(3, 0);
}
""")


if __name__ == "__main__":
    unittest.main()
