# SPDX-License-Identifier: BSD-2-Clause-Patent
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
#include <string.h>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "Tb710fuPowerPolicy.h"
int gpuTempDeciC = 500;
bool peerThermalReady = true;
int tb710fu_a750_temp_deci_c() { return gpuTempDeciC; }
void (*duringThermalReady)();
extern "C" bool tb710fu_a750_cpu_peer_ready(uint64_t, uint64_t maxAge) {
    if (duringThermalReady) { auto f = duringThermalReady; duringThermalReady = nullptr; f(); }
    return maxAge && peerThermalReady;
}
struct IOMemoryMap;
struct IOLock { bool held; };
IOLock governor{};
IOLock *gLock = &governor;
void IOLockLock(IOLock *m) { assert(!m->held); m->held = true; }
void IOLockUnlock(IOLock *m) { assert(m->held); m->held = false; }
struct IOSimpleLock { bool held; };
using IOInterruptState = bool;
using perfcontrol_class_t = int;
enum perfcontrol_event { QUANTUM_EXPIRY = 1, PERFCONTROL_ATTR_UPDATE = 3, CONTEXT_SWITCH = 10, IDLE = 11 };
enum { PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY,
       PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_USER_INITIATED, PERFCONTROL_CLASS_UI,
       PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_REALTIME, PERFCONTROL_CLASS_KERNEL };
struct perfcontrol_thread_data {
    perfcontrol_class_t perfctl_class;
    uint64_t thread_id = 0;
    uint64_t scheduling_latency_at_same_basepri = 0;
    void *perfctl_state = nullptr;
};
perfcontrol_thread_data *liveThread = nullptr;
bool sameRunningThread(uint64_t id, perfcontrol_class_t cls) {
    return liveThread && liveThread->thread_id == id && liveThread->perfctl_class == cls;
}
struct perfcontrol_cpu_counters {};
""" + section("constexpr unsigned kDomains", "constexpr uint64_t kDomainBase") + section(
    "constexpr unsigned kDomainHwSlots", "// Runtime-populated"
) + section("constexpr uint32_t kRegPerfState", "constexpr uint32_t kXoKHz") + section(
    "int gPowerMode =", "struct sysctl_oid gPowerModeOid"
) + section(
    'extern "C" int tb710fu_power_mode(void) {', 'extern "C" void tb710fu_cpu_sleep_prepare('
) + section(
    "uint32_t gSleepCycle =", "struct sysctl_oid gSleepCpuOid"
) + section(
    "struct Window {", "struct LlccCpussState {"
) + section("unsigned gPerfCtlEnabled", "inline uint32_t rd32") + r"""
unsigned gCpuDomain[kCpus] = {0, 3, 3, 1, 1, 2};
uint32_t gPeerRise[kDomains], gCurBusyPm[kDomains];
Window gDomain[kDomains];
Levels gLevels[kDomains];
IOSimpleLock locks[kDomains];
unsigned slots[kDomains][3], writes, attempts;
bool irqEnabled = true;
bool dark = false;
bool dpActive = false;
extern "C" bool tb710fu_backlight_is_off(void) { return dark; }
extern "C" bool tb710fu_dp_dpu_is_active(void) { return dpActive; }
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
void initPerfLevels(unsigned d);
void setup(unsigned d, bool ready = true) {
    gDomain[d].va = d;
    gDomain[d].dcvsCtrl = 1;
    gLevels[d].count = 9;
    for (unsigned i = 0; i < 9; ++i) {
        // EPSS LUT filtering leaves gaps in the hardware indices.
        gLevels[d].index[i] = 2 * i + 1;
        gLevels[d].khz[i] = (i + 2) * 200000;
    }
    gPerfVoteLock[d] = &locks[d];
    gPerfCapLevel[d] = 8;
    if (ready) {
        initPerfLevels(d);
        gPerfDomainReady[d] = 1;
    }
}
void checkVote(unsigned d, unsigned i) {
    assert(!locks[d].held && irqEnabled);
    assert(gCurLevelIdx[d] == i);
    assert(gDomain[d].voted == gLevels[d].index[i]);
    assert(gDomain[d].votedKHz == gLevels[d].khz[i]);
    for (unsigned j = 0; j < kDomainHwSlots[d]; ++j)
        assert(slots[d][j] == gLevels[d].index[i]);
}
""" + section("unsigned levelForKHz(", "void updateWiActiveEnd(").replace(
    '__asm__ volatile("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);'
) + section("void perfctlCsw(", "void registerPerfControl(")


REPLAY_GOVERNOR = r"""
constexpr uint32_t kRegEnable = 0x0, kRegDomainState = 0x20, kRegDcvsCtrl = 0xb0, kXoKHz = 19200;
""" + section("constexpr unsigned kDdrLevels", "struct BcmInfo {") + section(
    "struct BwmonRegs {", "void initBwmon("
) + r"""
static_assert(kBwmonWindowTicks == 4u * kXoKHz && kBwmonUnitMbps == 16u,
              "bandwidth replay uses 64 KiB counts per 4 ms window");
Window gL3{};
Levels gL3Levels{};
struct { bool ready; unsigned curLevel; } gDdr{true, 0};
unsigned gDdrEnable = 1, gFrameMs = 250, gFramePct = 42, ddrSends = 0;
volatile uint32_t gFrameWindows = 0;
uint32_t gDarkLongWaits = 0, gDarkShortWaits = 0;
uint64_t gGovSampleTime = 0, gGovWindowNs = 0;
int gGovInputDeciC = 0;
uint32_t gGovTaperPm = 0, gGovChanges[kDomains] = {}, gGovMeanMHz[kDomains] = {}, gGovMeanBusy[kDomains] = {};
TbPower::GpuSample gGpuSample{};
const TbPower::GpuSample *tb710fu_dcvs_sample() { return &gGpuSample; }
constexpr uint64_t kMs = 1000000ull;
uint64_t nowNs = 1000 * kMs, overrideWaitNs = 0, touchMach = 0, cpuIdleNs[kCpus] = {};
unsigned cpuBusyPm[kCpus] = {}, lastWaitMs = 0, bwmonZoneMax[2] = {}, bwmonClears[2] = {};
int cpuTempDeciC = 500, cpuHeldTempDeciC = 0;
bool tsensBothBanks = true;
void (*onNsToAbs)() = nullptr;
uint64_t mach_absolute_time() { return nowNs; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
    if (onNsToAbs) { auto f = onNsToAbs; onNsToAbs = nullptr; f(); }
}
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
uint64_t tb710fu_cpu_idle_mach(int c) { return cpuIdleNs[c]; }
uint64_t tb710fu_touch_last_mach() { return touchMach; }
struct CpuTsensHistory {};
int readCpuTsensDeciC(bool *bothBanks = nullptr, CpuTsensHistory * = nullptr, int *heldMax = nullptr) {
    if (bothBanks) *bothBanks = tsensBothBanks;
    if (heldMax) *heldMax = cpuHeldTempDeciC;
    return cpuTempDeciC;
}
extern "C" void tb710fu_governor_policy_changed() { assert(!governor.held && !(sleepCycle() & 1u)); }
extern "C" void tb710fu_governor_wait(unsigned ms, uint64_t, const uint32_t *, const uint32_t *) {
    lastWaitMs = ms;
    const uint64_t step = overrideWaitNs == UINT64_MAX ? 0u :
                          (overrideWaitNs ? overrideWaitNs : static_cast<uint64_t>(ms) * kMs);
    overrideWaitNs = 0;
    nowNs += step;
    for (unsigned c = 0; c < kCpus; ++c) cpuIdleNs[c] += step * (1000u - cpuBusyPm[c]) / 1000u;
}
bool filterTurboForDomain(unsigned) { return false; }
void buildLevels(Window &, Levels &, bool) { assert(false); }
DdrInitStatus (*onDdrInit)() = nullptr;
DdrInitStatus initCpuDdrVoter() {
    return onDdrInit ? onDdrInit() : (gDdr.ready ? DdrInitStatus::Ready : DdrInitStatus::Failed);
}
void setL3Level(unsigned level) {
    assert(governor.held && irqEnabled && level < gL3Levels.count);
    gL3.voted = static_cast<int>(level);
    gL3.votedKHz = gL3Levels.khz[level];
}
bool sendCpuDdrVote(unsigned level) {
    assert(governor.held && irqEnabled && level < kDdrLevels);
    ++ddrSends;
    gDdr.curLevel = level;
    return true;
}
uint32_t rd32(uintptr_t base, uint32_t reg) {
    assert(governor.held && irqEnabled);
    if (base == 0x1000) return bwmonZoneMax[0];
    if (base == 0x2000) return bwmonZoneMax[1];
    assert(reg == kRegEnable);
    return 1u;
}
void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    assert(governor.held && irqEnabled);
    if (base == 0x1000 && reg == kBwmonLlccRegs.clear && (val & 1u)) {
        bwmonZoneMax[0] = 0;
        ++bwmonClears[0];
    } else if (base == 0x2000 && reg == kBwmonDdrRegs.clear && (val & 1u)) {
        bwmonZoneMax[1] = 0;
        ++bwmonClears[1];
    }
}
#define IOLog(...) ((void)0)
""" + section("void clearBwmonPeak(", "inline uint16_t le16p(") + section(
    "void updateWiActiveEnd(", "void perfctlWorkIntervalNotify("
) + section(
    "static inline uint32_t computeCpuThermalTaperPm(", "// Snapshot the existing governor."
) + section(
    'extern "C" void tb710fu_cpu_sleep_prepare(', '// The touch and display workloops'
) + r"""
struct ReplayGovernor {
    unsigned peerEnabled = 1;
    uint64_t gpuQuietMaxAge = 32 * kMs;
    uint64_t lastIdle[kCpus] = {};
    uint64_t lastT = nowNs;
    unsigned cur[kDomains] = {};
    unsigned down[kDomains] = {};
    TbPower::CpuDomainActivity activity[kDomains] = {};
    bool ready[kDomains] = {};
    unsigned deferred = 0;
    bool l3Ready = false;
    unsigned curL3 = 0;
    unsigned downL3 = 0;
    uint64_t frameAbs = 250 * kMs, frameEnd = 0, interactionAbs = 0, highFpsEnd = 0;
    int mode = -1;
    TbPower::SubmitWindow submitWindow{};
    TbPower::FrameStartup startup{};
    TbPower::SubmitStartup submitStartup{};
    uint32_t submitCycle = sleepCycle();
    const TbPower::GpuSample *gpuSample = tb710fu_dcvs_sample();
    const TbPower::LitSubmissions &submissions = gpuSample->submissions;
    uint64_t litCursor = 0;
    uint64_t winNs = 0;
    uint64_t mhzNs[kDomains] = {};
    uint64_t busyNs[kDomains] = {};
    uint32_t changes[kDomains] = {};
    bool fastPoll = false;
    unsigned ddrInitAttempts = 0;
    uint64_t ddrDelayNs = 0;
    TbPower::DdrVoteWindow ddrWindow{};
    TbPower::SustainedLoad load{};
    unsigned deepIdleTicks = 0;
    bool deepIdle = false;
    bool sustained = false;
    uint64_t bwmonElapsedNs = 0;
    uint32_t llccBwMbps = 0;
    uint32_t ddrBwMbps = 0;
    CpuTsensHistory tsensHistory = {};
    ReplayGovernor() {
        gGpuPeerMaxAgeAbs = 128 * kMs;
        for (unsigned c = 0; c < kCpus; ++c) lastIdle[c] = tb710fu_cpu_idle_mach(static_cast<int>(c));
        litCursor = submissions.snapshot();
    }
    void tick() {
        do {
""" + section("        const bool darkPanel =", "    }\n}\n}  // namespace") + r"""
        } while (false);
    }
};
"""


REGISTER_PERFCONTROL = r"""
using perfcontrol_state_t = void *;
using perfcontrol_work_interval_t = void *;
using perfcontrol_work_interval_instance_t = void *;
enum { SCHED_PERFCONTROL_CALLBACKS_VERSION_10 = 10 };
struct sched_perfcontrol_callbacks {
    unsigned version;
    void (*work_interval_notify)(perfcontrol_state_t, perfcontrol_work_interval_t);
    void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *,
                perfcontrol_thread_data *, perfcontrol_cpu_counters *, uint64_t *);
    void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
    void (*work_interval_ctl)(perfcontrol_state_t, perfcontrol_work_interval_instance_t);
    void (*running_timer_expire)(uint64_t, uint32_t, uint32_t, uint64_t *);
};
void perfctlWorkIntervalNotify(perfcontrol_state_t, perfcontrol_work_interval_t) {}
void perfctlWorkIntervalCtl(perfcontrol_state_t, perfcontrol_work_interval_instance_t) {}
void PE_parse_boot_argn(const char *, void *, int) {}
IOSimpleLock *IOSimpleLockAlloc() { static unsigned next = 0; assert(next < kDomains); return &locks[next++]; }
unsigned registeredStateSize = 0;
void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *cbs, unsigned sz) {
    assert(cbs->version == SCHED_PERFCONTROL_CALLBACKS_VERSION_10 && cbs->csw == perfctlCsw &&
           cbs->state_update == perfctlStateUpdate && cbs->running_timer_expire == perfctlRunningTimerExpire);
    assert(cbs->work_interval_notify == perfctlWorkIntervalNotify &&
           cbs->work_interval_ctl == perfctlWorkIntervalCtl);
    registeredStateSize = sz;
}
"""


class CpuFreqTests(unittest.TestCase):
    def run_cpp(self, test, preamble=PREAMBLE):
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "epss.cpp"
            cpp.write_text(preamble + test, encoding="utf-8")
            exe = cpp.with_suffix(".exe")
            compiler = shlex.split(os.environ.get("CXX", "c++"))
            flags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*compiler, *flags, "-UNDEBUG", "-std=c++17", "-I", str(PACKAGE),
                            str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_peer_floor_is_one_sample_not_a_fast_up(self):
        self.run_cpp(r"""
int main() {
    setup(3);
    unsigned cur = 0, down = 0;
    assert(commitDomainVote(3, 1, 8, 12, false, 0, cur, down));
    for (unsigned hold : {2u, 3u, 4u, 12u}) {
        assert(commitDomainVote(3, 1, 8, hold, false, 1400000, cur, down));
        checkVote(3, 5);
        assert(cur == 1 && !down);
        assert(commitDomainVote(3, 1, 8, hold, true, 0, cur, down));
        checkVote(3, 1);
    }
    // A genuine fast raise between two samples still gets the full hold.
    assert(commitDomainVote(3, 1, 8, 4, false, 1400000, cur, down));
    assert(perfctlRaise(3, 7, TbPower::Balanced));
    for (unsigned i = 1; i < 4; ++i) {
        assert(!commitDomainVote(3, 1, 8, 4, true, 0, cur, down));
        assert(cur == 7 && down == i);
        checkVote(3, 7);
    }
    assert(commitDomainVote(3, 1, 8, 4, true, 0, cur, down));
    checkVote(3, 5);
    assert(commitDomainVote(3, 1, 2, 4, true, 1400000, cur, down));
    checkVote(3, 2);
    assert(gPeerRise[3] == 6 && gPerfFastUps[3] == 1);
    // A real foreground request under a higher peer vote must outlive
    // the peer without an extra write or a spurious fast-up count.
    assert(commitDomainVote(3, 2, 8, 4, false, 1800000, cur, down));
    checkVote(3, 7);
    const unsigned before = writes;
    gCurBusyPm[3] = 350;
    perfcontrol_thread_data task{PERFCONTROL_CLASS_USER_INITIATED, 42};
    perfctlCsw(CONTEXT_SWITCH, 1, 123, 0, nullptr, &task, nullptr, nullptr);
    assert(writes == before && gPerfFastUps[3] == 1);
    assert(commitDomainVote(3, 2, 8, 4, false, 0, cur, down));
    checkVote(3, 6);
    assert(cur == 6 && down == 1);
    assert(commitDomainVote(3, 2, 2, 4, false, 0, cur, down));
    checkVote(3, 2);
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
    perfctlRaise(3, 7, TbPower::Balanced);
    checkVote(3, 3);
    assert(gPerfFastUps[3] == 1 && writes == 6);
    // A competing boost during the first of three EPSS writes must never
    // split a vote. A different domain can still raise its own request.
    insideWrite = [] {
        assert(!irqEnabled && gCurLevelIdx[3] == 3);
        perfctlRaise(3, 8, TbPower::Balanced);
        perfctlRaise(2, 7, TbPower::Balanced);
    };
    assert(commitDomainVote(3, 5, 8, 3, false, 0, cur, down));
    checkVote(3, 5);
    checkVote(2, 7);
    assert(writes == 10 && gPerfFastUps[3] == 1);
    // Already satisfied boosts stay off the lock.
    const unsigned before = attempts;
    assert(!perfctlRaise(3, 5, TbPower::Balanced) && attempts == before);
    // A second fast writer cannot interleave either.
    insideWrite = [] {
        assert(gCurLevelIdx[3] == 5 && gDomain[3].voted == gLevels[3].index[5]);
        assert(!perfctlRaise(3, 8, TbPower::Balanced));
    };
    perfctlRaise(3, 7, TbPower::Balanced);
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
    perfctlRaise(3, 8, TbPower::Balanced);
    checkVote(3, 5);
    gScreenOffCached = 0;
    // No perfcontrol registration or allocation failure.
    gPerfVoteLock[3] = nullptr;
    gPerfDomainReady[3] = 0;
    assert(commitDomainVote(3, 0, 0, 1, false, 0, cur, down));
    perfcontrol_thread_data ui{PERFCONTROL_CLASS_UI};
    perfctlCsw(CONTEXT_SWITCH, 1, 100, 0, nullptr, &ui, nullptr, nullptr);
    checkVote(3, 0);
}
""")

    def test_cold_user_dispatch_on_the_high_a720_bin(self):
        self.run_cpp(r"""
int main() {
    using namespace TbPower;
    constexpr unsigned d = 3, cpu = 3;
    gCpuDomain[cpu] = d; // not part of the fallback mapping on all devices
    setup(d, false);
    const unsigned khz[] = {480000, 710400, 1497600, 1651200, 1996800,
                            2112000, 2400000, 2600000, 2800000};
    for (unsigned i = 0; i < 9; ++i) gLevels[d].khz[i] = khz[i];
    initPerfLevels(d);
    gPerfDomainReady[d] = 1;
    gSustainedRunAbs = 8;
    perfcontrol_thread_data user{PERFCONTROL_CLASS_USER_INITIATED, 51};
    perfcontrol_thread_data ui{PERFCONTROL_CLASS_UI, 52};
    unsigned cur = 0, down = 0;
    auto dispatch = [&](perfcontrol_thread_data *t, unsigned cap = 8) {
        commitDomainVote(d, 0, cap, 1, false, 0, cur, down);
        checkVote(d, 0);
        perfctlCsw(CONTEXT_SWITCH, cpu, 10, 0, nullptr, t, nullptr, nullptr);
    };
    dispatch(&user); checkVote(d, 5);
    perfctlStateUpdate(QUANTUM_EXPIRY, cpu, 18, 0, &user, nullptr);
    checkVote(d, 6);
    dispatch(&ui); checkVote(d, 2);
    dispatch(&user, 4); checkVote(d, 4);
    dark = true;
    dispatch(&user); checkVote(d, 0);
    dpActive = true;
    dispatch(&user); checkVote(d, 5);
    perfctlStateUpdate(QUANTUM_EXPIRY, cpu, 18, 0, &user, nullptr);
    checkVote(d, 6);
    dpActive = false;
    dispatch(&user); checkVote(d, 0);
    dark = false;
    for (int mask = 0; mask <= LatencyMask; ++mask) {
        gLatencyPolicy = mask;
        dispatch(&user); checkVote(d, (mask & A720Dispatch) ? 5 : 2);
        gCurBusyPm[d] = 600;
        dispatch(&user); checkVote(d, 6);
        gCurBusyPm[d] = 0;
    }
    gPowerMode = gPerfModeCached = Performance;
    dispatch(&user); checkVote(d, 2);
    gPowerMode = gPerfModeCached = Saver;
    dispatch(&user); checkVote(d, 1);
    // A shorter table cannot let the cold vote exceed the active row.
    setup(d);
    assert(gA720DispatchLevel == gBalancedForeground[d].initiated);
}
""")

    def test_quantum_continues_only_the_current_foreground_run(self):
        self.run_cpp(r"""
int main() {
    using namespace TbPower;
    constexpr unsigned d = 2, cpu = 1;
    constexpr uint64_t ms = 1000000ull;
    gSustainedRunAbs = 8 * ms;
    gCpuDomain[cpu] = d;
    setup(d);
    perfcontrol_thread_data user{PERFCONTROL_CLASS_USER_INITIATED, 51};
    perfcontrol_thread_data ui{PERFCONTROL_CLASS_UI, 55};
    unsigned cur = 0, down = 0;
    auto start = [&](perfcontrol_thread_data *t, int mode = Balanced) {
        gPowerMode = gPerfModeCached = mode;
        gScreenOffCached = 0;
        commitDomainVote(d, 0, 8, 1, false, 0, cur, down);
        perfctlCsw(CONTEXT_SWITCH, cpu, 10*ms, 0, nullptr, t, nullptr, nullptr);
    };
    auto tick = [&](perfcontrol_thread_data *t, unsigned when = 20) {
        perfctlStateUpdate(QUANTUM_EXPIRY, cpu, when*ms, 0, t, nullptr);
    };
    start(&user);
    checkVote(d, 3);
    const auto switches = gPerfCswCount[cpu].value;
    tick(&user, 9); tick(&user, 17); tick(&ui);
    perfctlStateUpdate(CONTEXT_SWITCH, cpu, 20*ms, 0, &user, nullptr);
    perfctlStateUpdate(QUANTUM_EXPIRY, 5, 20*ms, 0, &user, nullptr);
    checkVote(d, 3);
    tick(&user);
    checkVote(d, 6); // 75% dispatch row on sustained user-initiated work
    assert(gPerfCswCount[cpu].value == switches && gPerfCswCount[cpu].quantumRises == 1);
    assert(commitDomainVote(d, 0, 8, 1, false, 0, cur, down));
    tick(&user, 30);
    checkVote(d, 0);
    start(&ui); tick(&ui, 18); checkVote(d, 6);
    start(&ui, Performance); tick(&ui); checkVote(d, 6);
    start(&ui, Saver); tick(&ui); checkVote(d, 2);
    start(&ui); gPerfCapLevel[d] = 4; tick(&ui); checkVote(d, 4);
    start(&user); gSleepCycle += 2; tick(&user); checkVote(d, 3);
    start(&user); gPowerMode = Saver; tick(&user); checkVote(d, 3);
    start(&user); gScreenOffCached = 1; tick(&user); checkVote(d, 3);
    start(&user); dark = true; tick(&user); checkVote(d, 3);
    start(&user); checkVote(d, 0);
    dark = false;
    start(&user); perfctlCsw(IDLE, cpu, 11*ms, 0, &user, nullptr, nullptr, nullptr);
    tick(&user); checkVote(d, 3);
    start(&user); locks[d].held = true;
    const auto before = attempts;
    tick(&user); locks[d].held = false; tick(&user, 30);
    assert(attempts == before + 1); checkVote(d, 3);
    for (int cls : {PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_BACKGROUND,
                    PERFCONTROL_CLASS_UTILITY, PERFCONTROL_CLASS_IDLE}) {
        perfcontrol_thread_data other{cls, 51};
        start(&other); tick(&other); checkVote(d, 0);
    }
    assert(gPerfCswCount[cpu].quantumRises == 4);
}
""")

    def test_governor_publishes_the_first_capped_vote(self):
        self.run_cpp(r"""
constexpr unsigned kRegEnable = 0, kRegDomainState = 0x20, kRegDcvsCtrl = 0xb0, kXoKHz = 19200;
uint32_t rd32(uintptr_t, unsigned reg) { assert(reg == kRegEnable); return 1; }
bool filterTurboForDomain(unsigned) { return false; }
void buildLevels(Window &, Levels &, bool) { assert(false); }
unsigned cur[kDomains], down[kDomains], changes[kDomains], deferred;
uint64_t mhzNs[kDomains], busyNs[kDomains];
bool ready[kDomains];
TbPower::CpuDomainActivity activity[kDomains];
TbPower::SubmitStartup submitStartup{};
uint32_t submitCycle;
bool resetFrames;
unsigned delta = 1;
uint64_t t = 100;
bool sample(uint32_t cycle, unsigned thermalTaperPm, bool screenOff) {
    constexpr int mode = TbPower::Balanced, cpuTemp = 660;
    const auto &framePolicy = TbPower::policies[mode];
    constexpr bool fastPoll = false, framing = false, highFps = false, peerReady = false;
    constexpr bool touchBoost = false, allCpuIdle = false, quantumPeakReady = false;
    const bool woke = cycle != submitCycle;
    unsigned gFrameWindows = 0;
    constexpr unsigned ns = 1000, gFramePct = 42;
    const uint32_t kHotCapKHz[kDomains] = {0, 0, 0, 900000};
    uint64_t maxPBusy = 0, busy[kDomains] = {0, 0, 0, 1000};
    do {
""" + section("        unsigned newlyReady = 0;", "        // A BWMON peak") + r"""
        assert(!newlyReady && maxPBusy == 1000);
        IOLockUnlock(gLock);
        return true;
    } while (false);
    return false;
}
int main() {
    setup(3, false);
    gDomain[3].usableRows = gLevels[3].count;
    gDomain[3].voted = -1;
    insideWrite = [] { assert(!gPerfDomainReady[3] && gPerfCapLevel[3] == 2); };
    assert(sample(0, 1000, false));
    assert(!gSubmitStart);
    checkVote(3, 2);  // 800 MHz, no transient maximum
    assert(writes == 3 && gPerfDomainReady[3] && !governor.held);
    assert(gPerfLevels[3][TbPower::Balanced].initiated == 4);
    assert(gPerfLevels[3][TbPower::Saver].initiated == 3);
    assert(gPerfLevels[3][TbPower::Performance].initiated == 6);
    assert(sample(0, 0, false));
    assert(gSubmitStart == t);
    checkVote(3, 8);
    assert(sample(0, 0, true));
    assert(!gSubmitStart);
    checkVote(3, 3);  // 1000 MHz, under the 1152 MHz screen-off cap
    gSleepCycle = 2;
    assert(!sample(0, 0, false) && !governor.held);
    assert(writes == 9);
    checkVote(3, 3);
    assert(sample(2, 0, false) && !gSubmitStart);
    resetFrames = true;
    assert(sample(2, 0, false) && !gSubmitStart);
    resetFrames = false;
    assert(sample(2, 0, false) && gSubmitStart == t);
}
""")

    def test_live_mode_across_wait_registration_and_dispatch(self):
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
uint64_t stamp = ms;
unsigned idleWakes, activeWakes, blocks, clears, timeout;
void (*duringEnqueue)();
void (*beforePublish)();
uint64_t mach_absolute_time() { return stamp; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
void thread_wakeup(event_t e) {
    if (e == &gInteractionStart) ++idleWakes;
    else { assert(e == &gPolicyChanged); ++activeWakes; }
}
int current_thread() { return 1; }
void thread_block(int) { ++blocks; stamp += timeout * ms; }
void clear_wait(int, int) { ++clears; }
int assert_wait_timeout(event_t e, int, unsigned n, int) {
    assert(e == (n > 6 ? &gInteractionStart : &gPolicyChanged));
    timeout = n;
    if (duringEnqueue) { auto f = duringEnqueue; duringEnqueue = nullptr; f(); }
    return THREAD_WAITING;
}
""" + section("static void signalGovernor(", "void detectCpuDomains()") + section(
    "int powerModeControl(", "void registerPowerMode()"
) + r"""
int switchTo(int mode, int error = 0) {
    sysctl_req req{&mode, -1, error};
    return powerModeControl(nullptr, nullptr, 0, &req);
}
struct Governor {
    bool deepIdle = true, fastPoll = false;
    uint32_t submitCycle = sleepCycle();
    uint32_t gDarkLongWaits = 0, gDarkShortWaits = 0;
    int mode = -1;
    uint64_t lastT = stamp, highFpsEnd = 1, frameEnd = 1, interactionAbs = 0;
    TbPower::SubmitWindow submitWindow{};
    void sample() {
        do {
""" + section("        const bool darkPanel =", "            __atomic_store_n(&gPerfModeCached,") + r"""
            if (beforePublish) { auto f = beforePublish; beforePublish = nullptr; f(); }
""" + section("            __atomic_store_n(&gPerfModeCached,", "        uint64_t ns = 0;") + r"""
        } while (false);
    }
};
int main() {
    using namespace TbPower;
    setup(2);
    Governor cpu;
    dark = true;
    sysctl_req read{};
    assert(!powerModeControl(nullptr, nullptr, 0, &read) && read.old == Balanced);
    assert(tb710fu_balanced_idle_guard());
    assert(switchTo(3) == EINVAL && switchTo(Saver, EIO) == EIO);
    assert(!switchTo(Balanced) && !idleWakes && !activeWakes);
    // Switch during a one-second dark wait. The same tick must use the
    // new policy, including the live domain's frequency table.
    duringEnqueue = [] { stamp += ms; assert(!switchTo(Saver)); };
    cpu.sample();
    assert(timeout == 1000 && !blocks && clears == 1);
    assert(cpu.mode == Saver && cpu.interactionAbs == policies[Saver].interactionMs * ms);
    assert(!tb710fu_balanced_idle_guard());
    assert(!cpu.frameEnd && !cpu.highFpsEnd && gPerfLevels[2][gPerfModeCached].initiated == 3);
    assert(idleWakes == 1 && activeWakes == 1 && !gInteractionStart);
    // A second worker registering after the wake observes the same edge.
    tb710fu_governor_wait(32, stamp - ms);
    assert(clears == 2 && !blocks);
    dark = false;
    cpu.fastPoll = true;
    duringEnqueue = [] { stamp += ms; assert(!switchTo(Performance)); };
    cpu.sample();
    assert(cpu.mode == Performance && gPerfLevels[2][gPerfModeCached].initiated == 6);
    assert(timeout == 6 && clears == 3 && activeWakes == 2 && !gInteractionStart);
    // A fast vote based on the old Performance table loses to a mode change.
    gTouchActiveCached = 1;
    beforeTry = [] { stamp += ms; assert(!switchTo(Balanced)); };
    perfcontrol_thread_data task{PERFCONTROL_CLASS_USER_INITIATED};
    perfctlCsw(CONTEXT_SWITCH, 5, stamp, 0, nullptr, &task, nullptr, nullptr);
    assert(!beforeTry && !writes);
    cpu.fastPoll = false;
    cpu.sample();
    assert(cpu.mode == Balanced && gPerfLevels[2][gPerfModeCached].initiated == 4 && clears == 4);
    assert(tb710fu_balanced_idle_guard());
    perfctlCsw(CONTEXT_SWITCH, 5, stamp, 0, nullptr, &task, nullptr, nullptr);
    checkVote(2, 6);
    // A same-clock-tick change cannot disappear. Ordinary touch events
    // still interrupt idle waits only, and delayed hints cannot rewind time.
    tb710fu_governor_wait(24, stamp);
    assert(clears == 5);
    stamp += 2 * ms;
    tb710fu_interaction_started(stamp);
    tb710fu_interaction_started(stamp - ms);
    assert(gInteractionStart == stamp && activeWakes == 3 && idleWakes == 4);
    tb710fu_governor_wait(24, stamp - ms);
    assert(clears == 6 && !blocks);
    tb710fu_governor_wait(6, stamp - ms);
    assert(blocks == 1);
    // Preempt a Saver -> Performance update just before the governor
    // publishes the new mode. Another writer switches back to Saver.
    assert(!switchTo(Saver));
    cpu.sample();
    assert(cpu.mode == Saver);
    unsigned cur = 4, down = 0;
    assert(commitDomainVote(2, 0, 8, 1, false, 0, cur, down));
    duringEnqueue = [] { stamp += ms; assert(!switchTo(Performance)); };
    beforePublish = [] {
        stamp += ms;
        assert(!switchTo(Saver));
        assert(gPerfModeCached == Saver && tb710fu_power_mode() == Saver);
        perfcontrol_thread_data user{PERFCONTROL_CLASS_USER_INITIATED};
        perfctlCsw(CONTEXT_SWITCH, 5, stamp, 0, nullptr, &user, nullptr, nullptr);
        checkVote(2, 3);  // Saver 1 GHz, never Performance 1.6 GHz
    };
    cpu.sample();
    assert(!beforePublish && cpu.mode == Performance && tb710fu_power_mode() == Saver);
    // The stale governor publication cannot raise until the next sample.
    assert(commitDomainVote(2, 0, 8, 1, false, 0, cur, down));
    perfctlCsw(CONTEXT_SWITCH, 5, stamp, 0, nullptr, &task, nullptr, nullptr);
    checkVote(2, 0);
    cpu.sample();
    assert(cpu.mode == Saver);
    perfctlCsw(CONTEXT_SWITCH, 5, stamp, 0, nullptr, &task, nullptr, nullptr);
    checkVote(2, 3);
    sysctl_req options{};
    constexpr int defaults = A720Dispatch | BrightIdleStreak;
    assert(!latencyPolicyControl(nullptr, nullptr, 0, &options) && options.old == defaults);
    const auto wakes = activeWakes;
    for (int mask : {-1, 8, 15}) {
        options.newptr = &mask;
        assert(latencyPolicyControl(nullptr, nullptr, 0, &options) == EINVAL);
    }
    int value = LatencyMask;
    options.newptr = &value;
    options.error = EIO;
    assert(latencyPolicyControl(nullptr, nullptr, 0, &options) == EIO);
    assert(activeWakes == wakes && tb710fu_latency_policy() == defaults);
    stamp += ms;
    options.error = 0;
    assert(!latencyPolicyControl(nullptr, nullptr, 0, &options));
    assert(!latencyPolicyControl(nullptr, nullptr, 0, &options));
    assert(activeWakes == wakes + 1 && tb710fu_latency_policy() == LatencyMask);
    assert(tb710fu_power_mode() == Saver);
}
""")

    def test_sleep_drains_raises_and_invalidates_old_samples(self):
        self.run_cpp(r"""
Window gL3{};
Levels gL3Levels{};
struct { bool ready; unsigned curLevel; } gDdr{true, 5};
unsigned resumes;
void setL3Level(unsigned level) {
    assert(governor.held && irqEnabled && (sleepCycle() & 1u));
    gL3.voted = level;
}
bool sendCpuDdrVote(unsigned level) {
    assert(governor.held && irqEnabled && (sleepCycle() & 1u));
    gDdr.curLevel = level;
    return true;
}
uint64_t mach_absolute_time() { return 10; }
TbPower::GpuSample gGpuSample{};
const TbPower::GpuSample *tb710fu_dcvs_sample() { return &gGpuSample; }
extern "C" void tb710fu_governor_policy_changed() {
    assert(!governor.held && !(sleepCycle() & 1u));
    ++resumes;
}
""" + section('extern "C" void tb710fu_cpu_sleep_prepare(', '// The touch and display workloops') + r"""
unsigned cur, down;
int main() {
    setup(3);
    setup(2);
    gL3.va = 1;
    gL3.voted = 4;
    gL3Levels.count = 6;
    assert(perfctlRaise(3, 6, TbPower::Balanced));
    assert(perfctlRaise(2, 7, TbPower::Balanced));
    const uint32_t old = sleepCycle();
    assert(lockAwakeSample(old));
    IOLockUnlock(gLock);
    // Attempt a boost on another, not-yet-parked domain during the first
    // PM write. Duplicate notifications must not overwrite the saved votes.
    insideWrite = [] {
        assert(governor.held && !irqEnabled && !perfctlRaise(3, 8, TbPower::Balanced));
    };
    tb710fu_cpu_sleep_prepare();
    assert(!insideWrite && gL3.voted == 0 && gDdr.curLevel == 0);
    const auto parked = sleepCycle();
    const auto count = writes;
    tb710fu_cpu_sleep_prepare();
    assert(writes == count && sleepCycle() == parked);
    assert(!lockAwakeSample(old) && !lockAwakeSample(parked) && !governor.held);
    assert(!perfctlRaise(3, 8, TbPower::Balanced) && !gPerfCapLevel[2] && !gPerfCapLevel[3]);
    checkVote(3, 0);
    checkVote(2, 0);
    tb710fu_cpu_sleep_resume();
    tb710fu_cpu_sleep_resume();
    assert(resumes == 1 && gL3.voted == 4 && gDdr.curLevel == 5);
    assert(!lockAwakeSample(old) && !lockAwakeSample(parked));
    assert(!perfctlRaise(3, 8, TbPower::Balanced)); // no new cap yet
    assert(lockAwakeSample(sleepCycle()));
    assert(commitDomainVote(3, 1, 4, 3, false, 0, cur, down));
    IOLockUnlock(gLock);
    assert(perfctlRaise(3, 8, TbPower::Balanced));
    checkVote(3, 4);
    // A scheduler request stalled before acquiring its lock cannot cross
    // a complete sleep/resume cycle even after a new cap was installed.
    beforeTry = [] {
        tb710fu_cpu_sleep_prepare();
        tb710fu_cpu_sleep_resume();
        assert(lockAwakeSample(sleepCycle()));
        assert(commitDomainVote(3, 2, 8, 1, false, 0, cur, down));
        IOLockUnlock(gLock);
    };
    assert(commitDomainVote(3, 1, 8, 1, false, 0, cur, down));
    assert(!perfctlRaise(3, 8, TbPower::Balanced) && !beforeTry);
    checkVote(3, 2);
    assert(perfctlRaise(3, 8, TbPower::Balanced));
    checkVote(3, 8);
}
""")

    def test_ddr_time_peak_caps_and_retry(self):
        self.run_cpp(r"""
using namespace TbPower;
constexpr unsigned kDdrLevels = 10;
struct { unsigned curLevel; } gDdr{9};
unsigned sends;
bool failed;
bool sendCpuDdrVote(unsigned level) {
    ++sends;
    assert(level < kDdrLevels && level != gDdr.curLevel);
    if (!failed) gDdr.curLevel = level;
    return !failed;
}
DdrVoteWindow ddrWindow{};
unsigned sample(unsigned wantDdr, uint64_t dtMs, bool fastPoll = false,
                int mode = Balanced, bool screenOff = false, uint32_t cycle = 0,
                unsigned thermalTaperPm = 0, bool hotGaming = false) {
    const uint64_t ns = dtMs * 1000000ull;
""" + section("                unsigned capDdr =", "            }\n            IOLockUnlock(gLock);") + r"""
    return gDdr.curLevel;
}
int main() {
    for (unsigned ms : {1u, 6u, 16u, 24u, 32u, 37u}) {
        for (bool fast : {true, false}) {
            ddrWindow = {};
            sends = 0;
            gDdr.curLevel = 9;
            const unsigned budget = fast ? 192 : 64;
            for (unsigned t = ms; t < budget; t += ms) assert(sample(0, ms, fast) == 9);
            assert(!sends && sample(0, ms, fast) == 0 && sends == 1);
            assert(sample(9, 1, fast) == 9 && sends == 2);
        }
    }
    // A short final lull must not erase the peak which preceded it.
    assert(sample(3, 24) == 9 && sample(6, 24) == 9 && sample(0, 24) == 6);
    assert(sample(0, 32) == 6);
    failed = true;
    assert(sample(0, 32) == 6);
    failed = false;
    assert(sample(2, 1) == 2);
    assert(sample(9, 1) == 9);
    assert(sample(7, 60) == 9 && sample(1, 600, false, Balanced, false, 2) == 9);
    assert(sample(1, 63, false, Balanced, false, 2) == 9);
    assert(sample(0, 1, false, Balanced, false, 2) == 1);
    assert(sample(9, 6, true) == 9);
    assert(sample(9, 6, true, Balanced, false, 0, 875) == 8);
    assert(sample(9, 6, true, Performance, false, 0, 875, true) == 9);
    assert(sample(9, 1, true, Saver) == 6);
    assert(sample(5, 63, false, Saver) == 6);
    assert(sample(0, 5, false, Balanced) == 6);
    assert(sample(0, 64, false, Balanced) == 0);
    assert(sample(9, 1, false, Saver, true) == 2);
    assert(sample(0, 1, false, Saver, true) == 0);
    assert(sample(9, 250, false, Balanced, true) == 2);
    assert(sample(0, 180) == 2); // interrupted dark wait
    assert(sample(0, 63) == 2);
    failed = true;
    const unsigned before = sends;
    assert(sample(0, 1) == 2 && sample(0, 1) == 2);
    for (unsigned i = 0; i < 63; ++i) assert(sample(0, 1) == 2);
    assert(sends == before + 2);
    failed = false;
    assert(sample(0, 1) == 0 && sends == before + 3);
    assert(sample(9, 1) == 9);
    failed = true;
    assert(sample(0, 64) == 9 && sample(0, 1) == 9);
    failed = false;
    assert(sample(9, 1, false, Balanced, false, 0, 875) == 8);
}
""")

    def test_queued_foreground_dispatch(self):
        self.run_cpp(REGISTER_PERFCONTROL + r"""
#include <limits>
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns * 192ull / 10000ull; }
""" + section("void registerPerfControl(", "void setL3Level(") + r"""
int main() {
    using namespace TbPower;
    constexpr uint64_t minWait = 38400ull;    // 2 ms at 19.2 MHz
    constexpr uint64_t maxWait = 19200000ull; // 1 s at 19.2 MHz
    for (unsigned d = 0; d < kDomains; ++d) setup(d);
    // Use the sparse A720-high table where the existing cold vote differs.
    const unsigned khz[] = {480000, 710400, 1497600, 1651200, 1996800,
                            2112000, 2400000, 2600000, 2800000};
    for (unsigned i = 0; i < 9; ++i) gLevels[3].khz[i] = khz[i];
    initPerfLevels(3);
    constexpr unsigned cpu = 1;
    constexpr uint64_t stamp = maxWait * 2;
    auto dispatch = [&](unsigned d, int cls, uint64_t wait, unsigned expected,
                        int mode = Balanced, perfcontrol_event event = CONTEXT_SWITCH,
                        uint64_t tid = 91, uint64_t now = stamp) {
        unsigned cur = 0, down = 0;
        gCpuDomain[cpu] = d;
        gPowerMode = mode;
        gPerfModeCached = static_cast<uint32_t>(mode);
        commitDomainVote(d, 0, 8, 1, false, 0, cur, down);
        checkVote(d, 0);
        perfcontrol_thread_data task{cls, tid, wait};
        perfctlCsw(event, cpu, now, 0, nullptr, &task, nullptr, nullptr);
        checkVote(d, expected);
    };

    constexpr int ui = PERFCONTROL_CLASS_UI, user = PERFCONTROL_CLASS_USER_INITIATED;
    dispatch(2, ui, minWait, 3); // thresholds not initialized
    registerPerfControl();
    assert(gPerfCtlRegistered);
    for (uint64_t w : {0ull, minWait - 1, maxWait + 1, std::numeric_limits<uint64_t>::max()}) {
        dispatch(2, ui, w, 3);
        assert(gPerfCswCount[cpu].started == stamp);
    }
    for (uint64_t w : {minWait, maxWait}) {
        dispatch(2, ui, w, 6);
        assert(!gPerfCswCount[cpu].started);
    }
    dispatch(2, ui, minWait, 6, Balanced, CONTEXT_SWITCH, 91, minWait);
    dispatch(2, ui, minWait + 1, 3, Balanced, CONTEXT_SWITCH, 91, minWait);

    for (int cls : {ui, user}) {
        dispatch(0, cls, minWait, 2);
        for (unsigned d : {1u, 2u, 3u}) {
            dispatch(d, cls, minWait, 6);
            dispatch(d, cls, minWait, 6, Performance);
        }
        dispatch(2, cls, minWait, 2, Saver);
        dispatch(2, cls, minWait, 3, Balanced, CONTEXT_SWITCH, 0);
        for (auto event : {IDLE, QUANTUM_EXPIRY}) dispatch(2, cls, minWait, 3, Balanced, event);
    }
    dispatch(3, ui, 0, 2);
    dispatch(3, user, 0, 5);
    for (int cls : {PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_REALTIME})
        dispatch(2, cls, minWait, 3);
    for (int cls : {PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_IDLE,
                    PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY})
        dispatch(2, cls, minWait, 0);

    // The writer can still tighten a cap, go dark, change mode or sleep.
    beforeTry = [] { gPerfCapLevel[2] = 4; };
    dispatch(2, ui, minWait, 4); assert(!beforeTry);
    beforeTry = [] { dark = true; };
    dispatch(2, ui, minWait, 0); assert(!beforeTry);
    dark = false;
    beforeTry = [] { gPowerMode = Saver; };
    dispatch(2, user, minWait, 0); assert(!beforeTry);
    beforeTry = [] { gSleepCycle += 2; };
    dispatch(2, user, minWait, 0); assert(!beforeTry);
    gScreenOffCached = 1;
    dispatch(2, ui, minWait, 0);
}
""")

    def test_sleep_cycle_rebasing_clears_stale_history_and_preserves_post_wake_work(self):
        self.run_cpp(REPLAY_GOVERNOR + r"""
int main() {
    using namespace TbPower;
    gWiMaxHoldAbs = 33 * kMs;
    gSubmitDurationAbs = SubmitStartup::durationNs;
    for (unsigned d = 1; d < kDomains; ++d) {
        setup(d, false);
        gDomain[d].usableRows = gLevels[d].count;
        gDomain[d].voted = -1;
    }
    gL3.va = 0x3000;
    gL3.usableRows = gL3Levels.count = 6;
    gL3.voted = -1;
    for (unsigned i = 0; i < 6; ++i) {
        gL3Levels.index[i] = static_cast<uint8_t>(i);
        gL3Levels.khz[i] = (i + 1u) * 300000u;
    }
    gBwmonLlcc.base = 0x1000;
    gBwmonLlcc.ready = true;
    gBwmonDdr.base = 0x2000;
    gBwmonDdr.ready = true;

    ReplayGovernor gov;
    for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 900;
    for (int i = 0; i < 7; ++i) {
        bwmonZoneMax[0] = bwmonZoneMax[1] = 500;
        gGpuSample.submissions.record(true);
        touchMach = nowNs;
        updateWiActiveEnd(nowNs + 30 * kMs);
        gov.tick();
    }
    assert(gov.cur[1] == 8 && gov.cur[2] == 8 && gov.cur[3] == 8);
    assert(gov.load.peerReady() && gov.sustained && gov.fastPoll);
    assert(gov.activity[2].quietTicks == 0 && gov.activity[3].quietTicks == 0);
    assert(gov.frameEnd > nowNs && gov.highFpsEnd > nowNs);
    assert(gov.llccBwMbps == 8000 && gov.ddrBwMbps == 8000);
    assert(gSubmitStart != 0 && gWiActiveEnd > nowNs);
    assert(gFramingCached == 1 && gTouchActiveCached == 1);
    assert(gCurBusyPm[2] == 900 && gCurBusyPm[3] == 900);
    assert(gL3.voted == 5 && gDdr.curLevel == 9);

    // Pre-sleep stale traffic, touch and unconsumed submit before suspend.
    bwmonZoneMax[0] = bwmonZoneMax[1] = 400;
    touchMach = nowNs;
    gGpuSample.submissions.record(true);
    nowNs += 2 * kMs;
    tb710fu_cpu_sleep_prepare();
    assert(sleepCycle() == 1 && !gWiActiveEnd && !gSubmitStart);
    assert(!gFramingCached && !gTouchActiveCached && !gCurBusyPm[2] && !gCurBusyPm[3]);
    assert(gL3.voted == 0 && gDdr.curLevel == 0);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);
    updateWiActiveEnd(nowNs + 20 * kMs);
    assert(!gWiActiveEnd);

    // Advance clock without idle time across sleep (stale idle delta hazard).
    nowNs += 10 * kMs;
    tb710fu_cpu_sleep_resume();
    assert(sleepCycle() == 2 && gL3.voted == 5 && gDdr.curLevel == 9);

    // Quiet lit wake: rebase clears stale history, immediately republishes live caps,
    // keeps votes parked at 0, and arms one bounded 6 ms remeasure.
    for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 0;
    const unsigned writesBefore = writes;
    const unsigned llccClears = bwmonClears[0], ddrClears = bwmonClears[1];
    const unsigned llccSamples = gBwmonLlcc.samples, ddrSamples = gBwmonDdr.samples;
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 2 && gov.fastPoll);
    assert(writes == writesBefore);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);
    assert(gPerfCapLevel[1] == 8 && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    assert(!gov.cur[1] && !gov.cur[2] && !gov.cur[3]);
    assert(!gov.down[1] && !gov.down[2] && !gov.down[3]);
    assert(gov.activity[1].quietTicks == cpuQuietFastTicks);
    assert(gov.activity[2].quietTicks == cpuQuietFastTicks);
    assert(gov.activity[3].quietTicks == cpuQuietFastTicks);
    assert(!gov.frameEnd && !gov.highFpsEnd && !gov.sustained);
    assert(!gov.load.anyPTicks && !gov.load.peerReady());
    assert(!gov.bwmonElapsedNs && !gov.llccBwMbps && !gov.ddrBwMbps);
    assert(bwmonClears[0] == llccClears + 1 && bwmonClears[1] == ddrClears + 1);
    assert(gBwmonLlcc.samples == llccSamples && gBwmonDdr.samples == ddrSamples);
    assert(!gBwmonLlcc.lastMbps && !gBwmonDdr.lastMbps);
    assert(gov.curL3 == 5 && !gov.downL3 && gL3.voted == 5 && gDdr.curLevel == 9);

    // First post-wake sample measures clean 6 ms window and does not boost unprompted.
    gov.tick();
    assert(lastWaitMs == 6);
    assert(!gCurBusyPm[0] && !gCurBusyPm[1] && !gCurBusyPm[2] && !gCurBusyPm[3]);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);
    assert(gPerfCapLevel[1] == 8 && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    assert(!gFramingCached && !gTouchActiveCached && !gSubmitStart);
    assert(!gov.sustained && !gov.llccBwMbps && !gov.ddrBwMbps && !gov.fastPoll);
    gov.tick();
    assert(lastWaitMs == policies[Balanced].idleCpuMs);

    // Dark wake immediately restores dark caps/L3/DDR without 250 ms deferral,
    // and uses neither 6 ms lit remeasure nor stale deepIdle 1000 ms wait.
    gov.deepIdle = true;
    gov.deepIdleTicks = kDeepIdleTicks;
    tb710fu_cpu_sleep_prepare();
    nowNs += 10 * kMs;
    dark = true;
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 4 && !gov.fastPoll && !gov.deepIdle && !gov.deepIdleTicks);
    assert(gPerfCapLevel[1] == 3 && gPerfCapLevel[2] == 3 && gPerfCapLevel[3] == 3);
    assert(gL3.voted == 0 && gov.curL3 == 0 && gDdr.curLevel == 0);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);
    gov.tick();
    assert(lastWaitMs == 250);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);
    dark = false;

    // Hot lit wake immediately unblocks fast CPU raises under the live thermal cap.
    gLevels[3].khz[8] = 3000000;
    cpuTempDeciC = 920;
    tb710fu_cpu_sleep_prepare();
    nowNs += 5 * kMs;
    tb710fu_cpu_sleep_resume();
    assert(!perfctlRaise(3, 8, Balanced));
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 6 && gov.fastPoll && gGovTaperPm == 1000);
    assert(gPerfCapLevel[3] == 7);
    assert(perfctlRaise(3, 8, Balanced));
    checkVote(3, 7);
    gLevels[3].khz[8] = 2000000;
    cpuTempDeciC = 500;

    // Fresh lit submit arriving between A750 resume and CPU resume (after a dark
    // generation bump) is preserved immediately on the wake pass.
    tb710fu_cpu_sleep_prepare();
    gGpuSample.submissions.record(false);
    nowNs += 5 * kMs;
    gGpuSample.submissions.record(true);
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 8 && gov.fastPoll && !gSubmitStart);
    assert(gov.frameEnd > nowNs && gFramingCached == 1 && gPerfCapLevel[3] == 8);
    assert(gL3.voted == 1 && gDdr.curLevel == 1);
    gGpuSample.submissions.record(true);
    gov.tick();
    assert(lastWaitMs == 6 && gov.frameEnd > nowNs && gFramingCached == 1 && gSubmitStart == nowNs);

    // Fresh lit submit arriving between A750 resume and CPU resume (same generation)
    // is preserved immediately without losing it to resume snapshotting.
    tb710fu_cpu_sleep_prepare();
    nowNs += 5 * kMs;
    gGpuSample.submissions.record(true);
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 10 && gov.fastPoll && !gSubmitStart);
    assert(gov.frameEnd > nowNs && gFramingCached == 1);
    gov.tick();
    assert(lastWaitMs == 6 && gov.frameEnd > nowNs && gFramingCached == 1);

    // Fresh touch arriving just before CPU resume is preserved immediately.
    tb710fu_cpu_sleep_prepare();
    nowNs += 5 * kMs;
    touchMach = nowNs;
    nowNs += 1 * kMs;
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 12 && gov.fastPoll && gTouchActiveCached == 1 && gFramingCached == 1);
    checkVote(1, 0);
    checkVote(2, 6);
    checkVote(3, 5);
    assert(gL3.voted == 3 && gDdr.curLevel == 6);
    gov.tick();
    assert(lastWaitMs == 6 && gTouchActiveCached == 1 && gFramingCached == 1);
    checkVote(2, 6);
    checkVote(3, 5);

    // Fresh post-wake work interval arriving between resume and wake pass is preserved.
    touchMach = 0;
    tb710fu_cpu_sleep_prepare();
    nowNs += 5 * kMs;
    tb710fu_cpu_sleep_resume();
    nowNs += 1 * kMs;
    updateWiActiveEnd(nowNs + 20 * kMs);
    assert(gWiActiveEnd == nowNs + 20 * kMs);
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 14 && gov.fastPoll && gWiActiveEnd != 0 && gFramingCached == 1);
    gov.tick();
    assert(lastWaitMs == 6 && gFramingCached == 1);

    // Sleep re-entry racing before lockAwakeSample aborts without advancing submitCycle.
    const unsigned clearsBefore = bwmonClears[0];
    tb710fu_cpu_sleep_prepare();
    nowNs += 5 * kMs;
    tb710fu_cpu_sleep_resume();
    gPowerMode = Saver;
    onNsToAbs = [] { tb710fu_cpu_sleep_prepare(); };
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(!onNsToAbs && !governor.held && gov.submitCycle == 14 && bwmonClears[0] == clearsBefore);
    gPowerMode = Balanced;
    nowNs += 5 * kMs;
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(gov.submitCycle == 18 && gov.fastPoll && bwmonClears[0] == clearsBefore + 1);
    assert(gPerfCapLevel[1] == 8 && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);

    // An immediate wake without a clock delta must still unblock the caps.
    tb710fu_cpu_sleep_prepare();
    tb710fu_cpu_sleep_resume();
    assert(!gPerfCapLevel[2]);
    overrideWaitNs = UINT64_MAX;
    gov.tick();
    assert(gov.submitCycle == 20 && gov.fastPoll && gPerfCapLevel[2] == 8);
    assert(!gCurBusyPm[2]);

    // Input invalidates old samples before CPU park. A new HID edge can
    // share an absolute tick with the park and still request the wake floor.
    tb710fu_cpu_sleep_prepare();
    touchMach = nowNs;
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = UINT64_MAX;
    gov.tick();
    assert(gov.submitCycle == 22 && gTouchActiveCached && gFramingCached);
    checkVote(2, 6);

    // DP active with internal panel off stays interactive: full caps, lit wait,
    // and foreground dispatch rises. Disabling DP restores dark limits; full
    // system sleep still parks and blocks raises even while DP stays active.
    touchMach = 0;
    dark = true;
    dpActive = true;
    for (int i = 0; i < 6; ++i) {
        overrideWaitNs = 64 * kMs;
        gov.tick();
    }
    assert(!gScreenOffCached && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    assert(lastWaitMs == policies[Balanced].idleCpuMs);
    checkVote(2, 0); checkVote(3, 0);
    perfcontrol_thread_data fg{PERFCONTROL_CLASS_USER_INITIATED, 99};
    perfctlCsw(CONTEXT_SWITCH, 5, nowNs, 0, nullptr, &fg, nullptr, nullptr);
    checkVote(2, 3);
    for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 800;
    gov.tick();
    assert(!gScreenOffCached && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    checkVote(2, 8); checkVote(3, 8);
    assert(gL3.voted == 5 && gDdr.curLevel == 9);
    tb710fu_cpu_sleep_prepare();
    assert((sleepCycle() & 1u) && gL3.voted == 0 && gDdr.curLevel == 0);
    checkVote(2, 0); checkVote(3, 0);
    perfctlCsw(CONTEXT_SWITCH, 5, nowNs, 0, nullptr, &fg, nullptr, nullptr);
    checkVote(2, 0);
    assert(!perfctlRaise(2, 6, Balanced));
    gov.tick();
    assert((sleepCycle() & 1u) && !gPerfCapLevel[2] && gL3.voted == 0 && gDdr.curLevel == 0);
    nowNs += 5 * kMs;
    tb710fu_cpu_sleep_resume();
    overrideWaitNs = 1 * kMs;
    gov.tick();
    assert(!(sleepCycle() & 1u) && !gScreenOffCached && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    perfctlCsw(CONTEXT_SWITCH, 5, nowNs, 0, nullptr, &fg, nullptr, nullptr);
    checkVote(2, 3);
    dpActive = false;
    perfctlCsw(CONTEXT_SWITCH, 1, nowNs, 0, nullptr, &fg, nullptr, nullptr);
    checkVote(3, 0);
    gov.tick();
    assert(gScreenOffCached && gPerfCapLevel[2] == 3 && gPerfCapLevel[3] == 3);
    checkVote(2, 3); checkVote(3, 3);
    assert(gL3.voted == 1 && gDdr.curLevel == 2 && lastWaitMs == 250);
    dark = false;
}
""")

    def test_sparse_frame_tail_early_release(self):
        self.run_cpp(REPLAY_GOVERNOR + r"""
int main() {
    using namespace TbPower;
    gWiMaxHoldAbs = 33 * kMs;
    gSubmitDurationAbs = SubmitStartup::durationNs;
    for (unsigned d = 1; d < kDomains; ++d) {
        setup(d, false);
        gDomain[d].usableRows = gLevels[d].count;
        gDomain[d].voted = -1;
    }
    gL3.va = 0x3000;
    gL3.usableRows = gL3Levels.count = 6;
    gL3.voted = -1;
    for (unsigned i = 0; i < 6; ++i) {
        gL3Levels.index[i] = static_cast<uint8_t>(i);
        gL3Levels.khz[i] = (i + 1u) * 300000u;
    }
    gBwmonLlcc.base = 0x1000;
    gBwmonLlcc.ready = true;
    gBwmonDdr.base = 0x2000;
    gBwmonDdr.ready = true;

    ReplayGovernor gov;
    auto step = [&](unsigned ms) {
        overrideWaitNs = ms * kMs;
        gov.tick();
    };
    auto post = [&](unsigned ms) {
        gGpuSample.submissions.record(true);
        step(ms);
    };
    auto start = [&](int mode) {
        touchMach = gWiActiveEnd = 0;
        gPowerMode = mode;
        gGpuSample.publish(0, 0, 0, 0, false);
        step(500);
        assert(!gFramingCached && !gov.submitWindow.count && !gov.fastPoll);
        post(10);
    };
    auto quiet = [&] { gGpuSample.publish(nowNs, 231, 0, 500, true, true); };
    for (int mode : {Balanced, Performance}) {
        start(mode);
        assert(gov.frameEnd == nowNs + 250 * kMs && gFramingCached);
        assert(gov.submitWindow.count == 1 && gov.submitWindow.ageNs[0] == 0);
        step(50);
        assert(lastWaitMs == (mode == Performance ? 6u : policies[mode].idleCpuMs));
        quiet();
        step(29);
        assert(gov.frameEnd > nowNs && gFramingCached && gov.fastPoll == (mode == Performance));
        step(1);
        assert(gov.submitWindow.count == 1 && gov.submitWindow.ageNs[0] == 80 * kMs);
        assert(!gov.frameEnd && !gFramingCached && !gov.fastPoll);
        gov.tick();
        assert(lastWaitMs == policies[mode].idleCpuMs);
    }
    // Keep the four-in-250 ms detector alive across an early release.
    start(Balanced);
    step(60); quiet(); step(20);
    assert(!gov.frameEnd && gov.submitWindow.count == 1);
    post(20);
    assert(gov.submitWindow.count == 2 && gov.submitWindow.ageNs[1] == 100 * kMs);
    step(60); quiet(); step(20);
    assert(gov.submitWindow.count == 2 && gFramingCached);
    post(10);
    assert(gov.submitWindow.count == 3);
    post(30);
    assert(gov.highFpsEnd == nowNs + policies[Balanced].interactionMs * kMs && !gov.submitWindow.count);
    post(10); step(60); quiet(); step(20);
    assert(gov.highFpsEnd > nowNs && gov.submitWindow.count == 1 && gFramingCached);

    start(Balanced);
    step(50); quiet(); step(33); // stale
    assert(gFramingCached);
    gGpuSample.publish(nowNs, 231, 0, 500, true, false);
    step(6);
    assert(gFramingCached);
    gGpuSample.publish(nowNs, 231, 0, 500, false, true);
    step(6);
    assert(gFramingCached);
    quiet();
    assert(gGpuSample.quiet(nowNs, gov.gpuQuietMaxAge, gov.litCursor));
    gGpuSample.submissions.record(true);
    assert(!gGpuSample.quiet(nowNs, gov.gpuQuietMaxAge, gov.litCursor));
    step(6);
    assert(gFramingCached);

    for (unsigned c : {0u, 1u, 3u, 5u}) {
        start(Balanced);
        step(60); quiet();
        cpuBusyPm[c] = 40;
        step(20);
        assert(gFramingCached && gCurBusyPm[gCpuDomain[c]] == 40);
        cpuBusyPm[c] = 39;
        step(10);
        assert(!gFramingCached && gCurBusyPm[gCpuDomain[c]] == 39);
        cpuBusyPm[c] = 0;
    }
    start(Balanced);
    touchMach = nowNs;
    step(60); quiet(); step(20);
    assert(gTouchActiveCached && gFramingCached);
    start(Balanced);
    step(60); quiet();
    updateWiActiveEnd(nowNs + 25 * kMs);
    step(20);
    assert(gWiActiveEnd > nowNs && gFramingCached);
    step(10);
    assert(gWiActiveEnd && gWiActiveEnd <= nowNs && !gFramingCached);

    start(Performance);
    for (int i = 0; i < 10; ++i) {
        quiet(); post(33);
        assert(gov.frameEnd > nowNs && gFramingCached);
    }
    start(Saver);
    step(60); quiet(); step(20);
    assert(gov.frameEnd > nowNs && gFramingCached);
    gFrameMs = 300;
    gov.frameAbs = 300 * kMs;
    start(Balanced);
    step(60); quiet(); step(20);
    assert(gov.frameEnd > nowNs && gFramingCached);
    step(500);
    gFrameMs = gov.frameAbs = 0;
    start(Balanced);
    assert(gov.frameEnd <= nowNs && !gFramingCached);
}
""")


    def test_preempted_foreground_continuation(self):
        self.run_cpp(REGISTER_PERFCONTROL + r"""
#include <limits>
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns * 24ull / 1000ull; }
""" + section("void registerPerfControl(", "void setL3Level(") + r"""
int main() {
    using namespace TbPower;
    constexpr uint64_t ms = 24000ull, minRun = 2 * ms, maxGap = 2 * ms;
    constexpr uint64_t maxRun = 1000 * ms, baseT = 2000 * ms;
    constexpr int ui = PERFCONTROL_CLASS_UI, user = PERFCONTROL_CLASS_USER_INITIATED;
    for (unsigned d = 0; d < kDomains; ++d) setup(d);
    const unsigned khz[] = {480000, 710400, 1497600, 1651200, 1996800,
                            2112000, 2400000, 2600000, 2800000};
    for (unsigned i = 0; i < 9; ++i) gLevels[3].khz[i] = khz[i];
    initPerfLevels(3);
    auto resetD = [&](unsigned d, unsigned cap = 8) {
        unsigned c = 0, dn = 0; commitDomainVote(d, 0, cap, 1, false, 0, c, dn); checkVote(d, 0);
    };
    auto setMode = [&](int m) { gPowerMode = m; gPerfModeCached = static_cast<uint32_t>(m); };
    auto magicOf = [](const uint64_t b[8]) { uint32_t m = 0; memcpy(&m, b, sizeof m); return m; };
    uint64_t buf[8] = {};
    perfcontrol_thread_data other{PERFCONTROL_CLASS_NONUI, 999};
    auto prep = [&](unsigned sd, unsigned dd, int m = Balanced) {
        setMode(m); gScreenOffCached = 0; dark = false; gCurBusyPm[sd] = gCurBusyPm[dd] = 0;
        resetD(sd); if (dd != sd) resetD(dd); memset(buf, 0, sizeof buf);
    };
    auto csw = [&](perfcontrol_event ev, unsigned cpu, uint64_t ts,
                   perfcontrol_thread_data *off, perfcontrol_thread_data *on) {
        perfctlCsw(ev, cpu, ts, 0, off, on, nullptr, nullptr);
    };
    // Unregistered thresholds must never save or raise.
    prep(1, 2);
    {
        perfcontrol_thread_data t{ui, 71, 0, buf};
        csw(CONTEXT_SWITCH, 3, baseT, nullptr, &t);
        csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &t, &other); assert(!magicOf(buf));
        csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t); checkVote(2, 3);
    }
    registerPerfControl();
    assert(gPerfCtlRegistered && registeredStateSize == sizeof(PerfThreadState) &&
           registeredStateSize > 0 && registeredStateSize <= 64u);
    struct Case {
        unsigned src, dst, exp;
        uint64_t run, gap, tid;
        int mode;
        perfcontrol_event offEv, onEv;
        bool checkStarted;
    };
    const Case cases[] = {
        {3, 5, 6, 3 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {1, 5, 6, 4 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {5, 1, 6, 5 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {5, 5, 6, 3 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 6, 3 * ms, 1 * ms, 71, Performance, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 2, 3 * ms, 1 * ms, 71, Saver, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 0, 2, 3 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 3, 3 * ms, 1 * ms, 0, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 3, 3 * ms, 1 * ms, 71, Balanced, IDLE, CONTEXT_SWITCH, false},
        {3, 5, 3, 3 * ms, 1 * ms, 71, Balanced, CONTEXT_SWITCH, QUANTUM_EXPIRY, false},
    };
    const Case bounds[] = {
        {3, 5, 3, minRun - 1, 0, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, true},
        {3, 5, 6, minRun, 0, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 6, maxRun, maxGap, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 3, maxRun + 1, 0, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 6, 3 * ms, maxGap, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, false},
        {3, 5, 3, 3 * ms, maxGap + 1, 71, Balanced, CONTEXT_SWITCH, CONTEXT_SWITCH, true},
    };
    auto runCase = [&](int cls, const Case &c) {
        const unsigned sd = gCpuDomain[c.src], dd = gCpuDomain[c.dst];
        prep(sd, dd, c.mode);
        perfcontrol_thread_data t{cls, c.tid, 0, buf};
        csw(CONTEXT_SWITCH, c.src, baseT, nullptr, &t);
        csw(c.offEv, c.src, baseT + c.run, &t, &other);
        if (dd == sd) resetD(dd);
        csw(c.onEv, c.dst, baseT + c.run + c.gap, nullptr, &t);
        checkVote(dd, c.exp);
        if (c.exp == 6 || c.exp == 2) assert(!magicOf(buf));
        if (c.checkStarted) assert(gPerfCswCount[c.dst].started == baseT + c.run + c.gap);
    };
    for (int cls : {ui, user})
        for (const auto &c : cases) {
            runCase(cls, c);
            if (c.src == 3 && c.dst == 5 && c.exp == 6 && c.mode == Balanced)
                assert(!gPerfCswCount[5].started);
        }
    for (const auto &c : bounds) runCase(ui, c);
    // One-shot consumption: second dispatch cannot reuse the consumed token.
    runCase(ui, cases[0]); resetD(2);
    { perfcontrol_thread_data t{ui, 71, 0, buf}; csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t); }
    checkVote(2, 3);
    // Pre-quantum (5 ms) keeps continuation armed; post-quantum (8 ms) clears it.
    for (unsigned qMs : {5u, 8u}) {
        prep(1, 2); perfcontrol_thread_data t{user, 72, 0, buf};
        const uint64_t offT = baseT + (qMs == 5u ? 5 : 9) * ms;
        csw(CONTEXT_SWITCH, 3, baseT, nullptr, &t);
        perfctlStateUpdate(QUANTUM_EXPIRY, 3, baseT + qMs * ms, 0, &t, nullptr);
        checkVote(1, qMs == 5u ? 3u : 6u);
        csw(CONTEXT_SWITCH, 3, offT, &t, &other);
        assert(qMs == 5u ? magicOf(buf) == kPerfStateMagic : !magicOf(buf));
        csw(CONTEXT_SWITCH, 5, offT + ms, nullptr, &t);
        checkVote(2, qMs == 5u ? 6u : 3u);
    }
    // Null state, self-switch, aliased buffer, IDLE oncore, and garbage buffer.
    prep(1, 2);
    {
        perfcontrol_thread_data noSt{ui, 73, 0, nullptr};
        csw(CONTEXT_SWITCH, 3, baseT, nullptr, &noSt);
        csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &noSt, &other);
        csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &noSt); checkVote(2, 3);
        perfcontrol_thread_data s{ui, 74, 0, buf}, al{PERFCONTROL_CLASS_NONUI, 79, 0, buf};
        perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, 1};
        for (perfcontrol_thread_data *on : {&s, &al, &idleT}) {
            prep(1, 2); csw(CONTEXT_SWITCH, 3, baseT, nullptr, &s);
            if (on == &s) resetD(1);
            csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &s, on); assert(!magicOf(buf));
            if (on == &s) checkVote(1, 3);
            else { csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &s); checkVote(2, 3); }
        }
        resetD(2); uint64_t garbage[8]; memset(garbage, 0xff, sizeof garbage);
        perfcontrol_thread_data gt{ui, 75, 0, garbage};
        csw(CONTEXT_SWITCH, 5, baseT, nullptr, &gt); checkVote(2, 3);
        assert(magicOf(garbage) == std::numeric_limits<uint32_t>::max());
    }
    // Crafted states with mismatched id/time/cycle/mode/class are rejected and consumed.
    const uint32_t cyc = sleepCycle();
    struct BadState { PerfThreadState st; int cls; };
    const BadState bad[] = {
        {{kPerfStateMagic, cyc, 77, baseT + 4 * ms, Balanced, ui}, ui},
        {{kPerfStateMagic, cyc, 76, 0, Balanced, ui}, ui},
        {{kPerfStateMagic, cyc, 76, baseT + 6 * ms, Balanced, ui}, ui},
        {{kPerfStateMagic, cyc + 1, 76, baseT + 4 * ms, Balanced, ui}, ui},
        {{kPerfStateMagic, cyc + 2, 76, baseT + 4 * ms, Balanced, ui}, ui},
        {{kPerfStateMagic, cyc, 76, baseT + 4 * ms, Performance, ui}, ui},
        {{kPerfStateMagic, cyc, 76, baseT + 4 * ms, Balanced, user}, ui},
        {{kPerfStateMagic, cyc, 76, baseT + 4 * ms, Balanced, ui}, user},
    };
    for (const auto &b : bad) {
        resetD(2); memcpy(buf, &b.st, sizeof b.st);
        perfcontrol_thread_data task{b.cls, 76, 0, buf};
        csw(CONTEXT_SWITCH, 5, baseT + 5 * ms, nullptr, &task);
        checkVote(2, 3); assert(!magicOf(buf));
    }
    // Switch-out invalidation, resume limits, lock contention, satisfied pressure, ineligible classes.
    perfcontrol_thread_data t{ui, 80, 0, buf};
    for (int k = 0; k < 4; ++k) {
        prep(1, 2); t.perfctl_class = ui; csw(CONTEXT_SWITCH, 3, baseT, nullptr, &t);
        if (k == 0) gSleepCycle += 2; else if (k == 1) gPowerMode = Saver;
        else if (k == 2) t.perfctl_class = user; else dark = true;
        csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &t, &other); assert(!magicOf(buf));
    }
    t.perfctl_class = ui;
    auto armSaved = [&]() {
        prep(1, 2); csw(CONTEXT_SWITCH, 3, baseT, nullptr, &t);
        csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &t, &other);
        assert(magicOf(buf) == kPerfStateMagic);
    };
    armSaved(); gSleepCycle += 2;
    csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t); checkVote(2, 3); assert(!magicOf(buf));
    armSaved(); beforeTry = [] { gPerfCapLevel[2] = 4; };
    csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t);
    checkVote(2, 4); assert(!beforeTry && !magicOf(buf));
    for (bool useDark : {true, false}) {
        armSaved(); if (useDark) dark = true; else gScreenOffCached = 1;
        csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t);
        checkVote(2, 0); assert(!magicOf(buf));
        if (useDark) dark = false; else gScreenOffCached = 0;
        csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t); checkVote(2, 3);
    }
    armSaved(); locks[2].held = true; const unsigned a0 = attempts;
    csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t); locks[2].held = false;
    assert(attempts == a0 + 1 && !magicOf(buf)); checkVote(2, 0);
    armSaved(); unsigned cur = 0, dn = 0; commitDomainVote(2, 6, 8, 1, false, 0, cur, dn);
    const unsigned w0 = writes, a1 = attempts; gCurBusyPm[2] = 400;
    csw(CONTEXT_SWITCH, 5, baseT + 4 * ms, nullptr, &t);
    assert(writes == w0 && attempts == a1 && !magicOf(buf)); gCurBusyPm[2] = 0;
    for (int cls : {PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY,
                    PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_REALTIME}) {
        prep(1, 2); perfcontrol_thread_data o{cls, 81, 0, buf};
        csw(CONTEXT_SWITCH, 3, baseT, nullptr, &o);
        csw(CONTEXT_SWITCH, 3, baseT + 3 * ms, &o, &other); assert(!magicOf(buf));
    }
}
""")

    def test_dispatch_floor_keeps_one_sample_without_extra_hold(self):
        self.run_cpp(REPLAY_GOVERNOR + r"""
int main() {
    using namespace TbPower;
    for (unsigned d = 1; d < kDomains; ++d) {
        setup(d, false);
        gDomain[d].usableRows = gLevels[d].count;
        gDomain[d].voted = -1;
    }
    ReplayGovernor gov;
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, 1}, bgT{PERFCONTROL_CLASS_BACKGROUND, 2};
    perfcontrol_thread_data nonUiT{PERFCONTROL_CLASS_NONUI, 3}, noTidT{PERFCONTROL_CLASS_UI, 0};
    perfcontrol_thread_data uiT{PERFCONTROL_CLASS_UI, 41}, userT{PERFCONTROL_CLASS_USER_INITIATED, 42};
    auto csw = [&](perfcontrol_event ev, unsigned cpu, perfcontrol_thread_data *on) {
        perfctlCsw(ev, cpu, nowNs, 0, nullptr, on, nullptr, nullptr);
    };
    auto arm = [&](int m, unsigned busy, unsigned ticks = 2, bool clear = true) {
        if (clear) for (unsigned c = 0; c < kCpus; ++c) csw(IDLE, c, &idleT);
        dark = false; cpuTempDeciC = 500; touchMach = gWiActiveEnd = 0;
        gGpuSample.publish(0, 0, 0, 0, false); gPowerMode = m;
        for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 800;
        gov.tick();
        for (unsigned d = 1; d < kDomains; ++d) gov.activity[d].quietTicks = cpuQuietFastTicks;
        for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = busy;
        for (unsigned k = 0; k < ticks; ++k) gov.tick();
    };
    auto noRaise = [&](unsigned d, unsigned cpu, perfcontrol_thread_data *t) {
        const unsigned a0 = attempts, w0 = writes, f0 = gPerfFastUps[d];
        csw(CONTEXT_SWITCH, cpu, t);
        assert(attempts == a0 && writes == w0 && gPerfFastUps[d] == f0);
    };
    // Balanced & Performance, domains 2/3, UI & USER_INITIATED at 0 and 38 pm.
    for (int m : {Balanced, Performance}) {
        for (unsigned busy : {0u, 38u}) {
            for (unsigned d : {2u, 3u}) {
                const unsigned cpu = d == 2u ? 5u : 1u;
                for (auto *t : {&uiT, &userT}) {
                    const unsigned exp = m == Performance ? 2u :
                        (d == 3u && t == &userT ? gA720DispatchLevel : 3u);
                    arm(m, busy);
                    assert(gov.cur[d] == 8 && gov.down[d] == 2 && !gov.fastPoll);
                    noRaise(d, cpu, t);
                    gov.tick(); checkVote(d, exp);
                    assert(gov.cur[d] == 0 && gDomain[d].demand == 0 && !gov.down[d] && !gPeerRise[d]);
                    gov.tick(); checkVote(d, 0);
                }
            }
        }
    }
    // 349 pm keeps dispatch floor for one sample; 350 pm suppresses it.
    arm(Balanced, 349); noRaise(3, 1, &userT);
    gov.tick(); checkVote(3, 6);
    assert(gov.cur[3] == 3 && gDomain[3].demand == 3 && !gov.down[3] && !gPeerRise[3]);
    gov.tick(); checkVote(3, 3);
    arm(Balanced, 350, 3); assert(gov.down[3] == 3 && gov.fastPoll);
    noRaise(3, 1, &userT); gov.tick(); checkVote(3, 3);
    assert(gov.cur[3] == 3 && gDomain[3].demand == 3 && !gov.down[3]);
    // Cap always wins and dispatchFloor clamps to prev without exceeding cap.
    arm(Balanced, 38); noRaise(3, 1, &userT);
    unsigned cur = 8, dn = 0;
    assert(commitDomainVote(3, 0, 2, 1, false, 0, cur, dn, true));
    checkVote(3, 0); assert(cur == 0 && !dn && gDomain[3].demand == 0);
    assert(commitDomainVote(3, 8, 2, 1, false, 0, cur, dn, true));
    checkVote(3, 2); assert(cur == 2 && gDomain[3].demand == 2);
    assert(commitDomainVote(3, 4, 4, 1, false, 0, cur, dn, true));
    assert(!commitDomainVote(3, 0, 4, 1, false, 0, cur, dn, true));
    checkVote(3, 4); assert(cur == 0 && gDomain[3].demand == 0);
    assert(commitDomainVote(3, 0, 4, 1, false, 0, cur, dn, true));
    checkVote(3, 0);
    // Suppressed: Saver, thermal (taper > 0 with cap unchanged), screen-off.
    arm(Saver, 38); noRaise(2, 5, &uiT); noRaise(3, 1, &userT);
    gov.tick(); checkVote(2, 0); checkVote(3, 0);
    arm(Balanced, 38); noRaise(2, 5, &uiT); noRaise(3, 1, &userT);
    cpuTempDeciC = 860; gov.tick();
    assert(gGovTaperPm == 250 && gPerfCapLevel[2] == 8 && gPerfCapLevel[3] == 8);
    checkVote(2, 0); checkVote(3, 0);
    arm(Balanced, 38); noRaise(3, 1, &userT);
    dark = true; gov.tick(); assert(gScreenOffCached); checkVote(3, 0);
    arm(Balanced, 38); noRaise(3, 1, &userT);
    dark = true; dpActive = true; gov.tick(); assert(!gScreenOffCached); checkVote(3, gA720DispatchLevel);
    dpActive = false;
    // The panel or power mode can change while an earlier domain is
    // committing. Cover live dispatches on both sides of that transition.
    for (bool late : {false, true}) {
        for (bool blank : {false, true}) {
            arm(Balanced, 0);
            if (!late) noRaise(3, 1, &userT);
            static bool turnOff, dispatch;
            turnOff = blank; dispatch = late;
            insideWrite = [] {
                if (turnOff) dark = true;
                else gPowerMode = Saver;
                if (dispatch) {
                    perfcontrol_thread_data t{PERFCONTROL_CLASS_USER_INITIATED, 42};
                    perfctlCsw(CONTEXT_SWITCH, 1, nowNs, 0, nullptr, &t, nullptr, nullptr);
                }
            };
            gov.tick(); assert(!insideWrite); checkVote(3, 0);
        }
    }
    // Suppressed: wrong mode, idle/other CSW, cold d1, background, no TID.
    arm(Balanced, 38); noRaise(2, 5, &uiT); noRaise(3, 1, &userT);
    gPowerMode = Performance; gov.tick();
    assert(gPerfModeCached == Performance); checkVote(2, 0); checkVote(3, 0);
    arm(Balanced, 38); noRaise(2, 5, &uiT); noRaise(3, 1, &userT);
    csw(IDLE, 5, &idleT); csw(CONTEXT_SWITCH, 1, &nonUiT);
    gov.tick(); checkVote(2, 0); checkVote(3, 0);
    arm(Balanced, 38, 1); assert(gov.cur[1] == 8 && gov.down[1] == 1);
    noRaise(1, 3, &uiT); gov.tick(); checkVote(1, 0);
    arm(Balanced, 38); noRaise(2, 5, &bgT); noRaise(3, 1, &noTidT);
    gov.tick(); checkVote(2, 0); checkVote(3, 0);
    // Suppressed: wrong cycle and stale dispatch after suspend.
    arm(Balanced, 38); noRaise(3, 1, &userT);
    gSleepCycle += 2; cur = 8; dn = 0;
    assert(commitDomainVote(3, 0, 8, 1, false, 0, cur, dn, true));
    checkVote(3, 0);
    tb710fu_cpu_sleep_prepare(); nowNs += 5 * kMs; tb710fu_cpu_sleep_resume();
    gov.tick(); assert(gov.submitCycle == sleepCycle());
    arm(Balanced, 38); noRaise(3, 1, &userT);
    tb710fu_cpu_sleep_prepare(); nowNs += 5 * kMs; tb710fu_cpu_sleep_resume();
    gov.tick(); assert(gov.submitCycle == sleepCycle());
    arm(Balanced, 38, 2, false); gov.tick(); checkVote(3, 0);
    assert(!gPeerRise[1] && !gPeerRise[2] && !gPeerRise[3]);

    // On the shared D1 rail a cold dispatch still gets no floor. A live
    // foreground run requested above idleKnee can collide with a downshift:
    // the previous sample saw 449 pm, but the next may see just 0 or 21 pm.
    for (int m : {Balanced, Performance}) {
        for (unsigned busy : {0u, 21u}) {
            for (unsigned cpu : {3u, 4u}) {
                for (auto *t : {&uiT, &userT}) {
                    arm(m, 449, 1);
                    assert(gov.cur[1] == 8 && gov.down[1] == 1 && gCurBusyPm[1] == 449);
                    noRaise(1, cpu, t);
                    csw(IDLE, cpu == 3u ? 4u : 3u, &idleT);
                    for (unsigned &b : cpuBusyPm) b = busy;
                    gov.tick(); checkVote(1, 6);
                    assert(!gov.cur[1] && !gov.down[1] && !gDomain[1].demand &&
                           !gDomain[1].tailMode && !gDomain[1].parkedLevel && !gPeerRise[1]);
                    gov.tick(); checkVote(1, 0);
                }
            }
        }
    }
    arm(Balanced, 449, 1); noRaise(1, 3, &uiT);
    for (unsigned &b : cpuBusyPm) b = 21;
    csw(IDLE, 3, &idleT); gov.tick(); checkVote(1, 0);
    gQueueWaitMinAbs = 2 * kMs; gQueueWaitMaxAbs = 1000 * kMs;
    perfcontrol_thread_data queued{PERFCONTROL_CLASS_UI, 43, gQueueWaitMinAbs};
    arm(Balanced, 21, 1); noRaise(1, 4, &queued);
    gov.tick(); checkVote(1, 6); gov.tick(); checkVote(1, 0);
    arm(Balanced, 21, 1); noRaise(1, 3, &queued);
    gPowerMode = Performance; gov.tick(); checkVote(1, 0);
    arm(Balanced, 21, 1); noRaise(1, 3, &queued);
    cpuTempDeciC = 860; gov.tick(); checkVote(1, 0);
    assert(!gPeerRise[1] && !gPeerRise[2] && !gPeerRise[3]);
}
""")

    def test_idle_tail_park_and_foreground_restore(self):
        self.run_cpp(REPLAY_GOVERNOR + r"""
int main() {
    using namespace TbPower;
    gWiMaxHoldAbs = 33 * kMs;
    gSubmitDurationAbs = SubmitStartup::durationNs;
    const unsigned khz[] = {400000, 600000, 800000, 1000000, 1200000,
                            1400000, 1600000, 2400000, 3000000};
    for (unsigned d = 1; d < kDomains; ++d) {
        setup(d, false);
        if (d >= 2u) for (unsigned i = 0; i < 9; ++i) gLevels[d].khz[i] = khz[i];
        gDomain[d].usableRows = gLevels[d].count;
        gDomain[d].voted = -1;
    }
    ReplayGovernor gov;
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, 1};
    auto step = [&](unsigned ms = 24) { overrideWaitNs = ms * kMs; gov.tick(); };
    auto clearBusy = [&] { for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 0; };
    auto csw = [&](unsigned cpu, int cls, uint64_t tid = 71) {
        perfcontrol_thread_data task{cls, tid};
        perfctlCsw(CONTEXT_SWITCH, cpu, nowNs, 0, nullptr, &task, nullptr, nullptr);
    };
    auto goIdle = [&](unsigned cpu, int cls = PERFCONTROL_CLASS_USER_INITIATED, uint64_t tid = 71) {
        perfcontrol_thread_data task{cls, tid};
        perfctlCsw(IDLE, cpu, nowNs, 0, &task, &idleT, nullptr, nullptr);
    };
    // An uninitialized fast path is not a parked vote. Preserve the
    // normal first-sample hold until the governor owns the new domain.
    step();
    assert(gov.cur[3] == 8 && gov.down[3] == 1 && gDomain[3].demand == 8);
    checkVote(3, 8);
    for (int i = 1; i < 20; ++i) step();
    assert(gPerfDomainReady[1] && gPerfDomainReady[2] && gPerfDomainReady[3]);
    assert(!gov.cur[1] && !gov.cur[2] && !gov.cur[3]);
    checkVote(1, 0); checkVote(2, 0); checkVote(3, 0);

    // Pure background tails and d1 foreground tails never park.
    cpuBusyPm[1] = 400; step();
    assert(gov.cur[3] == 3 && !gDomain[3].tailMode);
    clearBusy(); step(); step();
    assert(gov.cur[3] == 3 && !gDomain[3].parkedLevel); checkVote(3, 3);
    csw(3, PERFCONTROL_CLASS_UI); goIdle(3, PERFCONTROL_CLASS_UI);
    assert(gCurLevelIdx[1] == 3 && !gDomain[1].tailMode);
    step(); assert(!gDomain[1].tailMode && !gDomain[1].parkedLevel);
    for (int i = 0; i < 16; ++i) step();
    assert(!gov.cur[1] && !gov.cur[3]);

    // Foreground raise -> IDLE -> 2 consecutive all-domain <4% quiet samples park to 0.
    csw(1, PERFCONTROL_CLASS_USER_INITIATED); checkVote(3, 6);
    assert(gDomain[3].tailMode == Balanced + 1 && gDomain[3].demand == 6);
    cpuBusyPm[1] = 800; step();
    assert(gov.cur[3] == 8 && !gov.down[3] && gov.fastPoll);
    clearBusy(); goIdle(1);
    cpuBusyPm[0] = 39; step(6);
    assert(gov.cur[3] == 8 && gov.down[3] == 1 && gDomain[3].quietSamples == 1 && !gDomain[3].parkedLevel);
    checkVote(3, 8);
    const unsigned ch0 = gov.changes[3];
    step(24); clearBusy();
    assert(gov.cur[3] == 8 && gov.down[3] == 2 && gDomain[3].quietSamples == 2 &&
           gDomain[3].parkedLevel == 8 && !gDomain[3].demand && gov.changes[3] == ch0 + 1);
    checkVote(3, 0);

    // Non-foreground classes and lock contention never restore via parkedLevel.
    const unsigned fast0 = gPerfFastUps[3];
    for (int cls : {PERFCONTROL_CLASS_IDLE, PERFCONTROL_CLASS_BACKGROUND,
                    PERFCONTROL_CLASS_UTILITY, PERFCONTROL_CLASS_NONUI}) csw(1, cls);
    checkVote(3, 0); assert(gPerfFastUps[3] == fast0 && gDomain[3].parkedLevel == 8);
    locks[3].held = true; csw(1, PERFCONTROL_CLASS_UI); locks[3].held = false;
    checkVote(3, 0); assert(gPerfFastUps[3] == fast0 && gDomain[3].parkedLevel == 8);
    goIdle(1);

    // Ordinary demand stays hidden at 0 while gov.cur ages; UI restore does not extend hold.
    const uint64_t mhz0 = gov.mhzNs[3];
    step(24);
    assert(gov.mhzNs[3] - mhz0 == 400ull * 24 * kMs);
    assert(gov.cur[3] == 3 && !gov.down[3] && gDomain[3].parkedLevel == 3 && !gDomain[3].demand);
    checkVote(3, 0);
    for (int i = 0; i < 4; ++i) step(24);
    assert(gov.cur[3] == 3 && gov.down[3] == 2 && gDomain[3].parkedLevel == 3 && !gDomain[3].demand);
    csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 3);
    assert(gPerfFastUps[3] == fast0 + 1 && !gDomain[3].parkedLevel && gDomain[3].demand == 3);
    goIdle(1, PERFCONTROL_CLASS_UI); step(24);
    assert(!gov.cur[3] && !gov.down[3] && !gDomain[3].tailMode && !gDomain[3].parkedLevel && !gDomain[3].demand);
    checkVote(3, 0);

    auto armD3 = [&] {
        clearBusy(); gPowerMode = Balanced; cpuTempDeciC = 500; dark = false;
        touchMach = gWiActiveEnd = 0; gTouchActiveCached = 0; goIdle(1); goIdle(2);
        for (int i = 0; i < 12; ++i) step();
        assert(!gov.cur[3] && !gDomain[3].parkedLevel);
        csw(1, PERFCONTROL_CLASS_USER_INITIATED);
        cpuBusyPm[1] = 800; step(); clearBusy(); goIdle(1);
        assert(gov.cur[3] == 8 && !gov.down[3] && gDomain[3].tailMode == Balanced + 1);
    };
    auto parkD3 = [&] {
        armD3(); step(6); step(24);
        assert(gov.cur[3] == 8 && gov.down[3] == 2 && gDomain[3].parkedLevel == 8 && !gDomain[3].demand);
        checkVote(3, 0);
    };

    // A non-foreground task cannot resurrect the hidden vote on a later tick.
    for (int cls : {PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_NONUI}) {
        parkD3(); csw(2, cls); step(); checkVote(3, 0); goIdle(2, cls);
    }
    // Capped same-mode UI restores under cap once; active NONUI does not reclaim parkedLevel.
    parkD3();
    const unsigned f1 = gPerfFastUps[3]; gPerfCapLevel[3] = 4;
    csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 4);
    assert(gPerfFastUps[3] == f1 + 1 && !gDomain[3].parkedLevel && gDomain[3].demand == 4);
    gPerfCapLevel[3] = 8; const unsigned a0 = attempts;
    csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 4);
    assert(gPerfFastUps[3] == f1 + 1 && attempts == a0);
    parkD3();
    gTouchActiveCached = 1; csw(1, PERFCONTROL_CLASS_NONUI); gTouchActiveCached = 0;
    checkVote(3, 4); assert(!gDomain[3].parkedLevel && !gDomain[3].tailMode && gDomain[3].demand == 4);

    step();
    assert(gov.cur[3] <= 4 && gDomain[3].demand <= 4);
    // Late CSW on peer core of same domain with 0 or 20 pm blocks park even if raise early-returns.
    for (unsigned util : {0u, 20u}) {
        armD3(); step(6); assert(gDomain[3].quietSamples == 1 && !gDomain[3].parkedLevel);
        const unsigned a1 = attempts; csw(2, PERFCONTROL_CLASS_UI);
        assert(attempts == a1 && gPerfCswCount[2].running > 1);
        cpuBusyPm[2] = util; step(24); clearBusy();
        assert(!gDomain[3].quietSamples && !gDomain[3].parkedLevel && gov.cur[3] == 8);
        checkVote(3, 8); goIdle(2, PERFCONTROL_CLASS_UI);
    }

    // WI, touch, sensor fault, and peerFloor each block parking on the 2nd sample.
    armD3(); step(6); updateWiActiveEnd(nowNs + 30 * kMs); step(24); gWiActiveEnd = 0;
    assert(!gDomain[3].quietSamples && !gDomain[3].parkedLevel); checkVote(3, 8);
    armD3(); step(6); touchMach = nowNs; step(24); touchMach = 0;
    assert(!gDomain[3].quietSamples && !gDomain[3].parkedLevel); checkVote(3, 8);
    armD3(); step(6); cpuTempDeciC = 0; step(24); cpuTempDeciC = 500;
    assert(!gDomain[3].quietSamples && !gDomain[3].parkedLevel); checkVote(3, 8);
    armD3(); step(6);
    assert(!commitDomainVote(3, 0, 8, 3, false, 1400000, gov.cur[3], gov.down[3], false, IdleSample::System));
    assert(!gDomain[3].quietSamples && !gDomain[3].parkedLevel); checkVote(3, 8);

    // Performance: zero-dt boundary, active peer blocks park, fresh vote on 2nd tick, UI restore.
    clearBusy(); goIdle(1); goIdle(2); goIdle(5);
    for (int i = 0; i < 12; ++i) step();
    assert(!gov.cur[2] && !gov.cur[3]);
    gPowerMode = Performance; step();
    csw(5, PERFCONTROL_CLASS_UI); csw(1, PERFCONTROL_CLASS_UI);
    cpuBusyPm[5] = 300; cpuBusyPm[1] = 300; step(); clearBusy();
    goIdle(5, PERFCONTROL_CLASS_UI); goIdle(1, PERFCONTROL_CLASS_UI);
    assert(gov.cur[2] == 3 && gov.cur[3] == 3 && !gov.fastPoll);
    step(); overrideWaitNs = UINT64_MAX; gov.tick();
    assert(gDomain[2].quietSamples == 1 && !gDomain[2].parkedLevel);
    cpuBusyPm[0] = 40; step(); clearBusy();
    assert(!gDomain[2].quietSamples && !gDomain[3].parkedLevel); checkVote(2, 3); checkVote(3, 3);
    step(); insideWrite = [] { assert(perfctlRaise(3, 6, Performance)); };
    step(); assert(!insideWrite);
    checkVote(2, 0); assert(gDomain[2].parkedLevel == 3 && !gDomain[2].demand);
    checkVote(3, 6); assert(gov.cur[3] == 6 && !gDomain[3].parkedLevel);
    const unsigned d2f = gPerfFastUps[2]; csw(5, PERFCONTROL_CLASS_UI);
    checkVote(2, 3); assert(gPerfFastUps[2] == d2f + 1 && !gDomain[2].parkedLevel);

    // Thermal, screen-off, Saver mode, and PM sleep/wake revocations clear parked state.
    parkD3(); gPowerMode = Performance; step();
    assert(!gov.cur[3] && !gDomain[3].parkedLevel && !gDomain[3].demand); checkVote(3, 0);
    parkD3(); cpuTempDeciC = 900; step();
    assert(!gov.cur[3] && !gDomain[3].parkedLevel && !gDomain[3].demand); checkVote(3, 0);
    parkD3(); dark = true; csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 0); step();
    assert(!gov.cur[3] && !gDomain[3].parkedLevel && !gDomain[3].demand); checkVote(3, 0);
    parkD3(); gPowerMode = Saver; csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 0); step();
    assert(!gov.cur[3] && !gDomain[3].parkedLevel && !gDomain[3].demand); checkVote(3, 0);
    csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 2); assert(!gDomain[3].tailMode && !gDomain[3].parkedLevel);
    parkD3(); tb710fu_cpu_sleep_prepare();
    assert(!gDomain[3].tailMode && !gDomain[3].quietSamples && !gDomain[3].parkedLevel && !gDomain[3].demand);
    checkVote(3, 0); csw(1, PERFCONTROL_CLASS_UI); checkVote(3, 0); goIdle(1, PERFCONTROL_CLASS_UI);
    nowNs += 5 * kMs; tb710fu_cpu_sleep_resume(); step(1);
    assert(!gov.cur[3] && !gDomain[3].parkedLevel && gPerfCapLevel[3] == 8); checkVote(3, 0);
    cpuBusyPm[1] = 400; step(); clearBusy(); step(); step();
    assert(gov.cur[3] == 3 && !gDomain[3].parkedLevel); checkVote(3, 3);
}
""")

    def test_sustained_quantum_peak_eligibility_and_fallbacks(self):
        self.run_cpp(r"""
constexpr uint32_t kRegFreqLut = 0x100, kXoKHz = 19200, kGpllHalfKHz = 300000;
Window gCpuTsens0{}, gCpuTsens1{};
uint32_t gCapKHz = 0, gFloorKHz = 0, tsens0[16] = {}, tsens1[16] = {}, lut[kLutEntries] = {};
uint32_t rd32(uintptr_t b, uint32_t r) {
    return b == 0x4000 ? tsens0[(r - 0xa0u) / 4u] : (b == 0x5000 ? tsens1[(r - 0xa0u) / 4u] : lut[(r - kRegFreqLut) / 4u]);
}
""" + section("inline uint32_t lutKHz(", "// SM8650 CPU TSENS") + section(
            "int readTsensBankMaxDeciC(", "// SM8650 LLCC CPUSS"
        ) + section("void buildLevels(", "inline bool filterTurboForDomain(") + r"""
int main() {
    auto setT = [](int a, int b) {
        memset(tsens0, 0, sizeof tsens0); memset(tsens1, 0, sizeof tsens1);
        if (a >= 0) tsens0[3] = (1u << 21) | (uint32_t(a) & 0xfffu);
        if (b >= 0) tsens1[2] = (1u << 21) | (uint32_t(b) & 0xfffu);
    };
    gCpuTsens0.va = 0x4000; gCpuTsens1.va = 0x5000; bool both = false;
    setT(600, 550); assert(readCpuTsensDeciC(&both) == 600 && both && readCpuTsensDeciC() == 600);
    setT(-1, 550); assert(readCpuTsensDeciC(&both) == 550 && !both);
    setT(0, 550);  assert(readCpuTsensDeciC(&both) == 550 && !both);
    setT(600, -1); assert(readCpuTsensDeciC(&both) == 600 && !both);
    setT(-1, -1);  assert(readCpuTsensDeciC(&both) == 500 && !both);
    setT(600, 550); gCpuTsens1.va = 0; assert(readCpuTsensDeciC(&both) == 600 && !both);
    // Per-sensor thermal hold: mixed hot/cold banks, recovery, faults, missing banks.
    gCpuTsens0.va = 0x4000; gCpuTsens1.va = 0x5000;
    auto enc = [](int t) { return (1u << 21) | (uint32_t(t) & 0xfffu); };
    CpuTsensHistory hist{}; int held = -1;
    setT(910, 860); tsens0[14] = enc(520); tsens1[5] = enc(510);
    assert(readCpuTsensDeciC(&both, &hist, &held) == 910 && both && !held);
    tsens0[3] = UINT32_MAX; tsens1[2] = 0; // all-ones & unready while other sensors stay cool
    assert(readCpuTsensDeciC(&both) == 520 && both); // stateless read stays live
    assert(readCpuTsensDeciC(&both, &hist, &held) == 520 && both && held == 910);
    tsens0[3] = enc(500); // same-sensor recovery on bank0 leaves bank1 held
    assert(readCpuTsensDeciC(&both, &hist, &held) == 520 && both && held == 860);
    for (uint32_t bad : {enc(1500), enc(0), enc(-50)}) {
        tsens1[2] = bad;
        assert(readCpuTsensDeciC(&both, &hist, &held) == 520 && both && held == 860);
    }
    held = 999; tsens1[2] = enc(505); // recovery resets *heldMax to 0
    assert(readCpuTsensDeciC(&both, &hist, &held) == 520 && both && !held);
    tsens0[3] = enc(910); tsens1[2] = enc(860);
    assert(readCpuTsensDeciC(&both, &hist, &held) == 910 && both && !held);
    gCpuTsens0.va = 0; // missing bank0 retains bank0 held peak
    assert(readCpuTsensDeciC(&both, &hist, &held) == 860 && !both && held == 910);
    gCpuTsens0.va = 0x4000; gCpuTsens1.va = 0; tsens0[3] = enc(530); // missing bank1 retains bank1 held peak
    assert(readCpuTsensDeciC(&both, &hist, &held) == 530 && !both && held == 860);
    assert(readCpuTsensDeciC(&both) == 530 && !both);
    gCpuTsens0.va = 0; // both banks missing: GPU fallback live temp, held peak intact
    assert(readCpuTsensDeciC(&both, &hist, &held) == 500 && !both && held == 860);
    gCpuTsens0.va = 0x4000; gCpuTsens1.va = 0x5000;
    // Filtered LUT: peak must target the highest filtered row, never a filtered turbo row.
    setup(2); for (unsigned i = 0; i < 8; ++i) lut[i] = (1u << 30) | (20u + 10u * i);
    lut[8] = lut[9] = (1u << 30) | (1u << 16) | 120u;
    buildLevels(gDomain[2], gLevels[2], true);
    assert(gDomain[2].rawRows == 9 && gLevels[2].count == 8 && gDomain[2].maxKHz == 1728000);
    initPerfLevels(2); gSustainedRunAbs = 8; gQuantumPeakMaxAgeAbs = 32; gGpuPeerMaxAgeAbs = 128;
    gQuantumPeak.publish(100, sleepCycle(), TbPower::Balanced);
    unsigned cur = 0, dn = 0; commitDomainVote(2, 0, 7, 1, false, 0, cur, dn);
    perfcontrol_thread_data user{PERFCONTROL_CLASS_USER_INITIATED, 77};
    perfctlCsw(CONTEXT_SWITCH, 5, 100, 0, nullptr, &user, nullptr, nullptr); checkVote(2, 3);
    perfctlStateUpdate(QUANTUM_EXPIRY, 5, 110, 0, &user, nullptr);
    checkVote(2, 7); assert(gDomain[2].voted == 7 && gDomain[2].votedKHz == 1728000);
}
""")
        self.run_cpp(REPLAY_GOVERNOR + REGISTER_PERFCONTROL + section("void registerPerfControl(", "void setL3Level(") + r"""
ReplayGovernor *gTestGov = nullptr;
int main() {
    using namespace TbPower;
    constexpr int kUi = PERFCONTROL_CLASS_UI, kIn = PERFCONTROL_CLASS_USER_INITIATED;
    assert(!quantumPeakEligible(Balanced, 0, nowNs));
    registerPerfControl();
    assert(gPerfCtlRegistered && gSustainedRunAbs == 8 * kMs && gQuantumPeakMaxAgeAbs == 32 * kMs);
    for (unsigned d = 0; d < kDomains; ++d) { setup(d); gDomain[d].usableRows = gLevels[d].count; }
    ReplayGovernor gov; gTestGov = &gov;
    auto resetD = [&](unsigned d) {
        unsigned c = 0, dn = 0; commitDomainVote(d, 0, gPerfCapLevel[d], 1, false, 0, c, dn); checkVote(d, 0);
    };
    auto csw = [](unsigned cpu, uint64_t at, perfcontrol_thread_data *t) {
        perfctlCsw(CONTEXT_SWITCH, cpu, at, 0, nullptr, t, nullptr, nullptr);
    };
    auto qexp = [](unsigned cpu, uint64_t at, perfcontrol_thread_data *t) {
        perfctlStateUpdate(QUANTUM_EXPIRY, cpu, at, 0, t, nullptr);
    };
    auto runQ = [&](unsigned cpu, int cls, uint64_t at, uint64_t exp, unsigned wD, unsigned wQ, uint64_t tid = 77) {
        const unsigned d = gCpuDomain[cpu]; resetD(d);
        perfcontrol_thread_data t{cls, tid}; csw(cpu, at, &t); checkVote(d, wD); qexp(cpu, exp, &t); checkVote(d, wQ);
    };
    // Balanced: P-core UI/USER_INITIATED reach top on revisit; E-core and other classes do not.
    gov.tick();
    assert(quantumPeakEligible(Balanced, sleepCycle(), nowNs) && !quantumPeakEligible(Performance, sleepCycle(), nowNs));
    assert(!quantumPeakEligible(Balanced, sleepCycle() + 1, nowNs) && !quantumPeakEligible(Balanced, sleepCycle() + 2, nowNs));
    for (int cls : {kUi, kIn}) {
        runQ(5, cls, nowNs + 2 * kMs, nowNs + 12 * kMs, 3, 8);
        // The peak is physical only. It must not extend the logical hold.
        assert(gDomain[2].demand == 6);
        unsigned current = 3, streak = 0;
        assert(commitDomainVote(2, 0, 8, 4, false, 0, current, streak));
        assert(current == 6 && streak == 1);
        checkVote(2, 6);
        runQ(3, cls, nowNs + 2 * kMs, nowNs + 12 * kMs, 3, 8);
        runQ(1, cls, nowNs + 2 * kMs, nowNs + 12 * kMs, cls == kIn ? 6u : 3u, 8);
        runQ(0, cls, nowNs + 2 * kMs, nowNs + 12 * kMs, 2, 6);
    }
    runQ(5, PERFCONTROL_CLASS_NONUI, nowNs + 2 * kMs, nowNs + 12 * kMs, 0, 0);
    runQ(5, PERFCONTROL_CLASS_ABOVEUI, nowNs + 2 * kMs, nowNs + 12 * kMs, 3, 3);
    runQ(5, PERFCONTROL_CLASS_REALTIME, nowNs + 2 * kMs, nowNs + 12 * kMs, 3, 3);
    // No cap bypass (pre-set and trylock-tightened) and thread/class mismatch rejection.
    {
        unsigned c = 0, dn = 0; commitDomainVote(2, 0, 7, 1, false, 0, c, dn);
        runQ(5, kUi, nowNs + 2 * kMs, nowNs + 12 * kMs, 3, 7);
        gov.tick(); assert(gPerfCapLevel[2] == 8); resetD(2);
        perfcontrol_thread_data ui{kUi, 88}, wrongId{kUi, 89}, wrongCls{kIn, 88};
        csw(5, nowNs, &ui); checkVote(2, 3);
        qexp(5, nowNs + 10 * kMs, &wrongId); qexp(5, nowNs + 10 * kMs, &wrongCls); checkVote(2, 3);
        beforeTry = [] { unsigned cc = 0, dd = 0; commitDomainVote(2, 3, 5, 1, false, 0, cc, dd); };
        qexp(5, nowNs + 10 * kMs, &ui); assert(!beforeTry); checkVote(2, 5);
        gov.tick(); assert(gPerfCapLevel[2] == 8); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 3, 0);
    }
    // Sample freshness boundary (<=32 ms), clock-behind-sample, and disabled maxAge.
    runQ(5, kUi, nowNs + 22 * kMs, nowNs + 32 * kMs, 3, 8);
    runQ(5, kUi, nowNs + 22 * kMs, nowNs + 32 * kMs + 1, 3, 6);
    runQ(5, kUi, nowNs - 10 * kMs, nowNs - 1, 3, 6);
    const uint64_t savedMaxAge = gQuantumPeakMaxAgeAbs; gQuantumPeakMaxAgeAbs = 0;
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6); gQuantumPeakMaxAgeAbs = savedMaxAge;
    // Missing TSENS bank, invalid CPU temp, GPU peer readiness, and <740 deciC boundary.
    tsensBothBanks = false; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    tsensBothBanks = true; cpuTempDeciC = 0; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    cpuTempDeciC = 500; peerThermalReady = false; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    peerThermalReady = true;
    for (int gt : {-1, 0, 740}) { gpuTempDeciC = gt; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6); }
    gpuTempDeciC = 739; gov.tick(); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 8); gpuTempDeciC = 500;
    // Explicit CPU thermal limits: Balanced 839 vs 840/880; Performance 859 vs 860 & GPU 740.
    cpuTempDeciC = 839; gov.tick(); assert(!gGovTaperPm); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 8);
    cpuTempDeciC = 840; gov.tick(); assert(!gGovTaperPm && !gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    cpuTempDeciC = 880; gov.tick(); assert(gGovTaperPm > 0 && !gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    gPowerMode = Performance; cpuTempDeciC = 859; gpuTempDeciC = 739; gov.tick();
    for (int cls : {kUi, kIn}) {
        runQ(5, cls, nowNs, nowNs + 10 * kMs, 2, 8); runQ(3, cls, nowNs, nowNs + 10 * kMs, 2, 8);
        runQ(1, cls, nowNs, nowNs + 10 * kMs, 2, 8); runQ(0, cls, nowNs, nowNs + 10 * kMs, 2, 6);
    }
    cpuTempDeciC = 860; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 2, 6);
    cpuTempDeciC = 859; gpuTempDeciC = 740; gov.tick(); assert(!gQuantumPeak.stamp); runQ(5, kUi, nowNs, nowNs + 10 * kMs, 2, 6);
    // Held-max sensor history gates taper/quantum peak while gGovInputDeciC stays live.
    cpuTempDeciC = gpuTempDeciC = 500; gPowerMode = Balanced;
    cpuHeldTempDeciC = 839; gov.tick();
    assert(gGovInputDeciC == 500 && !gGovTaperPm && gQuantumPeak.stamp == nowNs);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 8);
    cpuHeldTempDeciC = 840; gov.tick();
    assert(gGovInputDeciC == 500 && !gGovTaperPm && !gQuantumPeak.stamp);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    cpuHeldTempDeciC = 880; gov.tick();
    assert(gGovInputDeciC == 500 && gGovTaperPm == 500 && !gQuantumPeak.stamp);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 6);
    cpuHeldTempDeciC = 0; gov.tick();
    assert(gGovInputDeciC == 500 && !gGovTaperPm && gQuantumPeak.stamp == nowNs);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 8);
    gPowerMode = Performance; gpuTempDeciC = 739;
    cpuHeldTempDeciC = 900; gov.tick();
    assert(gGovInputDeciC == 500 && gGovTaperPm == 500 && !gQuantumPeak.stamp);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 2, 6);
    cpuHeldTempDeciC = 0; gov.tick();
    assert(gGovInputDeciC == 500 && !gGovTaperPm && gQuantumPeak.stamp == nowNs);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 2, 8);
    // Mode mismatch, Saver revocation/cap, and dark panel clearing/blocking.
    cpuTempDeciC = gpuTempDeciC = 500; gPowerMode = Balanced; gov.tick();
    perfcontrol_thread_data ui{kUi, 88}, user{kIn, 89};
    resetD(2); csw(5, nowNs, &ui); checkVote(2, 3); gPowerMode = Performance; qexp(5, nowNs + 10 * kMs, &ui); checkVote(2, 3);
    gPowerMode = Balanced; gov.cur[2] = gov.down[2] = 0; resetD(2); csw(5, nowNs, &ui); checkVote(2, 3);
    gPowerMode = Saver; gov.tick(); assert(!gQuantumPeak.stamp && gPerfCapLevel[2] == 6);
    qexp(5, nowNs + 10 * kMs, &ui); checkVote(2, 3);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 2, 2); runQ(5, kIn, nowNs, nowNs + 10 * kMs, 2, 2);
    gPowerMode = Balanced; gov.tick();
    dark = true; gov.tick(); assert(!gQuantumPeak.stamp && gPerfCapLevel[2] == 3);
    dark = false; gScreenOffCached = 0; runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 3);
    gov.tick(); assert(gPerfCapLevel[2] == 8); resetD(2); csw(5, nowNs, &ui); checkVote(2, 3);
    dark = true; qexp(5, nowNs + 10 * kMs, &ui); checkVote(2, 3); dark = false;
    // A750 can invalidate its own reading without another CPU poll.
    for (bool hot : {false, true}) {
        gov.tick(); resetD(2); csw(5, nowNs, &ui);
        beforeTry = hot ? +[] { gpuTempDeciC = 740; } : +[] { peerThermalReady = false; };
        qexp(5, nowNs + 10 * kMs, &ui);
        assert(!beforeTry && gQuantumPeak.stamp && gDomain[2].demand == 6);
        checkVote(2, 6);
        peerThermalReady = true; gpuTempDeciC = 500;
    }
    // Fallback if readiness is revoked at trylock (normal, already at fallback, under peer vote).
    gov.tick(); gov.cur[2] = gov.down[2] = 0; resetD(2); csw(5, nowNs, &ui); checkVote(2, 3);
    beforeTry = [] { gpuTempDeciC = 740; overrideWaitNs = 1 * kMs; gTestGov->tick(); };
    qexp(5, nowNs + 10 * kMs, &ui); assert(!beforeTry && !gQuantumPeak.stamp && gDomain[2].demand == 6); checkVote(2, 6);
    gpuTempDeciC = 500; gov.tick(); resetD(3); csw(1, nowNs, &user); checkVote(3, 6);
    const unsigned writesBefore = writes; beforeTry = [] { gQuantumPeak.clear(); };
    qexp(1, nowNs + 10 * kMs, &user); assert(!beforeTry && writes == writesBefore && gDomain[3].demand == 6); checkVote(3, 6);
    gov.tick(); resetD(2); csw(5, nowNs, &ui);
    unsigned c = 3, dn = 0; commitDomainVote(2, 3, gPerfCapLevel[2], 4, false, 2000000, c, dn);
    checkVote(2, 8); assert(gDomain[2].demand == 3);
    beforeTry = [] { gQuantumPeak.clear(); }; qexp(5, nowNs + 10 * kMs, &ui); assert(!beforeTry && gDomain[2].demand == 6);
    commitDomainVote(2, 0, gPerfCapLevel[2], 4, false, 0, c, dn); checkVote(2, 6);
    // Sleep/resume: suspend at trylock, parked cap before wake tick, stale cycle across sleep.
    gov.tick(); resetD(2); csw(5, nowNs, &ui); beforeTry = [] { tb710fu_cpu_sleep_prepare(); };
    qexp(5, nowNs + 10 * kMs, &ui); assert(!beforeTry && !gQuantumPeak.stamp && !gDomain[2].demand); checkVote(2, 0);
    tb710fu_cpu_sleep_resume(); assert(!gQuantumPeak.stamp && !gPerfCapLevel[2]);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 0, 0);
    gov.tick(); resetD(2); csw(5, nowNs, &ui);
    tb710fu_cpu_sleep_prepare(); tb710fu_cpu_sleep_resume(); gov.tick(); resetD(2);
    qexp(5, nowNs + 10 * kMs, &ui); checkVote(2, 0);
    runQ(5, kUi, nowNs, nowNs + 10 * kMs, 3, 8);
}
""")

    def test_running_timer_transient_raise(self):
        self.run_cpp(REPLAY_GOVERNOR + REGISTER_PERFCONTROL + section("void registerPerfControl(", "void setL3Level(") + r"""
int main() {
    using namespace TbPower;
    constexpr int kUi = PERFCONTROL_CLASS_UI, kIn = PERFCONTROL_CLASS_USER_INITIATED;
    registerPerfControl();
    assert(gPerfCtlRegistered && gEarlyRunAbs == 4 * kMs && gEarlyCooldownAbs == 48 * kMs);
    const uint64_t earlyRun = gEarlyRunAbs, earlyCd = gEarlyCooldownAbs;
    for (unsigned d = 0; d < kDomains; ++d) { setup(d); gDomain[d].usableRows = gLevels[d].count; }
    ReplayGovernor gov;
    for (unsigned d = 0; d < kDomains; ++d) gov.ready[d] = true;
    auto clearD = [&](unsigned d, unsigned cap = 8, unsigned peer = 0) {
        unsigned c = 0, dn = 0; (void)commitDomainVote(d, 0, cap, 1, false, peer, c, dn);
    };
    auto reset = [&](int mode = Balanced, unsigned cap = 8, unsigned peer = 0) {
        dark = false; gScreenOffCached = 0; gPowerMode = mode;
        peerThermalReady = true; gpuTempDeciC = 500; cpuTempDeciC = 500; tsensBothBanks = true;
        gTouchActiveCached = gFramingCached = 0; gWiActiveEnd = gSubmitStart = 0;
        liveThread = nullptr; beforeTry = nullptr;
        gEarlyRunAbs = earlyRun;
        gEarlyCooldownAbs = earlyCd;
        for (unsigned c = 0; c < kCpus; ++c) { cpuBusyPm[c] = 0; gPerfCswCount[c] = {}; }
        for (unsigned d = 0; d < kDomains; ++d) {
            gCurBusyPm[d] = gov.cur[d] = gov.down[d] = 0;
            gov.activity[d].quietTicks = cpuQuietFastTicks;
            clearD(d);
        }
        if (sleepCycle() & 1u) tb710fu_cpu_sleep_resume();
        gov.tick();
        if (cap != 8 || peer) clearD(2, cap, peer);
    };
    auto arm = [&](unsigned cpu, perfcontrol_thread_data *t, uint64_t ts, perfcontrol_event ev = CONTEXT_SWITCH) {
        uint64_t tout = 0; perfctlCsw(ev, cpu, ts, 0, nullptr, t, nullptr, &tout); return tout;
    };
    auto expire = [&](unsigned cpu, uint64_t ts) {
        uint64_t tout = 0; perfctlRunningTimerExpire(ts, 0, cpu, &tout); assert(tout == UINT64_MAX);
    };
    perfcontrol_thread_data ui{kUi, 71}, user{kIn, 72}, idleT{PERFCONTROL_CLASS_IDLE, 1};
    // Happy path: cold D1/D2 UI/USER_INITIATED (Balanced/Performance) raise physically, keep demand at knee,
    // do not extend tail via commitDomainVote, and stay eligible for sustained quantum peak.
    for (unsigned cpu : {3u, 4u, 5u}) for (int mode : {Balanced, Performance}) {
        const unsigned d = gCpuDomain[cpu], knee = mode == Balanced ? 3u : 2u, target = mode == Balanced ? 6u : 8u;
        for (perfcontrol_thread_data *t : {&ui, &user}) {
            reset(mode); const uint64_t t0 = nowNs;
            const unsigned f0 = gPerfFastUps[d]; const uint64_t q0 = gPerfCswCount[cpu].quantumRises;
            assert(arm(cpu, t, t0) == earlyRun && gPerfCswCount[cpu].earlyPending == 1);
            if (d == 1u) assert(gPerfCswCount[cpu].running == foregroundKey(sleepCycle(), mode));
            checkVote(d, knee); assert(gDomain[d].demand == knee && gPerfFastUps[d] == f0 + 1);
            liveThread = t; expire(cpu, t0 + earlyRun);
            checkVote(d, target); assert(gDomain[d].demand == knee && !gPerfCswCount[cpu].earlyPending);
            assert(gPerfCswCount[cpu].started == t0 && gPerfFastUps[d] == f0 + 2);
            expire(cpu, t0 + earlyRun + 1); checkVote(d, target); assert(gPerfFastUps[d] == f0 + 2);
            unsigned cur = knee, down = 2;
            assert(commitDomainVote(d, 0, 8, 4, false, 0, cur, down));
            assert(cur == knee && down == 3 && gDomain[d].demand == knee); checkVote(d, knee);
            assert(commitDomainVote(d, 0, 8, 4, false, 0, cur, down));
            assert(!cur && !down && !gDomain[d].demand); checkVote(d, 0);
            if (d == 1u) assert(!gDomain[d].tailMode && !gDomain[d].parkedLevel);
            perfctlStateUpdate(QUANTUM_EXPIRY, cpu, t0 + gSustainedRunAbs, 0, t, nullptr);
            checkVote(d, 8); assert(gDomain[d].demand == 6 && gPerfCswCount[cpu].quantumRises == q0 + 1);
        }
    }
    // D1 shares APC1: armed cold runs keep zero floor, never park, respect cancel/thermal/cap/attr-change.
    perfcontrol_thread_data d1Changed{kIn, ui.thread_id};
    for (unsigned cpu : {3u, 4u}) {
        reset(Balanced); const uint64_t t0 = nowNs;
        assert(arm(cpu, &ui, t0) == earlyRun && gPerfCswCount[cpu].running == foregroundKey(sleepCycle(), Balanced));
        unsigned cur = 8, down = 0;
        assert(commitDomainVote(1, 0, 8, 1, false, 0, cur, down, true, IdleSample::System));
        checkVote(1, 0); assert(!cur && !gDomain[1].demand && !gDomain[1].tailMode && !gDomain[1].parkedLevel);
        assert(arm(cpu, &idleT, t0 + 1, IDLE) == UINT64_MAX && !gPerfCswCount[cpu].earlyPending);
        liveThread = &ui; expire(cpu, t0 + earlyRun); checkVote(1, 0);
        reset(Balanced); gpuTempDeciC = 740; assert(!arm(cpu, &ui, nowNs) && gPerfCswCount[cpu].running == 1u);
        reset(Balanced); assert(arm(cpu, &ui, nowNs) == earlyRun);
        gPerfCapLevel[1] = 4; liveThread = &ui; expire(cpu, nowNs + earlyRun); checkVote(1, 4); assert(gDomain[1].demand == 3);
        reset(Balanced); assert(arm(cpu, &ui, nowNs) == earlyRun);
        gpuTempDeciC = 740; liveThread = &ui; expire(cpu, nowNs + earlyRun); checkVote(1, 3); assert(gDomain[1].demand == 3);
        reset(Balanced); assert(arm(cpu, &ui, nowNs) == earlyRun);
        perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, cpu, nowNs, 0, &d1Changed, nullptr);
        assert(!gPerfCswCount[cpu].started && !gPerfCswCount[cpu].earlyPending && gPerfCswCount[cpu].running == 1u);
    }
    // A720-high shares a domain but each CPU owns an independent timer.
    reset();
    assert(arm(1, &ui, nowNs) == earlyRun);
    perfcontrol_thread_data otherUi{kUi, 73};
    assert(arm(2, &otherUi, nowNs) == earlyRun);
    assert(arm(1, &idleT, nowNs + earlyRun, IDLE) == UINT64_MAX);
    liveThread = &idleT;
    expire(1, nowNs + earlyRun); checkVote(3, 3);
    liveThread = &otherUi;
    expire(2, nowNs + earlyRun); checkVote(3, 6);
    assert(gDomain[3].demand == 3);
    assert(arm(2, &idleT, nowNs + earlyRun, IDLE) == 0);
    // A sleep cycle fences both old timers and their cooldown.
    reset(); {
        const uint64_t t0 = nowNs;
        assert(arm(5, &ui, t0) == earlyRun);
        tb710fu_cpu_sleep_prepare(); tb710fu_cpu_sleep_resume();
        overrideWaitNs = 6 * kMs; gov.tick();
        liveThread = &ui; expire(5, nowNs); checkVote(2, 0);
        assert(nowNs - t0 < earlyCd && arm(5, &ui, nowNs) == earlyRun);
    }
    // Cancels (IDLE/null/CSW), liveThread id/class/null mismatch, premature/rewind/invalid running states.
    for (int k = 0; k < 3; ++k) {
        reset(); const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun);
        assert(arm(5, k == 0 ? &idleT : (k == 1 ? nullptr : &user), t0 + 1, k == 0 ? IDLE : CONTEXT_SWITCH) == UINT64_MAX);
        assert(!gPerfCswCount[5].earlyPending); liveThread = &ui; expire(5, t0 + earlyRun); checkVote(2, 3);
    }
    perfcontrol_thread_data badId{kUi, 99}, badCls{kIn, 71};
    for (perfcontrol_thread_data *lt : {static_cast<perfcontrol_thread_data *>(nullptr), &badId, &badCls}) {
        reset(); const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun);
        liveThread = lt; expire(5, t0 + earlyRun); checkVote(2, 3); assert(!gPerfCswCount[5].earlyPending);
    }
    for (int k = 0; k < 4; ++k) {
        reset(); const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun); liveThread = &ui;
        if (k == 2) gPerfCswCount[5].running = 1; else if (k == 3) gPerfCswCount[5].started = 0;
        expire(5, k == 0 ? t0 + earlyRun - 1 : (k == 1 ? t0 - 1 : t0 + earlyRun));
        checkVote(2, 3); assert(!gPerfCswCount[5].earlyPending);
    }
    // A class change can be delivered before or after timer expiry.
    // Restoring the same class does not make the run continuous again.
    perfcontrol_thread_data demoted{PERFCONTROL_CLASS_BACKGROUND, ui.thread_id};
    for (bool timer : {false, true}) {
        for (auto *next : {&demoted, &badCls}) {
            reset();
            const auto t0 = nowNs;
            PerfThreadState hint{};
            perfcontrol_thread_data current = ui;
            current.perfctl_state = &hint;
            if (!timer) gEarlyRunAbs = 0;
            assert(arm(5, &current, t0) == (timer ? earlyRun : 0u));
            auto &run = gPerfCswCount[5];
            assert(run.started == t0 && run.running > 1u);
            uint64_t timeout = 0;
            // XNU supplies approximate time here, sometimes behind the CSW.
            perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, 5, t0 - 1, 0, next, &timeout);
            assert(!run.started && !run.earlyPending && run.running == 1u);
            assert(timeout == (timer ? UINT64_MAX : 0u));
            perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, 5, t0 + kMs, 0, &current, nullptr);
            perfctlStateUpdate(QUANTUM_EXPIRY, 5, t0 + 10 * kMs, 0, &current, nullptr);
            checkVote(2, 3);
            perfctlCsw(CONTEXT_SWITCH, 5, t0 + 11 * kMs, 0, &current, &badId, nullptr, nullptr);
            assert(!consumeForeground(&hint));
        }
    }
    reset();
    assert(arm(5, &ui, nowNs) == earlyRun);
    perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, 5, nowNs, 0, &ui, nullptr);
    assert(gPerfCswCount[5].earlyPending);
    perfctlStateUpdate(QUANTUM_EXPIRY, 5, nowNs + 10 * kMs, 0, &ui, nullptr);
    checkVote(2, 8);
    reset();
    gCurBusyPm[2] = 449;
    assert(arm(5, &ui, nowNs) == 0 && !gPerfCswCount[5].started);
    assert(gPerfCswCount[5].running > 1u);
    perfctlStateUpdate(PERFCONTROL_ATTR_UPDATE, 5, nowNs, 0, &demoted, nullptr);
    assert(gPerfCswCount[5].running == 1u);
    // QUANTUM_EXPIRY: mismatch cancels; pre-sustained match keeps armed; sustained match cancels and raises.
    reset(); {
        const uint64_t t0 = nowNs; uint64_t qt = 0; assert(arm(5, &ui, t0) == earlyRun);
        perfctlStateUpdate(QUANTUM_EXPIRY, 5, t0 + gSustainedRunAbs - 1, 0, &badId, &qt);
        assert(qt == UINT64_MAX && !gPerfCswCount[5].earlyPending);
    }
    reset(); {
        const uint64_t t0 = nowNs; uint64_t qt = 0; assert(arm(5, &ui, t0) == earlyRun);
        perfctlStateUpdate(QUANTUM_EXPIRY, 5, t0 + gSustainedRunAbs - 1, 0, &ui, &qt);
        assert(!qt && gPerfCswCount[5].earlyPending == 1);
        perfctlStateUpdate(QUANTUM_EXPIRY, 5, t0 + gSustainedRunAbs, 0, &ui, &qt);
        assert(qt == UINT64_MAX && !gPerfCswCount[5].earlyPending); checkVote(2, 8);
    }
    // Expiration guards: stale GPU/CPU thermal, mode, dark, lock contention, sleep (parked & resumed).
    for (int k = 0; k < 11; ++k) {
        reset(); const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun); liveThread = &ui;
        uint64_t ts = t0 + earlyRun; unsigned exp = 3;
        if (k == 0) peerThermalReady = false; else if (k == 1) gpuTempDeciC = 740;
        else if (k == 2) gpuTempDeciC = 0; else if (k == 3) gQuantumPeak.clear();
        else if (k == 4) ts = t0 + gQuantumPeakMaxAgeAbs + 1; else if (k == 5) gPowerMode = Performance;
        else if (k == 6) dark = true; else if (k == 7) gScreenOffCached = 1;
        else if (k == 8) locks[2].held = true;
        else { tb710fu_cpu_sleep_prepare(); if (k == 10) tb710fu_cpu_sleep_resume(); exp = 0; }
        expire(5, ts); if (k == 8) locks[2].held = false;
        checkVote(2, exp); assert(gDomain[2].demand == exp && !gPerfCswCount[5].earlyPending);
    }
    // A new GPU sample can go hot as the peer publishes readiness.
    reset();
    assert(arm(5, &ui, nowNs) == earlyRun);
    liveThread = &ui;
    duringThermalReady = [] { gpuTempDeciC = 740; };
    expire(5, nowNs + earlyRun);
    assert(!duringThermalReady && gDomain[2].demand == 3);
    checkVote(2, 3);
    // Cap tightened before expire clamps raise while keeping demand; trylock checks re-validate.
    reset(); {
        const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun); liveThread = &ui;
        gPerfCapLevel[2] = 4; expire(5, t0 + earlyRun); checkVote(2, 4); assert(gDomain[2].demand == 3);
    }
    for (int k = 0; k < 5; ++k) {
        reset(); const uint64_t t0 = nowNs; assert(arm(5, &ui, t0) == earlyRun); liveThread = &ui;
        beforeTry = k == 0 ? +[] { gpuTempDeciC = 740; } : k == 1 ? +[] { peerThermalReady = false; } :
                    k == 2 ? +[] { gQuantumPeak.clear(); } : k == 3 ? +[] { gPerfCapLevel[2] = 3; } :
                             +[] { gPowerMode = Saver; };
        expire(5, t0 + earlyRun); assert(!beforeTry); checkVote(2, 3); assert(gDomain[2].demand == 3);
    }
    reset(Performance); {
        assert(arm(5, &ui, nowNs) == earlyRun); liveThread = &ui;
        beforeTry = [] { gPerfCapLevel[2] = 5; };
        expire(5, nowNs + earlyRun); assert(!beforeTry); checkVote(2, 5);
        assert(gDomain[2].demand == 2);
    }
    // Repeated cooldown persists across cancels (IDLE, null, premature expire) until elapsed.
    reset(); {
        uint64_t t = nowNs;
        for (int k = 0; k < 3; ++k) {
            assert(arm(5, &ui, t) == earlyRun && gPerfCswCount[5].earlyPending == 1);
            if (k < 2) assert(arm(5, k ? nullptr : &idleT, t + 1, k ? CONTEXT_SWITCH : IDLE) == UINT64_MAX);
            else expire(5, t + earlyRun - 1);
            gQuantumPeak.publish(t + earlyCd - 1, sleepCycle(), Balanced);
            assert(!arm(5, &ui, t + earlyCd - 1));
            overrideWaitNs = earlyCd;
            gov.tick();
            t += earlyCd;
            assert(nowNs == t);
        }
        assert(arm(5, &ui, t) == earlyRun);
    }
    // Non-arm: D0, D1 Saver, other QoS, queued, active/non-cold, mode/dark, missing thermal, zero params.
    reset(); assert(!arm(0, &ui, nowNs));
    reset(Saver); assert(!arm(3, &ui, nowNs) && !arm(4, &ui, nowNs));
    reset();
    for (int cls : {PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_REALTIME, PERFCONTROL_CLASS_NONUI,
                    PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY, PERFCONTROL_CLASS_IDLE}) {
        perfcontrol_thread_data o{cls, 80}; assert(!arm(5, &o, nowNs));
    }
    perfcontrol_thread_data queued{kUi, 81, gQueueWaitMinAbs}; assert(!arm(5, &queued, nowNs));
    for (int k = 0; k < 14; ++k) {
        reset(k == 5 ? Saver : Balanced);
        if (k == 0) gCurBusyPm[2] = 350; else if (k == 1) gTouchActiveCached = 1;
        else if (k == 2) gWiActiveEnd = nowNs + 2 * earlyRun; else if (k == 3) gSubmitStart = nowNs;
        else if (k == 4) gFramingCached = 1; else if (k == 6) dark = true;
        else if (k == 7) gScreenOffCached = 1; else if (k == 8) gPowerMode = Saver;
        else if (k == 9) gQuantumPeak.clear(); else if (k == 10) peerThermalReady = false;
        else if (k == 11) gpuTempDeciC = 740; else if (k == 12) { tsensBothBanks = false; gov.tick(); }
        else if (k == 13) { cpuTempDeciC = 840; gov.tick(); }
        assert(!arm(5, &ui, nowNs));
    }
    reset(); gEarlyRunAbs = 0; assert(!arm(5, &ui, nowNs));
    reset(); gEarlyCooldownAbs = 0; assert(!arm(5, &ui, nowNs));
    // Pre-arm guard: require target row > current physical AND cap > current physical.
    reset(Balanced, 8, 1600000); assert(!arm(5, &ui, nowNs)); checkVote(2, 6);
    reset(Balanced, 3, 1000000); assert(!arm(5, &ui, nowNs)); checkVote(2, 3);
    reset(Balanced, 3); { unsigned c = 3, dn = 0; assert(commitDomainVote(2, 3, 3, 1, false, 0, c, dn)); }
    assert(!arm(5, &ui, nowNs)); checkVote(2, 3);
    reset(Balanced, 8, 1400000); assert(arm(5, &ui, nowNs) == earlyRun); checkVote(2, 5);
}
""")

    def test_bwmon_v5_clear_latching(self):
        preamble = (
            "#include <cassert>\n#include <cstddef>\n#include <cstdint>\n"
            "struct IOMemoryMap { uintptr_t va; uintptr_t getVirtualAddress() const { return va; } void release() {} };\n"
            "IOMemoryMap *mapLlccMmio(uint64_t, size_t, bool);\n"
            "uint32_t rd32(uintptr_t, uint32_t); void wr32(uintptr_t, uint32_t, uint32_t);\n"
            + section("struct BwmonRegs {", "inline uint16_t le16p(")
        )
        self.run_cpp(r"""
struct Write { uint32_t reg, val; };
struct FakeHw { const BwmonRegs *r; IOMemoryMap map; bool v5, irqL, clrL; uint32_t regs[0x100]; Write log[64]; size_t n; };
constexpr bool isV5(const BwmonRegs &r) { return r.pagePhys == kBwmonDdrRegs.pagePhys && r.baseOff == kBwmonDdrRegs.baseOff; }
FakeHw gHw[2] = {
    {&kBwmonLlccRegs, {0x10000u}, isV5(kBwmonLlccRegs), false, false, {}, {}, 0u},
    {&kBwmonDdrRegs, {0x20000u}, isV5(kBwmonDdrRegs), false, false, {}, {}, 0u},
};
FakeHw &hwFor(uintptr_t base) {
    for (auto &hw : gHw) if (base == hw.map.va + hw.r->baseOff) return hw;
    assert(false); return gHw[0];
}
IOMemoryMap *mapLlccMmio(uint64_t phys, size_t bytes, bool writeable) {
    assert(bytes == 0x1000u && writeable);
    for (auto &hw : gHw) if (phys == hw.r->pagePhys) return &hw.map;
    assert(false); return nullptr;
}
uint32_t rd32(uintptr_t base, uint32_t reg) {
    FakeHw &hw = hwFor(base); assert((reg & 3u) == 0u && reg < sizeof(hw.regs));
    return hw.regs[reg / 4u];
}
void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    FakeHw &hw = hwFor(base); assert((reg & 3u) == 0u && reg < sizeof(hw.regs) && hw.n < 64u);
    hw.log[hw.n++] = {reg, val}; hw.regs[reg / 4u] = val;
    if (reg == hw.r->irqClear) hw.irqL = hw.v5 && val != 0u;
    if (reg == hw.r->clear) {
        if (val != 0u) for (unsigned z = 0u; z < 4u; ++z) hw.regs[(hw.r->zoneMax0 + 4u * z) / 4u] = 0u;
        hw.clrL = hw.v5 && val != 0u;
    }
}
void setZone(FakeHw &hw, unsigned z, uint32_t v) {
    assert(z < 4u); if (!hw.clrL) hw.regs[(hw.r->zoneMax0 + 4u * z) / 4u] = v;
}
void checkLog(FakeHw &hw, unsigned expIrq, unsigned expCnt) {
    const BwmonRegs &r = *hw.r;
    unsigned iq = 0u, cc = 0u; bool iqL = false, ccL = false, en = true;
    for (size_t i = 0; i < hw.n; ++i) {
        const auto &w = hw.log[i];
        if (w.reg == r.enable) { if (w.val) assert(!iqL && !ccL); en = w.val != 0u; }
        else if (w.reg == r.irqClear || w.reg == r.clear) {
            const bool isIrq = w.reg == r.irqClear;
            if (w.val) {
                assert(!en); (isIrq ? iq : cc)++;
                if (hw.v5) {
                    assert(i + 1 < hw.n && hw.log[i + 1].reg == w.reg && hw.log[i + 1].val == 0u);
                    (isIrq ? iqL : ccL) = true;
                }
            } else { assert(hw.v5 && (isIrq ? iqL : ccL)); (isIrq ? iqL : ccL) = false; }
        }
    }
    assert(iq == expIrq && cc == expCnt && !iqL && !ccL && en && !hw.irqL && !hw.clrL);
    hw.n = 0u;
}
int main() {
    BwmonState st[2];
    for (size_t i = 0; i < 2; ++i) {
        FakeHw &hw = gHw[i];
        initBwmon(st[i], *hw.r); assert(st[i].ready && st[i].stage == 3u);
        checkLog(hw, 1u, 1u);
        setZone(hw, 1u, 10u); assert(sampleBwmon(st[i], *hw.r) == 10u * kBwmonUnitMbps);
        checkLog(hw, 0u, 1u);
        resetBwmon(st[i], *hw.r); assert(st[i].lastMbps == 0u);
        checkLog(hw, 0u, 1u);
    }
    FakeHw &v5 = gHw[1]; BwmonState &s5 = st[1];
    setZone(v5, 2u, 0x8fffu);
    assert(sampleBwmon(s5, *v5.r) == 4095u * kBwmonUnitMbps && s5.peakMbps == 65520u);
    checkLog(v5, 0u, 1u);
    assert(sampleBwmon(s5, *v5.r) == 0u && s5.lastMbps == 0u && s5.peakMbps == 65520u);
    checkLog(v5, 0u, 1u);
    setZone(v5, 0u, 125u);
    assert(sampleBwmon(s5, *v5.r) == 125u * kBwmonUnitMbps && s5.lastMbps == 2000u && s5.peakMbps == 65520u);
    checkLog(v5, 0u, 1u);

    // A raw all-ones word is an unavailable MMIO read, not saturation.
    const unsigned valid = s5.samples;
    for (unsigned z = 0; z < 4; ++z) setZone(v5, z, UINT32_MAX);
    assert(!sampleBwmon(s5, *v5.r) && !s5.lastMbps && !v5.n && s5.samples == valid);
    setZone(gHw[0], 2, 250u);
    assert(sampleBwmon(st[0], *gHw[0].r) == 4000u);
    checkLog(gHw[0], 0u, 1u);
    // Flush the unknown window before attributing any bandwidth.
    setZone(v5, 2u, 4095u);
    assert(!sampleBwmon(s5, *v5.r) && s5.samples == valid);
    checkLog(v5, 0u, 1u);
    setZone(v5, 2u, UINT32_MAX);
    setZone(v5, 3u, 25u);
    assert(sampleBwmon(s5, *v5.r) == 400u && s5.samples == valid + 1u);
    checkLog(v5, 0u, 1u);

    v5.regs[v5.r->enable / 4] = UINT32_MAX;
    resetBwmon(s5, *v5.r);
    assert(!s5.lastMbps && !v5.n);
    v5.regs[v5.r->enable / 4] = 1u;
    resetBwmon(s5, *v5.r);
    checkLog(v5, 0u, 1u);
    setZone(v5, 0u, 4095u);
    assert(sampleBwmon(s5, *v5.r) == 65520u);
    checkLog(v5, 0u, 1u);
    for (auto &hw : gHw) {
        hw.map.va = 0;
        BwmonState missing;
        initBwmon(missing, *hw.r);
        assert(!missing.ready && !missing.map && missing.stage == 2u && !hw.n);
    }
}
""", preamble=preamble)

    def test_ddr_init_retry_disable_and_wake(self):
        self.run_cpp(REPLAY_GOVERNOR + r"""
int main() {
    using namespace TbPower;
    for (unsigned d = 0; d < kDomains; ++d) { setup(d); gDomain[d].usableRows = gLevels[d].count; }
    static unsigned calls;
    static DdrInitStatus nextStatus;
    static bool makeReady;
    onDdrInit = []() -> DdrInitStatus {
        assert(governor.held && !(sleepCycle() & 1u) && gDdrEnable && !gDdr.ready);
        ++calls;
        if (makeReady) gDdr.ready = true;
        return nextStatus;
    };
    auto step = [](ReplayGovernor &g, uint64_t ms) { overrideWaitNs = ms * kMs; g.tick(); };
    for (unsigned c = 0; c < kCpus; ++c) cpuBusyPm[c] = 800;

    // Disabled via gDdrEnable == 0: never initializes or votes.
    gDdr = {false, 0}; gDdrEnable = 0; calls = ddrSends = 0;
    {
        ReplayGovernor gov;
        for (int i = 0; i < 6; ++i) step(gov, 10000);
        assert(!calls && !gDdr.ready && !ddrSends && !gov.ddrInitAttempts && !gov.ddrDelayNs);
    }

    // 15s WCN exclusion + transient retries (1 retry, 2 retries, exhausted after 3 attempts).
    gDdrEnable = 1;
    for (unsigned failCount : {1u, 2u, 3u}) {
        gDdr = {false, 0}; calls = ddrSends = 0;
        ReplayGovernor gov;
        for (unsigned a = 0; a < kDdrInitMaxAttempts; ++a) {
            step(gov, 14999);
            assert(calls == a && !gDdr.ready && !ddrSends);
            const bool succeed = (a == failCount);
            nextStatus = succeed ? DdrInitStatus::Ready : DdrInitStatus::Retry;
            makeReady = succeed;
            step(gov, a == 0 ? 1 : 20000);
            assert(calls == a + 1 && !gov.ddrDelayNs);
            if (succeed) {
                assert(gDdr.ready && gov.ddrInitAttempts == kDdrInitMaxAttempts && ddrSends == 1 && gDdr.curLevel > 0);
                break;
            }
            assert(!gDdr.ready && !ddrSends && gov.ddrInitAttempts == a + 1);
        }
        const unsigned callsAfter = calls;
        for (int i = 0; i < 4; ++i) step(gov, 15000);
        assert(calls == callsAfter);
        if (failCount == 3u) assert(!gDdr.ready && !ddrSends && gov.ddrInitAttempts == kDdrInitMaxAttempts);
        else assert(gDdr.ready && gDdr.curLevel > 0);
    }

    // Permanent failure (malformed DB / missing mandatory BCM) stops immediately without retry.
    for (bool retryFirst : {false, true}) {
        gDdr = {false, 0}; calls = ddrSends = 0;
        ReplayGovernor gov;
        if (retryFirst) {
            nextStatus = DdrInitStatus::Retry; makeReady = false;
            step(gov, 15000);
            assert(calls == 1 && gov.ddrInitAttempts == 1 && !gDdr.ready && !ddrSends);
        }
        nextStatus = DdrInitStatus::Failed; makeReady = false;
        step(gov, 15000);
        assert(calls == (retryFirst ? 2u : 1u) && gov.ddrInitAttempts == kDdrInitMaxAttempts && !gDdr.ready && !ddrSends);
        for (int i = 0; i < 4; ++i) step(gov, 15000);
        assert(calls == (retryFirst ? 2u : 1u) && !gDdr.ready && !ddrSends);
    }

    // Sleep/wake: sleep time does not advance the 15s delay, parked ticks never init/vote,
    // and resume completes the remaining awake delay before retrying.
    gDdr = {false, 0}; calls = ddrSends = 0;
    {
        ReplayGovernor gov;
        step(gov, 10000);
        assert(!calls && gov.ddrDelayNs == 10000 * kMs);
        tb710fu_cpu_sleep_prepare();
        assert(gSleepSavedDdr == -1 && !ddrSends);
        nowNs += 30000 * kMs;
        step(gov, 15000);
        assert(!calls && gov.ddrDelayNs == 10000 * kMs && !ddrSends);
        tb710fu_cpu_sleep_resume();
        assert(!ddrSends);
        step(gov, 1);
        assert(!calls && gov.ddrDelayNs == 10000 * kMs && !ddrSends);
        step(gov, 4999);
        assert(!calls && !ddrSends);
        nextStatus = DdrInitStatus::Retry; makeReady = false;
        step(gov, 1);
        assert(calls == 1 && gov.ddrInitAttempts == 1 && !gov.ddrDelayNs && !gDdr.ready && !ddrSends);
        step(gov, 5000);
        tb710fu_cpu_sleep_prepare();
        nowNs += 30000 * kMs;
        tb710fu_cpu_sleep_resume();
        step(gov, 1);
        assert(calls == 1 && gov.ddrDelayNs == 5000 * kMs);
        step(gov, 9999);
        assert(calls == 1 && !ddrSends);
        nextStatus = DdrInitStatus::Ready; makeReady = true;
        step(gov, 1);
        assert(calls == 2 && gDdr.ready && ddrSends == 1 && gDdr.curLevel > 0);
    }
}
""")

    def test_init_cpu_ddr_voter_real(self):
        qcom_c = (PACKAGE / "Tb710fuA750" / "QcomRpmh.c").read_text(encoding="utf-8")
        rsc_fn = qcom_c[qcom_c.index("QcomRscLayout qcom_rsc_layout"):qcom_c.index("#define MSGID_WRITE_RESPONSE")]
        rsc_fn = rsc_fn.replace("(QcomRscLayout){", "QcomRscLayout{")
        self.run_cpp(r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "Tb710fuA750/QcomRpmh.h"
extern "C" {
""" + rsc_fn + r"""
}
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2 };
struct FakeRange { bool failWith, failMap, zeroVa; uint64_t len; uintptr_t va; };
static FakeRange gDbCfg, gRscCfg;
static int gLiveMem, gLiveMaps, gLiveAllocs, gAllocCalls, gMmioReads;
static bool gFailAlloc;
static uint8_t gDbBuf[0x20000];
static uint32_t gRscRegs[0x4000];
struct IOMemoryMap {
    uintptr_t va; uint64_t len;
    uintptr_t getVirtualAddress() { return va; }
    uint64_t getLength() { return len; }
    void release() { --gLiveMaps; delete this; }
};
struct IODeviceMemory {
    FakeRange *cfg;
    static IODeviceMemory *withRange(uint64_t phys, uint64_t) {
        assert(phys == 0x81c60000ULL || phys == 0x17a20000ULL);
        FakeRange *c = (phys == 0x81c60000ULL) ? &gDbCfg : &gRscCfg;
        if (c->failWith) return nullptr;
        ++gLiveMem;
        return new IODeviceMemory{c};
    }
    IOMemoryMap *map(unsigned) {
        if (cfg->failMap) return nullptr;
        ++gLiveMaps;
        return new IOMemoryMap{cfg->zeroVa ? 0 : cfg->va, cfg->len};
    }
    void release() { --gLiveMem; delete this; }
};
static void *IOMallocData(size_t n) {
    ++gAllocCalls;
    if (gFailAlloc) return nullptr;
    ++gLiveAllocs;
    return new uint8_t[n];
}
static void IOFreeData(void *p, size_t) { --gLiveAllocs; delete[] static_cast<uint8_t *>(p); }
static uint32_t rd32(uintptr_t base, uint32_t reg) {
    assert(base != 0);
    ++gMmioReads;
    uint32_t v = 0;
    memcpy(&v, reinterpret_cast<const uint8_t *>(base) + reg, 4);
    return v;
}
""" + section("constexpr uint64_t kRscBase", "constexpr uint32_t kRscTcs") + section(
    "constexpr uint64_t kCmdDbBase", "constexpr uint32_t kSustainedAvgPm"
) + section("enum class DdrInitStatus", "unsigned gDdrEnable = 1;") + section(
    "inline uint16_t le16p(", "bool sendCpuDdrVote("
) + r"""
static void put16(uint8_t *p, uint16_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, static_cast<uint16_t>(v)); put16(p + 2, static_cast<uint16_t>(v >> 16)); }
static void makeDb(bool badMagic, bool withMc0, bool withAcv) {
    memset(gDbBuf, 0, sizeof gDbBuf);
    put32(gDbBuf + 4, badMagic ? 0xdeadbeefu : QCOM_CMD_DB_MAGIC);
    put16(gDbBuf + 8, 5); put16(gDbBuf + 10, 0); put16(gDbBuf + 12, 128);
    put16(gDbBuf + 14, static_cast<uint16_t>(1u + (withMc0 ? 1u : 0u) + (withAcv ? 1u : 0u)));
    auto add = [&](unsigned idx, const char *name, uint32_t addr, uint32_t unit, uint16_t w, uint8_t vcd) {
        uint8_t *e = gDbBuf + 144 + 24 * idx, *a = gDbBuf + 272 + 8 * idx;
        memcpy(e, name, strlen(name)); put32(e + 16, addr); put16(e + 20, 8); put16(e + 22, static_cast<uint16_t>(8 * idx));
        put32(a, unit); put16(a + 4, w); a[6] = vcd;
    };
    add(0, "SH0", 0x30000, 1000, 16, 1);
    if (withMc0) add(1, "MC0", 0x30004, 1000, 4, 2);
    if (withAcv) add(withMc0 ? 2 : 1, "ACV", 0x30008, 0, 0, 3);
}
static void reset() {
    if (gDdr.rscMap) gDdr.rscMap->release();
    gDdr = {};
    gDbCfg = {false, false, false, kCmdDbSize, reinterpret_cast<uintptr_t>(gDbBuf)};
    gRscCfg = {false, false, false, kRscSize, reinterpret_cast<uintptr_t>(gRscRegs)};
    gFailAlloc = false; gAllocCalls = gMmioReads = 0; gRscRegs[0] = 0x00030000u;
    makeDb(false, true, true);
}
int main() {
    auto checkClean = [] {
        assert(!gDdr.ready && !gDdr.rscMap && !gDdr.rscVa && !gLiveMem && !gLiveMaps && !gLiveAllocs);
    };
    for (int k = 0; k < 5; ++k) {
        reset();
        if (k == 0) gDbCfg.failWith = true; else if (k == 1) gDbCfg.failMap = true;
        else if (k == 2) gDbCfg.zeroVa = true; else if (k == 3) gDbCfg.len = kCmdDbSize - 4;
        else gFailAlloc = true;
        assert(initCpuDdrVoter() == DdrInitStatus::Retry && !gMmioReads && !gDdr.count);
        assert(gAllocCalls == (k == 4 ? 1 : 0));
        checkClean();
    }
    for (bool badMagic : {true, false}) {
        reset(); makeDb(badMagic, false, true);
        assert(initCpuDdrVoter() == DdrInitStatus::Failed && !gDdr.count);
        checkClean();
    }
    for (int k = 0; k < 5; ++k) {
        reset();
        if (k == 0) gRscCfg.failWith = true; else if (k == 1) gRscCfg.failMap = true;
        else if (k == 2) gRscCfg.zeroVa = true; else if (k == 3) gRscCfg.len = kRscSize - 4;
        else gRscRegs[0] = UINT32_MAX;
        assert(initCpuDdrVoter() == DdrInitStatus::Retry && gDdr.count == 3 && !gDdr.layout.tcs_stride);
        assert(gMmioReads == static_cast<int>(kCmdDbSize / 4u) + (k == 4 ? 1 : 0));
        checkClean();
        gRscCfg = {false, false, false, kRscSize, reinterpret_cast<uintptr_t>(gRscRegs)};
        gRscRegs[0] = (k == 4) ? 0u : 0x00030000u;
        gAllocCalls = gMmioReads = 0;
        assert(initCpuDdrVoter() == DdrInitStatus::Ready && gDdr.ready && gDdr.rscMap && gDdr.rscVa);
        assert(gLiveMaps == 1 && !gLiveMem && !gLiveAllocs && !gAllocCalls && gMmioReads == 1);
        assert(gDdr.layout.cmd_stride == (k == 4 ? 20u : 24u) && gDdr.sh0.addr == 0x30000 && gDdr.mc0.addr == 0x30004);
        assert(initCpuDdrVoter() == DdrInitStatus::Ready && gLiveMaps == 1 && gMmioReads == 1);
    }
    for (bool withAcv : {true, false}) {
        reset(); makeDb(false, true, withAcv);
        assert(initCpuDdrVoter() == DdrInitStatus::Ready && gDdr.count == (withAcv ? 3u : 2u));
        assert(gDdr.addrs[0] == 0x30000 && gDdr.addrs[1] == 0x30004);
        assert(gDdr.words[0][0] == 0x40000000u && gDdr.words[0][1] == 0x40000000u);
        assert(gDdr.words[9][0] == 0x6fffffffu && gDdr.words[9][1] == 0x6fffffffu);
        assert(gDdr.words[5][2] == (withAcv ? 0x60000000u : 0u));
        assert(gDdr.words[6][2] == (withAcv ? 0x60000004u : 0u));
    }
    reset(); assert(!gLiveMaps);
}
""", preamble="")


if __name__ == "__main__":
    unittest.main()
