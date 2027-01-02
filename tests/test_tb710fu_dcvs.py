# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the real A750 worker, PM calls and governor wait through timed samples."""
from pathlib import Path
import runpy
import unittest


FIXTURE = runpy.run_path(str(Path(__file__).with_name("test_tb710fu_a750.py")))
PACKAGE = FIXTURE["PACKAGE"]


def worker(gpu, cpu):
    def part(source, start, stop):
        i = source.index(start)
        return source[i:source.index(stop, i)]

    return "\n".join([
        r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "Tb710fuPowerPolicy.h"
#include "Tb710fuA750/Tb710fuA750DcvsSource.h"
using wait_result_t = int;
using event_t = void *;
enum { AdrenoHfiSuccess, THREAD_WAITING, THREAD_UNINT, NSEC_PER_MSEC,
       THREAD_AWAKENED, THREAD_CONTINUE_NULL };
uint32_t native_gpu_dcvs[4];
bool gGraphicsLive = true;
""",
        part(cpu, "uint64_t gInteractionStart =", "struct sysctl_oid gPowerModeOid"),
        part(cpu, 'extern "C" int tb710fu_latency_policy(void) {', 'extern "C" void tb710fu_cpu_sleep_prepare('),
        part(gpu, "uint32_t gDcvsState =", "struct GpuLlccSliceState"),
        part(gpu, "static volatile uint32_t gGpuResetting", "IOReturn gpuRestartHandler"),
        r"""
struct Stop {};
struct Tick {
    unsigned wait, blocked, level, busy, smooth, render;
};
enum Fault { NoFault, CounterFault, VoteFault, ParkVoteFault, HfiDown };
struct Device {
    Tick ticks[96];
    unsigned pos, limit, level, busyPct, submits, retired, stalls, temperatures, wakeups;
    uint32_t counter;
    uint64_t now, touchMach;
    int mode, temp;
    bool dark, dpActive, unknown, badTemp, terminated;
    Fault fault;
    void (*onBlock)();
    void (*onVote)(unsigned);
    void (*onEnqueue)();
    void (*onFence)();
} s;
struct IOMemoryMap { uintptr_t getVirtualAddress() { return 1; } void release() {} } map;
IOMemoryMap *mapMmio(uint64_t, int) { return &map; }
int current_thread() { return 1; }
void thread_terminate(int) { assert(s.fault != NoFault); s.terminated = true; }
void IOSleep(unsigned ms) { assert(ms == 2); ++s.stalls; }
bool hfiHealthy() { return s.fault != HfiDown; }
int hfiCoreRead32(unsigned reg, uint32_t &v) {
    if (reg == 0x1f844u && s.fault == CounterFault) return 1;
    v = reg == 0x1f844u ? s.counter : 1;
    return 0;
}
int hfiCoreWrite32(unsigned, uint32_t) { assert(false); return 1; }
unsigned hfiExchange(unsigned, const uint32_t *, unsigned, uint32_t &, uint32_t &) {
    assert(false); return 1;
}
bool sendDcvsVote(unsigned level) {
    assert(level && level <= 12);
    if (s.fault == VoteFault && level > 1) return false;
    if (s.fault == ParkVoteFault && level == 1) return false;
    s.level = level;
    if (s.onVote) s.onVote(level);
    return true;
}
bool native_adreno_fences(uint32_t *sub, uint32_t *ret) {
    if (s.onFence) s.onFence();
    if (s.unknown) return false;
    *sub = s.submits;
    *ret = s.retired;
    return true;
}
void PE_parse_boot_argn(const char *, unsigned *out, unsigned) { *out = 1; }
int tb710fu_power_mode() { return s.mode; }
bool readGpuTemperature(uintptr_t, int &t) {
    ++s.temperatures;
    t = s.temp;
    return !s.badTemp;
}
uint64_t mach_absolute_time() { return s.now; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
extern "C" uint64_t tb710fu_touch_last_mach() { return s.touchMach; }
constexpr unsigned kDomains = 4;
uint32_t gCurBusyPm[kDomains];
unsigned gFrameMs = 250;
""",
        part(cpu, 'extern "C" bool tb710fu_cpu_frame_idle(void) {', 'extern "C" int tb710fu_power_mode(void) {'),
        r"""
extern "C" bool tb710fu_backlight_is_off() { return s.dark; }
extern "C" bool tb710fu_dp_dpu_is_active() { return s.dpActive; }
void thread_wakeup(event_t) { ++s.wakeups; }
void clear_wait(int, int) { s.now += 1000; }
int assert_wait_timeout(event_t, int, unsigned ms, int) {
    if (s.pos == s.limit) throw Stop{};
    s.ticks[s.pos++] = {ms, 0, s.level, gDcvsBusy, gDcvsEwmaBusy, gDcvsActiveRender};
    if (s.onEnqueue) s.onEnqueue();
    return THREAD_WAITING;
}
void thread_block(int) {
    auto &t = s.ticks[s.pos - 1];
    t.blocked = t.wait;
    if (s.onBlock) s.onBlock();
    s.now += t.blocked * 1000000ull;
    s.counter += t.blocked * 192u * s.busyPct; // 19.2 MHz XO
}
""",
        part(cpu, "// The touch and display workloops", "void detectCpuDomains() {"),
        part(gpu, 'extern "C" void tb710fu_a750_job_submitted(void)',
             'extern "C" int tb710fu_a750_temp_deci_c(void)'),
        part(gpu, 'extern "C" bool sheng_sched_has_active_gpu_render(void)', "// ---- Stage 13:"),
        gpu[gpu.index('extern "C" void tb710fu_a750_sleep_prepare(void)\n{'):],
        r"""
void init(unsigned limit) {
    s = {};
    s.limit = limit;
    s.temp = 520;
    s.level = 1;
    s.now = 1000000000;
    gInteractionStart = gPolicyChanged = gDcvsDisplayWaitMach = 0;
    gDcvsForceLevel = gDcvsIdleArmed = gDcvsActiveRender = 0;
    gDcvsBusy = gDcvsEwmaBusy = 0;
    gDcvsBcl = 1;
    gDcvsSample = {};
}
void run() {
    try { dcvsWorker(nullptr, 0); } catch (Stop &) {}
    assert(s.pos == s.limit);
}
void submit(bool done) {
    ++s.submits;
    if (done) s.retired = s.submits;
    tb710fu_a750_job_submitted();
}
"""])


def replay(scenario):
    cpu = (PACKAGE / "Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")
    FIXTURE["run"](worker(FIXTURE["DRIVER"], cpu), scenario)


class DcvsTests(unittest.TestCase):
    def test_submit_during_idle_wait_registration(self):
        replay(r"""
int main() {
    init(5);
    s.onEnqueue = [] {
        if (s.pos == 2) {
            assert(gDcvsIdleArmed);
            submit(false); // same 19.2 MHz tick as the last fence snapshot
            assert(!gDcvsIdleArmed && gInteractionStart == s.now);
        }
    };
    s.onBlock = [] { s.busyPct = s.pos == 3 ? 100 : 0; };
    run();
    assert(s.ticks[1].wait == 32 && !s.ticks[1].blocked);
    assert(s.ticks[2].wait == 6 && s.ticks[3].level == 5);
}
""")

    def test_worker_exit_retires_the_render_hint(self):
        replay(r"""
int main() {
    for (Fault f : {CounterFault, VoteFault}) {
        init(5);
        s.busyPct = 100;
        s.onBlock = f == CounterFault
            ? +[] { if (s.pos == 5) s.fault = CounterFault; }
            : +[] { if (s.pos == 5) s.fault = VoteFault; };
        run();
        assert(s.ticks[4].render && s.ticks[4].smooth && s.ticks[4].busy == 100);
        assert(s.terminated && gDcvsState == 4 && !native_gpu_dcvs[0]);
        assert(!gDcvsSample.stamp && !gDcvsPeerThermal.sampleMach);
        assert(!sheng_sched_has_active_gpu_render() && !gDcvsBusy && !gDcvsEwmaBusy);
    }
}
""")

    def test_fence_races_and_aborted_park_history(self):
        replay(r"""
enum Case { Park, Reset, Blank, Saver };
Case edge;
bool raised;
int main() {
    for (Case c : {Park, Reset, Blank, Saver}) {
        edge = c;
        init(4);
        raised = false;
        s.onBlock = [] {
            if (s.pos == 2) submit(false);
            s.busyPct = s.pos == 3 ? 100 : 0;
        };
        s.onFence = [] {
            if (s.pos != 3) return;
            if (edge == Park) tb710fu_a750_sleep_prepare();
            if (edge == Reset) { discardDcvsHistory(); restartDcvsSampling(); }
            if (edge == Blank) s.dark = true;
            if (edge == Saver) s.mode = TbPower::Saver;
        };
        s.onVote = [](unsigned level) { if (s.pos == 3 && level > 1) raised = true; };
        run();
        assert(!raised);
        if (c == Park) tb710fu_a750_sleep_resume();
        gDcvsResample = 0;
    }
    static unsigned fresh;
    for (fresh = 0; fresh <= 2; ++fresh) {
        init(5);
        s.mode = TbPower::Performance;
        s.onBlock = [] {
            if (s.pos != 2) return;
            submit(true); submit(true);
            tb710fu_a750_sleep_prepare();
            tb710fu_a750_sleep_resume();
            for (unsigned j = 0; j < fresh; ++j) submit(true);
        };
        run();
        assert(s.ticks[3].level == (fresh == 2 ? 6u : 1u));
    }
}
""")

    def test_finished_burst_preserves_next_frame_and_thermal_cadence(self):
        replay(r"""
int main() {
    for (int mode : {0, 2}) {
        init(5);
        s.mode = mode;
        s.onBlock = [] {
            if (s.pos == 2) {
                assert(gDcvsIdleArmed);
                s.ticks[1].blocked = 12;
                submit(false);
            }
            if (s.pos == 3) {
                s.busyPct = 10;
                s.retired = s.submits;
            }
            if (s.pos == 4) submit(true);
            if (s.pos == 5) assert(s.temperatures == 1);
        };
        run();
        assert(s.ticks[2].wait == 6 && s.ticks[3].wait == 10);
        assert(s.ticks[3].level == 1 && s.ticks[4].level == (mode ? 6u : 4u));
    }
}
""")

    def test_lit_train_only_accelerates_the_fresh_follow_up(self):
        replay(r"""
enum Case { Normal, Single, Stream, Saver, Hot, Disabled, Dark, Park, Failed, Late };
Case scenario;
void follow() {
    if (s.pos == 2) {
        s.ticks[1].blocked = 12;
        submit(true);
    }
    if (s.pos == 3) {
        s.ticks[2].blocked = scenario == Late ? 120 : 100;
        if (scenario == Hot) s.temp = 940;
        if (scenario == Disabled) gDcvsBcl = 2;
        if (scenario == Dark) s.dark = true;
        if (scenario == Failed) s.badTemp = true;
        if (scenario == Park) { tb710fu_a750_sleep_prepare(); tb710fu_a750_sleep_resume(); }
        if (scenario != Single) submit(true);
    }
    if (scenario == Stream && s.pos >= 4) submit(true);
}
int main() {
    for (Case c : {Normal, Single, Stream, Saver, Hot, Disabled, Dark, Park, Failed, Late}) {
        init(45);
        s.onBlock = follow;
        scenario = c;
        if (c == Saver) s.mode = TbPower::Saver;
        run();
        assert(s.ticks[2].level == 1);
        if (c == Normal || c == Stream) assert(s.ticks[3].level == 4);
        else assert(s.ticks[3].level == 1);
        if (c == Stream) assert(s.ticks[44].level <= 2);
        if (c == Normal || c == Single) assert(s.ticks[44].level == 1);
        for (unsigned i = 0; i < s.limit; ++i) assert(!s.ticks[i].render);
    }
}
""")

    def test_early_vote_expires_and_requires_a_valid_lit_sample(self):
        replay(r"""
enum Case { Pair, Single, Dark, Hot, Saver, Invalid, Disabled, Forced, Stream, Park };
Case scenario;
void workload() {
    if (s.pos == 2) {
        s.ticks[1].blocked = 60;
        if (scenario == Dark) s.dark = true;
        if (scenario == Hot) s.temp = 940;
        if (scenario == Invalid) s.badTemp = true;
        if (scenario == Disabled) gDcvsBcl = 2;
        if (scenario == Forced) gDcvsForceLevel = 1;
        submit(true);
    }
    if (s.pos == 3 && scenario == Park) {
        tb710fu_a750_sleep_prepare();
        tb710fu_a750_sleep_resume();
    }
    if (s.pos == 3 && scenario == Pair) {
        s.ticks[2].blocked = 100;
        submit(true);
    }
    if (s.pos >= 3 && scenario == Stream) submit(true);
}
int main() {
    for (int mask = 0; mask <= TbPower::LatencyMask; ++mask)
    for (Case c : {Pair, Single, Dark, Hot, Saver, Invalid, Disabled, Forced, Stream, Park}) {
        init(45);
        scenario = c;
        gLatencyPolicy = mask;
        if (c == Saver) s.mode = TbPower::Saver;
        s.onBlock = workload;
        run();
        const bool early = mask & TbPower::EarlyGpuVote;
        const bool eligible = c == Pair || c == Single || c == Stream || c == Park;
        assert(s.ticks[2].level == (early && eligible ? 4u : 1u));
        if (c == Pair || c == Stream) assert(s.ticks[3].level == (early ? 6u : 4u));
        assert(s.ticks[44].level <= (c == Stream ? 2u : 1u));
        for (unsigned i = 0; i < s.limit; ++i) assert(!s.ticks[i].render);
    }
}
""")

    def test_first_busy_window_after_idle(self):
        replay(r"""
enum Case { Heavy, Retired, Finished, Unknown, Unlocked, NoBcl, Forced, Hot,
            BadSample, Dark, DpOnly, DpOff, DpCancelled, Cancelled, ChangeMode, Short, Delayed };
Case scenario;
unsigned load;
void edge() {
    auto &tick = s.ticks[s.pos - 1];
    if (s.pos == 2) {
        assert(gDcvsIdleArmed);
        tick.blocked = 12;
        if (scenario == NoBcl) gDcvsBcl = 2;
        if (scenario == Forced) gDcvsForceLevel = 3;
        if (scenario == Dark) s.dark = true;
        if (scenario == DpOff) s.dpActive = false;
        if (scenario == Unknown || scenario == Unlocked) s.unknown = true;
        submit(scenario == Retired);
    } else if (s.pos == 3) {
        s.busyPct = load;
        if (scenario == Finished) s.retired = s.submits;
        if (scenario == Unlocked) s.unknown = false;
        if (scenario == Hot) s.temp = 940;
        if (scenario == BadSample) s.badTemp = true;
        if (scenario == Cancelled) s.dark = true;
        if (scenario == DpCancelled) s.dpActive = false;
        if (scenario == ChangeMode) s.mode = TbPower::Performance;
        if (scenario == Short) tick.blocked = 1;
        if (scenario == Delayed) tick.blocked = 16;
    } else if (s.pos == 4) {
        s.busyPct = 0;
        s.retired = s.submits;
    }
}
void check(Case c, unsigned busy, unsigned follow, unsigned level, int mode = TbPower::Balanced) {
    init(5);
    s.mode = mode;
    if (c == DpOnly || c == DpOff || c == DpCancelled) s.dark = s.dpActive = true;
    scenario = c;
    load = busy;
    s.onBlock = edge;
    run();
    assert(s.ticks[2].wait == follow && s.ticks[3].level == level);
    if (c == Heavy || c == DpOnly) assert(s.ticks[3].wait == 16); // no recurring 6 ms timer
    if (c == DpOnly) assert(s.wakeups == 1);
    if (c == DpOff) assert(!s.wakeups);
}
int main() {
    check(Heavy, 100, 6, 5);
    check(Heavy, 90, 6, 5, TbPower::Performance);
    check(Heavy, 89, 6, 2);
    check(Heavy, 76, 6, 2);
    check(Heavy, 75, 6, 1);
    check(Heavy, 100, 16, 1, TbPower::Saver);
    check(Retired, 0, 16, 1);
    check(Finished, 100, 6, 1);
    check(Unknown, 100, 6, 1);
    check(Unlocked, 100, 6, 5);
    check(NoBcl, 100, 16, 1);
    check(Forced, 100, 16, 3);
    check(Hot, 100, 6, 1);
    check(BadSample, 100, 6, 1);
    check(Dark, 100, 250, 1);
    check(DpOnly, 100, 6, 5);
    check(DpOff, 100, 250, 1);
    check(DpCancelled, 100, 6, 1);
    check(Cancelled, 100, 6, 1);
    check(ChangeMode, 100, 6, 1);
    check(Short, 100, 6, 1);
    check(Delayed, 100, 6, 1);
}
""")

    def test_dark_queue_must_be_proven_idle(self):
        replay(r"""
enum Case { Quiet, StillBusy, Outstanding, Unknown, Changed, Forced, Hot, Invalid, Lit, DpActive };
Case scenario;
void darkEdge() {
    if (s.pos == 25) {
        s.dark = scenario != Lit;
        if (scenario == DpActive) s.dpActive = true;
        s.busyPct = scenario == StillBusy ? 100 : 0;
        if (scenario == Outstanding || scenario == Changed) submit(scenario == Changed);
        if (scenario == Unknown) s.unknown = true;
        if (scenario == Forced || scenario == Hot || scenario == Invalid) gDcvsForceLevel = 6;
        if (scenario == Hot) s.temp = 940;
        if (scenario == Invalid) s.badTemp = true;
    }
    if (s.pos == 26) {
        s.busyPct = 0;
        s.retired = s.submits;
        s.unknown = false;
    }
}
int main() {
    for (int m : {0, 1, 2}) {
        for (Case c : {Quiet, StillBusy, Outstanding, Unknown, Changed, Forced, Hot, Invalid, Lit, DpActive}) {
            scenario = c;
            init(32);
            s.mode = m;
            s.busyPct = 100;
            s.onBlock = darkEdge;
            run();
            const auto &before = s.ticks[24], &first = s.ticks[25];
            assert(before.level == (m == TbPower::Saver ? 8u : 12u) && before.render);
            if (c == Quiet) {
                assert(first.level == 1 && !first.smooth && !first.render && first.wait == 1000);
            } else if (c == Forced) {
                assert(first.level == 6 && first.wait == 16);
            } else if (c == Invalid || c == Hot) {
                assert(s.ticks[30].level == 1);
            } else if (c == Lit || c == DpActive) {
                assert(first.level > 1 && first.render && first.wait != 1000);
            } else {
                assert(first.level > 1 && first.render && first.wait == 32);
                assert(s.ticks[27].level == 1 && !s.ticks[27].render && s.ticks[27].wait == 1000);
            }
        }
    }
    init(4);
    s.unknown = s.dark = true;
    run();
    assert(s.ticks[1].wait == 250 && !s.ticks[1].render);
    for (unsigned pct : {1u, 2u, 3u, 20u}) {
        init(32);
        s.dark = true;
        s.busyPct = pct;
        run();
        for (unsigned i = 1; i < 32; ++i)
            assert(s.ticks[i].level == 1 && s.ticks[i].wait == (pct < 3 ? 1000u : 250u));
    }
    // DP alone with internal panel off ramps normally; disabling DP restores
    // dark limits, and system sleep still parks even while DP stays active.
    init(28);
    s.dark = s.dpActive = true;
    s.busyPct = 100;
    s.onBlock = [] {
        if (s.pos == 25) { s.dpActive = false; s.busyPct = 0; }
    };
    run();
    assert(s.ticks[24].level == 12u && s.ticks[24].render && s.ticks[24].smooth);
    assert(s.ticks[25].level == 1u && !s.ticks[25].render && !s.ticks[25].smooth && s.ticks[25].wait == 1000u);

    init(8);
    s.dark = s.dpActive = true;
    s.busyPct = 100;
    s.onBlock = [] {
        if (s.pos == 5) tb710fu_a750_sleep_prepare();
    };
    s.onEnqueue = [] {
        if (s.pos == 6) {
            assert((gpuSleepCycle() & 1u) && gGpuSleepAck == gpuSleepCycle());
            assert(!gDcvsActiveRender && !gDcvsIdleArmed && s.level == 1u);
            const unsigned w = s.wakeups;
            submit(false);
            assert(s.wakeups == w);
            tb710fu_a750_sleep_resume();
            s.retired = s.submits;
        }
    };
    run();
    assert(s.ticks[4].level > 1u && s.ticks[4].render);
    assert(s.ticks[5].wait == 2000u && s.ticks[5].level == 1u && !s.ticks[5].render);
    assert(!(gpuSleepCycle() & 1u));
}
""")

    def test_reset_rebases_the_busy_counter_and_rechecks_temperature(self):
        replay(r"""
int main() {
    init(10);
    s.busyPct = 100;
    s.onBlock = [] {
        if (s.pos == 5) { gGpuResetting = 1; discardDcvsHistory(); }
        if (s.pos == 6) {
            gGpuResetting = 0;
            s.counter = 0;
            s.busyPct = 0;
            s.temp = 940;
            restartDcvsSampling();
        }
    };
    run();
    assert(s.ticks[4].level > 1 && s.ticks[4].render);
    assert(!s.ticks[6].render && s.ticks[6].wait == 6);
    assert(s.ticks[7].level == 1 && !s.ticks[7].busy && !s.ticks[7].smooth);
    assert(!gDcvsPeerThermal.sampleMach);
}
""")

    def test_park_ack_and_restart_at_wait_registration(self):
        replay(r"""
int main() {
    init(12);
    s.busyPct = 100;
    s.onBlock = [] {
        if (s.pos == 5) tb710fu_a750_sleep_prepare();
    };
    s.onEnqueue = [] {
        if (s.pos == 6) {
            assert(gpuSleepCycle() == 1 && gGpuSleepAck == 1);
            assert(!gDcvsActiveRender && !gDcvsSample.stamp && !gDcvsPeerThermal.sampleMach);
            tb710fu_a750_sleep_resume();
            tb710fu_a750_sleep_resume();
            assert(gpuSleepCycle() == 2);
            s.counter = 0;
            s.busyPct = 0;
        }
        if (s.pos == 9) {
            assert(gDcvsSample.stamp && !gDcvsBusy && !gDcvsActiveRender);
            const unsigned before = s.stalls;
            tb710fu_a750_sleep_prepare();
            // No worker has run yet. The first cycle cannot acknowledge this one.
            assert(gpuSleepCycle() == 3 && s.stalls == before + 20);
        }
        if (s.pos == 10) {
            assert(gGpuSleepAck == 3);
            tb710fu_a750_sleep_resume();
        }
    };
    run();
    assert(s.ticks[5].wait == 2000 && !s.ticks[5].blocked);
    assert(s.ticks[6].wait == 6 && s.ticks[6].blocked == 6);
    assert(!s.ticks[8].blocked && !s.ticks[9].blocked);
    assert(gpuSleepCycle() == 4 && !gDcvsResample && s.temperatures >= 3);
}
""")

    def test_no_park_ack_on_failed_downvote_or_unhealthy_hfi(self):
        replay(r"""
int main() {
    static Fault injection;
    for (Fault failure : {ParkVoteFault, HfiDown}) {
        init(10);
        injection = failure;
        s.busyPct = 100;
        gGpuSleepCycle = gGpuSleepAck = 0;
        s.onBlock = [] {
            if (s.pos != 5) return;
            assert(s.level > 1);
            s.fault = injection;
            tb710fu_a750_sleep_prepare();
        };
        s.onEnqueue = [] {
            if (s.pos != 6) return;
            assert(s.level > 1 && gpuSleepCycle() == 1 && !gGpuSleepAck);
            assert(!tb710fu_a750_sleep_ready());
            s.fault = NoFault;
            tb710fu_a750_sleep_resume();
        };
        run();
        assert(gpuSleepCycle() == 2 && !s.terminated);
    }
}
""")

    def test_park_requires_retired_fences_and_an_unchanged_submit_cursor(self):
        replay(r"""
int main() {
    enum Edge { Drained, Unknown, Busy, Late };
    static Edge edge;
    for (Edge e : {Drained, Unknown, Busy, Late}) {
        init(8); edge = e;
        s.onBlock = [] {
            if (s.pos != 4) return;
            assert(!tb710fu_a750_sleep_ready());
            s.unknown = edge == Unknown;
            submit(edge != Busy);
            tb710fu_a750_sleep_prepare();
        };
        s.onEnqueue = [] {
            if (s.pos != 5) return;
            assert(gGpuSleepAck == gpuSleepCycle());
            assert(tb710fu_a750_sleep_ready() == (edge == Drained || edge == Late));
            if (edge == Late) submit(true);
            assert(tb710fu_a750_sleep_ready() == (edge == Drained));
            gGpuResetting = 1;
            assert(!tb710fu_a750_sleep_ready());
            gGpuResetting = 0;
            tb710fu_a750_sleep_resume();
            assert(!tb710fu_a750_sleep_ready());
        };
        run();
    }
}
""")

    def test_cancel_during_park(self):
        replay(r"""
int main() {
    init(10);
    s.busyPct = 100;
    s.onBlock = [] {
        if (s.pos == 6) tb710fu_a750_sleep_prepare();
    };
    s.onVote = [](unsigned level) {
        if (s.pos == 6 && level == 1) {
            s.now += 1000;
            tb710fu_a750_sleep_resume();
            s.now += 1000; // the worker is still finishing its old tick
            s.counter = 0;
            s.busyPct = 0;
        }
    };
    run();
    assert(s.ticks[5].level > 1 && s.ticks[6].level == 1);
    assert(!s.ticks[6].blocked && !s.ticks[6].render);
    assert(!gGpuSleepAck);
    assert(s.ticks[7].wait == 6 && !s.ticks[8].busy && !s.ticks[8].smooth);
}
""")

    def test_lit_quiet_wait_extension_and_exclusions(self):
        replay(r"""
enum Case { Warm, Busy, Unknown, Forced, NoBcl, BadTemp };
Case scenario;
int warmTemp;
int main() {
    for (int mode : {TbPower::Balanced, TbPower::Saver, TbPower::Performance}) {
        init(7);
        s.mode = mode;
        run();
        const unsigned base = TbPower::policies[mode].idleGpuMs;
        const unsigned deep = mode == TbPower::Balanced ? 64u : (mode == TbPower::Saver ? 96u : base);
        const unsigned first = mode == TbPower::Saver ? 3u : 4u;
        assert(s.ticks[0].wait == 16u);
        for (unsigned i = 1; i < first; ++i) assert(s.ticks[i].wait == base);
        for (unsigned i = first; i < 7; ++i) assert(s.ticks[i].wait == deep);
        assert(gDcvsPeerThermal.ready(s.now, 128000000ull));
        assert(s.ticks[6].level == 1u && !s.ticks[6].render);
    }
    init(10);
    s.mode = TbPower::Balanced;
    s.onBlock = [] {
        if (s.pos == 5) s.mode = TbPower::Saver;
        if (s.pos == 7) s.mode = TbPower::Balanced;
    };
    run();
    assert(s.ticks[4].wait == 64u && s.ticks[5].wait == 64u && s.ticks[6].wait == 96u);
    assert(s.ticks[7].wait == 32u && s.ticks[8].wait == 32u && s.ticks[9].wait == 64u);
    init(12);
    s.mode = TbPower::Balanced;
    s.onBlock = [] {
        if (s.pos != 5) return;
        assert(s.ticks[4].wait == 64u);
        tb710fu_a750_sleep_prepare();
    };
    s.onEnqueue = [] {
        if (s.pos != 6) return;
        assert(gpuSleepCycle() == 1u && gGpuSleepAck == 1u);
        tb710fu_a750_sleep_resume();
    };
    run();
    assert(s.ticks[5].wait == 2000u && !s.ticks[5].blocked && s.ticks[6].wait == 6u && s.ticks[7].wait == 16u);
    assert(s.ticks[8].wait == 32u && s.ticks[9].wait == 32u && s.ticks[10].wait == 32u && s.ticks[11].wait == 64u);
    for (int mode : {TbPower::Balanced, TbPower::Saver}) {
        const unsigned base = TbPower::policies[mode].idleGpuMs;
        warmTemp = TbPower::thermalPolicy(mode).gpuSoftTemp - 30;
        for (Case c : {Warm, Busy, Unknown, Forced, NoBcl, BadTemp}) {
            init(8);
            s.mode = mode;
            scenario = c;
            s.onBlock = [] {
                if (s.pos != 1) return;
                if (scenario == Warm) s.temp = warmTemp;
                if (scenario == Busy) s.busyPct = 1;
                if (scenario == Unknown) s.unknown = true;
                if (scenario == Forced) gDcvsForceLevel = 1;
                if (scenario == NoBcl) gDcvsBcl = 2;
                if (scenario == BadTemp) s.badTemp = true;
            };
            run();
            const unsigned expect = (c == Warm || c == Busy) ? base : (c == NoBcl ? 40u : 16u);
            if (c == BadTemp) assert(s.ticks[1].wait == base);
            for (unsigned i = (c == BadTemp ? 2u : 1u); i < 8; ++i) assert(s.ticks[i].wait == expect);
        }
    }
}
""")

    def test_lit_quiet_wait_wakeups(self):
        replay(r"""
int main() {
    init(9);
    s.mode = TbPower::Balanced;
    s.onBlock = [] {
        if (s.pos == 6) {
            assert(s.ticks[5].wait == 64u && gDcvsIdleArmed);
            const unsigned w = s.wakeups;
            s.ticks[5].blocked = 12;
            submit(false);
            assert(s.wakeups > w && !gDcvsIdleArmed);
        } else if (s.pos == 7) s.busyPct = 100;
    };
    run();
    assert(s.ticks[6].wait == 2u && s.ticks[7].wait == 4u && s.ticks[7].level == 6u &&
           s.ticks[8].wait == 16u && s.ticks[8].level == 9u);
    for (int mode : {TbPower::Balanced, TbPower::Saver}) {
        init(8);
        s.mode = mode;
        s.onBlock = [] {
            if (s.pos == 6) {
                const unsigned w = s.wakeups;
                s.ticks[5].blocked = 10;
                s.touchMach = s.now + 10000000ull;
                tb710fu_interaction_started(s.touchMach);
                assert(s.wakeups > w);
            }
        };
        run();
        assert(s.ticks[5].wait == (mode == TbPower::Saver ? 96u : 64u));
        assert(s.ticks[6].wait == 6u && s.ticks[6].level == TbPower::policies[mode].gpuFloor);
    }
}
""")

    def test_verified_quiet_sample_flag_and_exclusions(self):
        replay(r"""
enum Case { Clean, Busy, Outstanding, Changed, Unknown, Dark, Warm, Cooling,
            BadTemp, Forced, Touch, DisplayWait, DarkSubmit, NoBcl, Saver,
            TooClose, Pair, Long, Late, CpuBusy, Custom };
Case scenario;
int main() {
    for (Case c : {Clean, Busy, Outstanding, Changed, Unknown, Dark, Warm, Cooling,
                   BadTemp, Forced, Touch, DisplayWait, DarkSubmit, NoBcl, Saver}) {
        init(2);
        scenario = c;
        s.onBlock = [] {
            if (s.pos != 2) return;
            if (scenario == Busy) s.busyPct = 1;
            if (scenario == Outstanding) submit(false);
            if (scenario == Changed) submit(true);
            if (scenario == Unknown) s.unknown = true;
            if (scenario == Dark) s.dark = true;
            if (scenario == Warm) s.temp = TbPower::thermalPolicy(TbPower::Balanced).gpuSoftTemp;
            if (scenario == Cooling) s.temp = TbPower::thermalPolicy(TbPower::Balanced).gpuCoolTemp;
            if (scenario == BadTemp) s.badTemp = true;
            if (scenario == Forced) gDcvsForceLevel = 1;
            if (scenario == Touch) s.touchMach = s.now;
            if (scenario == DisplayWait) native_adreno_display_fence_wait();
            if (scenario == NoBcl) gDcvsBcl = 2;
            if (scenario == Saver) s.mode = TbPower::Saver;
            if (scenario == DarkSubmit) { s.dark = true; submit(true); s.dark = false; }
        };
        run();
        const uint64_t cur = gDcvsSample.submissions.snapshot();
        assert(gDcvsSample.quiet(s.now, 32000000ull, cur) == (c == Clean));
        if (c == Clean) {
            unsigned mhz = 0, pct = 0, dc = 0;
            assert(gDcvsSample.read(s.now, 32000000ull, mhz, pct, dc));
            assert(mhz == kTbGpuMHz[1] && pct == 0 && dc == 520);
        }
    }

    // One drained job is insufficient. After two well-spaced jobs,
    // only allow early release while the next submit can wake both workers.
    for (Case c : {Clean, TooClose, Pair, Long, Late, CpuBusy, Custom, Outstanding, Unknown}) {
        init(21);
        scenario = c;
        gCurBusyPm[3] = c == CpuBusy ? 40u : 39u;
        gFrameMs = c == Custom ? 300u : 250u;
        s.onBlock = [] {
            const uint64_t cur = gDcvsSample.submissions.snapshot();
            if (s.pos == 2) {
                assert(gDcvsSample.quiet(s.now, 32000000ull, cur));
                submit(true);
            }
            if (s.pos == 4) assert(!gDcvsSample.quiet(s.now, 32000000ull, cur));
            if (s.pos == (scenario == TooClose ? 14u : 15u)) {
                submit(scenario != Outstanding);
                if (scenario == Pair) submit(true);
                if (scenario == Unknown) s.unknown = true;
                // 19.2 MHz busy counter. Include work seen on later ticks.
                s.counter += scenario == Long ? 38400u : 19200u;
            }
            if (s.pos == 17) s.counter += scenario == Late ? 19200u : 19199u;
            if (s.pos == 20 && scenario == Clean) assert(!gDcvsIdleArmed);
            if (s.pos == 21) {
                assert(!!gDcvsIdleArmed == (scenario == Clean));
                assert(gDcvsSample.quiet(s.now, 32000000ull, cur) == (scenario == Clean));
                if (scenario == Clean) {
                    const unsigned before = s.wakeups;
                    submit(true);
                    assert(!gDcvsIdleArmed && s.wakeups == before + 1);
                    assert(!gDcvsSample.quiet(s.now, 32000000ull, cur));
                }
            }
        };
        run();
    }
    gCurBusyPm[3] = 0;
    gFrameMs = 250;

    // Unknown fences require a full unchanged drained interval before re-asserting quiet.
    init(4);
    s.onBlock = [] {
        const uint64_t cur = gDcvsSample.submissions.snapshot();
        if (s.pos == 2) {
            s.unknown = true;
        } else if (s.pos == 3) {
            assert(!gDcvsSample.quiet(s.now, 32000000ull, cur));
            s.unknown = false;
        } else if (s.pos == 4) {
            assert(!gDcvsSample.quiet(s.now, 32000000ull, cur));
        }
    };
    run();
    assert(gDcvsSample.quiet(s.now, 32000000ull, gDcvsSample.submissions.snapshot()));
}
""")

    def test_lit_late_release_and_exclusions(self):
        replay(r"""
enum Case { Clean, TooSoon, CpuBusy, BadTemp, Unknown, Forced, ModeChange, RaceFence };
Case scenario;
bool armedAt9, armedAt10;
int main() {
    for (Case c : {Clean, TooSoon, CpuBusy, BadTemp, Unknown, Forced, ModeChange, RaceFence}) {
        init(10);
        scenario = c;
        armedAt9 = armedAt10 = false;
        gCurBusyPm[3] = c == CpuBusy ? 40u : 0u;
        s.onBlock = [] {
            if (s.pos == 2) submit(false);
            else if (s.pos == 3) s.busyPct = 100;
            else if (s.pos == 4) { s.busyPct = 0; s.retired = s.submits; }
            else if (s.pos == 6 && scenario == BadTemp) s.badTemp = true;
            else if (s.pos == 8) {
                if (scenario == TooSoon) s.ticks[7].blocked = 9;
                if (scenario == Unknown) s.unknown = true;
                if (scenario == Forced) gDcvsForceLevel = 3;
                if (scenario == ModeChange) s.mode = TbPower::Performance;
            }
        };
        s.onFence = [] { if (s.pos == 8 && scenario == RaceFence) submit(false); };
        s.onEnqueue = [] {
            if (s.pos == 8 && scenario != BadTemp)
                assert(!gDcvsIdleArmed && s.ticks[7].level == 5u && s.ticks[7].wait == 16u);
            if (s.pos == 9) {
                armedAt9 = gDcvsIdleArmed != 0u;
                if (scenario == Clean)
                    assert(gDcvsSample.stamp &&
                           !gDcvsSample.quiet(s.now, 32000000ull, gDcvsSample.submissions.snapshot()));
            }
            if (s.pos == 10) armedAt10 = gDcvsIdleArmed != 0u;
        };
        run();
        assert(s.ticks[2].wait == 6u && s.ticks[3].level == 5u && armedAt9 == (c == Clean));
        if (c == Clean) {
            assert(s.ticks[8].wait == 32u && s.ticks[8].level == 1u);
        } else if (c == TooSoon) {
            assert(s.ticks[8].wait == 16u && s.ticks[8].level == 5u);
            assert(armedAt10 && s.ticks[9].wait == 32u && s.ticks[9].level == 1u);
        } else {
            const unsigned expect = c == BadTemp ? 1u : (c == Forced ? 3u : (c == ModeChange ? 5u : 4u));
            assert(s.ticks[8].wait == 16u && s.ticks[8].level == expect);
        }
    }
    gCurBusyPm[3] = 0u;
}
""")

    def test_lit_parked_recovery_and_races(self):
        replay(r"""
enum Case { WakeBlock, WakeReg, WakeVote, LockBusy, RaceFence, Retired, BadTemp, Forced, ModeChange, InTime, Expired, Pm };
Case scenario;
unsigned wakes;
int main() {
    for (Case c : {WakeBlock, WakeReg, WakeVote, LockBusy, RaceFence, Retired, BadTemp, Forced, ModeChange, InTime, Expired, Pm}) {
        init(11);
        // Performance has no Balanced two-submit floor to mask a failed restore.
        s.mode = TbPower::Performance;
        scenario = c;
        wakes = 0;
        s.onBlock = [] {
            if (s.pos == 2) submit(false);
            else if (s.pos == 3) s.busyPct = 100;
            else if (s.pos == 4) { s.busyPct = 0; s.retired = s.submits; }
            else if (s.pos == 9) {
                if (scenario == WakeBlock) {
                    wakes = s.wakeups; submit(false); assert(s.wakeups > wakes && !gDcvsIdleArmed);
                } else if (scenario == RaceFence || scenario == Retired) submit(scenario == Retired);
                else if (scenario == BadTemp) { s.badTemp = true; submit(false); }
                else if (scenario == Forced) { gDcvsForceLevel = 3; submit(false); }
                else if (scenario == LockBusy) { s.unknown = true; submit(false); }
                else if (scenario == ModeChange) { s.mode = TbPower::Balanced; submit(false); }
                else if (scenario == InTime || scenario == Expired) {
                    s.ticks[8].blocked = scenario == InTime ? 449 : 450;
                    submit(false);
                }
                else if (scenario == Pm) {
                    tb710fu_a750_sleep_prepare(); tb710fu_a750_sleep_resume(); submit(false);
                }
            }
        };
        s.onVote = [](unsigned level) {
            if (scenario == WakeVote && s.pos == 8 && level == 1u) {
                wakes = s.wakeups; submit(false); assert(s.wakeups > wakes && !gDcvsIdleArmed);
            }
        };
        s.onEnqueue = [] {
            if (s.pos == 9 && scenario == WakeReg) {
                assert(gDcvsIdleArmed); wakes = s.wakeups; submit(false);
                assert(s.wakeups > wakes && !gDcvsIdleArmed);
            }
        };
        s.onFence = [] { if (scenario == RaceFence && s.pos == 9) submit(false); };
        run();
        assert(s.ticks[2].wait == 6u && s.ticks[3].level == 5u);
        assert(s.ticks[8].wait == 24u && s.ticks[8].level == 1u);
        if (c == WakeReg || c == WakeVote) assert(!s.ticks[8].blocked);
        if (c == WakeBlock) assert(s.ticks[8].blocked == 24u);
        const bool recovered = c == WakeBlock || c == WakeReg || c == WakeVote || c == LockBusy || c == InTime;
        const unsigned expectWait = (c == Retired || c == BadTemp || c == Forced) ? 16u : 6u;
        const unsigned expectLevel = recovered ? 5u : (c == Forced ? 3u : 1u);
        assert(s.ticks[9].wait == expectWait && s.ticks[9].level == expectLevel);
        if (c == Pm) assert(s.ticks[10].wait == 16u && s.ticks[10].level == 1u);
    }
}
""")

    def test_lit_parked_recovery_tiny_job_does_not_renew(self):
        replay(r"""
static bool heavy;
static unsigned wakes;
int main() {
    for (bool h : {false, true}) {
        heavy = h;
        wakes = 0;
        init(17);
        s.mode = TbPower::Performance;
        s.onBlock = [] {
            if (s.pos == 2) submit(false);
            else if (s.pos == 3) s.busyPct = 100;
            else if (s.pos == 4) { s.busyPct = 0; s.retired = s.submits; }
            else if (s.pos == 9) {
                wakes = s.wakeups; submit(false);
                assert(s.wakeups > wakes && !gDcvsIdleArmed);
            } else if (s.pos == 10) {
                s.counter += heavy ? 38400u : 15360u; // 2.0 ms vs 0.8 ms at 19.2 MHz XO
                s.retired = s.submits;
            } else if (s.pos == 16) {
                wakes = s.wakeups; submit(false);
                assert(s.wakeups > wakes && !gDcvsIdleArmed);
            }
        };
        run();
        assert(s.ticks[2].wait == 6u && s.ticks[3].level == 5u);
        assert(s.ticks[8].wait == 24u && s.ticks[8].level == 1u);
        assert(s.ticks[9].wait == 6u && s.ticks[9].level == 5u);
        assert(s.ticks[10].wait == 10u && s.ticks[10].level == 5u);
        assert(s.ticks[15].wait == 24u && s.ticks[15].level == 1u);
        assert(s.ticks[16].wait == 6u && s.ticks[16].level == (h ? 5u : 1u));
    }
}
""")

    def test_cold_probe_and_confirm(self):
        replay(r"""
enum Case { Probe, ShortMin, MinBound, MaxBound, OverMax, Tiny, Mid, Unlocked,
            StillUnknown, Retired, Completed, ConfirmDone, Dark, NoBcl, Forced,
            PolicyWake, PolicyProbe, EarlyVote, Saver, WarmWake, SoftHot,
            HardHot, BadTemp, PairWake, Cold6ms, More, LateStart, LateTrain };
Case scenario;
unsigned t0, t1;
void step() {
    auto &t = s.ticks[s.pos - 1];
    const unsigned wake = scenario == Cold6ms ? 2u : 6u;
    if (s.pos == wake) {
        assert(gDcvsIdleArmed);
        t.blocked = scenario == WarmWake ? 48u : 12u;
        if (scenario == WarmWake) s.temp = 810;
        if (scenario == Dark) s.dark = true;
        if (scenario == NoBcl) gDcvsBcl = 2;
        if (scenario == Forced) gDcvsForceLevel = 3;
        if (scenario == PolicyWake) s.mode = TbPower::Performance;
        if (scenario == Unlocked || scenario == StillUnknown) s.unknown = true;
        submit(scenario == Retired);
        if (scenario == PairWake) submit(false);
    } else if (s.pos == wake + 1u) {
        t0 = s.temperatures;
        if (scenario == Unlocked) s.unknown = false;
        if (scenario == Completed) s.retired = s.submits;
        if (scenario == PolicyProbe) s.mode = TbPower::Performance;
        if (scenario == SoftHot) s.temp = 840;
        if (scenario == HardHot) s.temp = 940;
        if (scenario == BadTemp) s.badTemp = true;
        if (scenario == ShortMin || scenario == MinBound || scenario == OverMax) {
            t.blocked = 0;
            s.now += scenario == ShortMin ? 1499999ull
                   : (scenario == MinBound ? 1500000ull : 6000001ull);
            s.counter += scenario == ShortMin ? 28799u
                       : (scenario == MinBound ? 28800u : 115200u);
        } else {
            if (scenario == MaxBound) t.blocked = 6;
            s.busyPct = scenario == Tiny ? 75u : (scenario == Mid ? 89u : 100u);
            if (scenario == LateStart || scenario == LateTrain) s.busyPct = 0;
            if (scenario == More || scenario == LateTrain) {
                submit(false);
                submit(false);
            }
        }
    } else if (s.pos == wake + 2u) {
        t1 = s.temperatures;
        if (scenario == Probe) assert(gDcvsPeerThermal.ready(s.now, 0u));
        s.busyPct = 100u;
        if (scenario == ConfirmDone) s.retired = s.submits;
    }
}
void check(Case c, unsigned w1, unsigned w2, unsigned l2, unsigned w3 = 0, unsigned l3 = 0) {
    init(c == Cold6ms ? 5u : 9u);
    scenario = c;
    t0 = t1 = 0;
    s.mode = c == Saver ? TbPower::Saver : TbPower::Balanced;
    gLatencyPolicy = TbPower::A720Dispatch | TbPower::BrightIdleStreak |
                     (c == EarlyVote ? TbPower::EarlyGpuVote : 0);
    s.onBlock = step;
    run();
    const unsigned i = c == Cold6ms ? 2u : 6u;
    assert(s.ticks[i].wait == w1 && s.ticks[i + 1u].wait == w2 && s.ticks[i + 1u].level == l2);
    if (w3) assert(s.ticks[i + 2u].wait == w3 && s.ticks[i + 2u].level == l3);
}
int main() {
    check(Probe, 2u, 4u, 6u, 16u, 9u);
    assert(t1 == t0 + 1u);
    check(ShortMin, 2u, 4u, 1u, 16u, 5u);
    assert(t1 == t0);
    check(MinBound, 2u, 4u, 6u, 16u, 9u);
    assert(t1 == t0 + 1u);
    check(MaxBound, 2u, 4u, 6u, 16u, 9u);
    assert(t1 == t0 + 1u);
    check(OverMax, 2u, 4u, 1u, 16u, 5u);
    assert(t1 == t0);
    check(Tiny, 2u, 4u, 1u, 16u, 5u);
    assert(t1 == t0);
    check(Mid, 2u, 4u, 1u, 16u, 5u);
    assert(t1 == t0 + 1u);
    check(Unlocked, 2u, 4u, 6u, 16u, 9u);
    // Two busy samples permit the normal proportional step, not the extra vote.
    check(StillUnknown, 2u, 4u, 1u, 16u, 4u);
    check(Retired, 16u, 16u, 1u);
    check(Completed, 2u, 14u, 1u);
    check(ConfirmDone, 2u, 4u, 6u, 16u, 1u);
    check(Dark, 250u, 32u, 1u);
    check(NoBcl, 16u, 16u, 1u);
    check(Forced, 16u, 16u, 3u);
    check(PolicyWake, 6u, 16u, 5u);
    check(PolicyProbe, 2u, 16u, 1u);
    check(EarlyVote, 6u, 16u, 6u);
    assert(s.ticks[6].level == 4u);
    check(Saver, 16u, 16u, 1u);
    assert(s.ticks[5].wait == 96u);
    check(WarmWake, 6u, 16u, 5u);
    check(SoftHot, 2u, 16u, 1u);
    assert(t1 == t0 + 1u);
    check(HardHot, 2u, 16u, 1u);
    assert(t1 == t0 + 1u);
    check(BadTemp, 2u, 16u, 1u);
    assert(t1 == t0 + 1u);
    check(PairWake, 6u, 16u, 6u);
    assert(s.ticks[6].level == 4u);
    check(Cold6ms, 6u, 16u, 5u);
    // More work during startup must not postpone the follow-up by a full frame.
    check(More, 2u, 4u, 6u, 16u, 9u);
    check(LateStart, 2u, 4u, 1u, 16u, 5u);
    check(LateTrain, 2u, 4u, 4u, 16u, 6u);
}
""")

if __name__ == "__main__":
    unittest.main()
