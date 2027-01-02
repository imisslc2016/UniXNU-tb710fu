// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuPowerPolicy.h"
#include <cassert>

static void gpuVoteLimits() {
    using namespace TbPower;
    const unsigned normal = gpuTableTop(13, 14), startup = gpuTableTop(5, 14);
    assert(normal == 12 && startup == 4);
    assert(gpuTableTop(0, 14) == 1 && gpuTableTop(1, 14) == 1 && gpuTableTop(16, 14) == 1);
    // Losing BCL after a successful handshake revokes the high vote immediately.
    assert(gpuCeiling(normal, true) == 12 && gpuCeiling(normal, false) == 4);
    assert(gpuCeiling(startup, true) == 4 && gpuCeiling(3, false) == 3);
    assert(limitGpuVote(Balanced, 12, 12, normal, true, false, 840) == 12);
    assert(limitGpuVote(Balanced, 12, 12, normal, true, false, 875) == 9);
    assert(limitGpuVote(Balanced, 12, 12, normal, true, false, 909) == 6);
    assert(limitGpuVote(Saver, 12, 12, normal, true, false, 700) == 8);
    assert(limitGpuVote(Saver, 12, 12, normal, true, false, 840) == 6);
    for (int mode = Balanced; mode <= Performance; ++mode) {
        const auto &p = thermalPolicy(mode);
        // A high diagnostic request follows the same limits as an automatic ramp.
        for (unsigned request = 1; request <= normal; ++request) {
            assert(limitGpuVote(mode, request, 12, normal, false, false, 600) == 1);
            assert(limitGpuVote(mode, request, 12, normal, true, true, 935) == 1);
            assert(limitGpuVote(mode, request, 12, startup, true, false, p.gpuCoolTemp - 1) <= 4);
            assert(limitGpuVote(mode, request, 12, normal, true, true, p.gpuCoolTemp) <= p.gpuCoolCap);
            assert(limitGpuVote(mode, request, 1, normal, true, true, p.gpuResumeTemp + 1) == 1);
            assert(limitGpuVote(mode, request, 12, normal, true, false, 600) <= request);
        }
    }
}

int main() {
    using namespace TbPower;
    gpuVoteLimits();
    {
        GpuSample sample{};
        unsigned mhz = 0, pct = 0, dc = 0;
        assert(!sample.read(100, 25, mhz, pct, dc));
        sample.publish(100, 578, 95, 622, true);
        assert(!sample.read(99, 25, mhz, pct, dc));
        assert(sample.read(125, 25, mhz, pct, dc) && mhz == 578 && pct == 95 && dc == 622);
        assert(!sample.read(126, 25, mhz, pct, dc));
        sample.publish(130, 578, 0, 620, false);
        assert(!sample.read(131, 25, mhz, pct, dc));
        sample.publish(140, 1, 0, 1, true);
        assert(sample.read(141, 1, mhz, pct, dc) && mhz == 1 && pct == 0 && dc == 1);
        sample.publish(150, 4095, 100, 1499, true);
        assert(sample.read(151, 25, mhz, pct, dc) && mhz == 4095 && pct == 100 && dc == 1499);
        sample.publish(152, 1, 101, 550, true);
        assert(!sample.read(153, 25, mhz, pct, dc));

        const uint64_t cur0 = sample.submissions.snapshot();
        sample.publish(160, 4095, 100, 1499, true);
        assert(!sample.quiet(160, 32, cur0));
        sample.publish(170, 4095, 100, 1499, true, true);
        assert(sample.read(171, 32, mhz, pct, dc) && mhz == 4095 && pct == 100 && dc == 1499);
        sample.publish(200, 231, 0, 1499, true, true);
        assert(sample.read(232, 32, mhz, pct, dc) && mhz == 231 && pct == 0 && dc == 1499);
        assert(!sample.quiet(199, 32, cur0));
        assert(sample.quiet(200, 32, cur0) && sample.quiet(232, 32, cur0));
        assert(!sample.quiet(233, 32, cur0) && !sample.quiet(210, 32, cur0 + 1));
        sample.submissions.record(true);
        const uint64_t cur1 = sample.submissions.snapshot();
        assert(!sample.quiet(210, 32, cur0) && sample.quiet(210, 32, cur1));
        sample.submissions.record(false);
        const uint64_t cur2 = sample.submissions.snapshot();
        assert(!sample.quiet(210, 32, cur1) && sample.quiet(210, 32, cur2));
        sample.publish(240, 231, 0, 500, false, true);
        assert(!sample.read(241, 32, mhz, pct, dc) && !sample.quiet(241, 32, cur2));
        sample.publish(0, 231, 0, 500, true, true);
        assert(!sample.quiet(1, 32, cur2));
        sample.publish(242, 0, 0, 500, true, true);
        assert(!sample.quiet(242, 32, cur2));
        sample.publish(243, 4096, 0, 500, true, true);
        assert(!sample.quiet(243, 32, cur2));
        sample.publish(244, 231, 101, 500, true, true);
        assert(!sample.quiet(244, 32, cur2));
        sample.publish(245, 231, 0, 0, true, true);
        assert(!sample.quiet(245, 32, cur2));
        sample.publish(246, 231, 0, 1500, true, true);
        assert(!sample.quiet(246, 32, cur2));
        sample.publish(250, 231, 0, 500, true, true);
        assert(sample.quiet(250, 32, cur2));
        sample.publish(251, 231, 0, 500, true);
        assert(!sample.quiet(251, 32, cur2));
    }
    assert(!valid(-1) && valid(0) && valid(1) && valid(2) && !valid(3));
    const auto &low = policies[Saver], &normal = policies[Balanced], &high = policies[Performance];
    for (unsigned i = 0; i < 4; ++i) {
        assert(low.cpuFloorKHz[i] <= saverCapKHz[i]);
        assert(low.cpuFloorKHz[i] < normal.cpuFloorKHz[i]);
        assert(normal.cpuFloorKHz[i] <= high.cpuFloorKHz[i]);
    }
    assert(low.interactionMs < normal.interactionMs && normal.interactionMs < high.interactionMs);
    assert(low.idleGpuMs == 64 && normal.idleGpuMs == 32 && high.idleGpuMs == 24);
    assert(low.gpuFloor < normal.gpuFloor && normal.gpuFloor <= high.gpuFloor);
    assert(low.l3FloorKHz < normal.l3FloorKHz && normal.l3FloorKHz < high.l3FloorKHz);
    const auto automatic = gpuTiming(Balanced, true, true, false);
    const auto saving = gpuTiming(Saver, true, true, false);
    const auto fast = gpuTiming(Performance, true, true, false);

    // Dynamic SM8650Q-AB MPIDR -> EPSS domain mapping across both 8 GB and 12 GB binnings.
    const uint32_t mpidr8gb[6] = {0x000, 0x300, 0x400, 0x500, 0x600, 0x700};
    const int expect8gb[6] = {0, 3, 3, 1, 1, 2};
    for (unsigned i = 0; i < 6; ++i) assert(sm8650DomainForMpidr(mpidr8gb[i]) == expect8gb[i]);
    const uint32_t mpidr12gb[6] = {0x000, 0x200, 0x300, 0x400, 0x600, 0x700};
    const int expect12gb[6] = {0, 3, 3, 3, 1, 2};
    for (unsigned i = 0; i < 6; ++i) assert(sm8650DomainForMpidr(mpidr12gb[i]) == expect12gb[i]);
    assert(sm8650DomainForMpidr(0x100) == 0 && sm8650DomainForMpidr(0x800) == -1);

    // Power-mode-aware thermal policies preserve strict Saver < Balanced < Performance
    // soft/cool/resume ordering with 935 C hard-cool on Saver/Balanced and 940 C on Performance.
    const auto &tSaver = thermalPolicy(Saver);
    const auto &tBal = thermalPolicy(Balanced);
    const auto &tPerf = thermalPolicy(Performance);
    assert(tSaver.gpuSoftTemp < tBal.gpuSoftTemp && tBal.gpuSoftTemp < tPerf.gpuSoftTemp);
    assert(tSaver.gpuCoolTemp < tBal.gpuCoolTemp && tBal.gpuCoolTemp < tPerf.gpuCoolTemp);
    assert(tSaver.gpuResumeTemp < tBal.gpuResumeTemp && tBal.gpuResumeTemp < tPerf.gpuResumeTemp);
    assert(tSaver.gpuCoolCap < tBal.gpuCoolCap && tBal.gpuCoolCap < tPerf.gpuCoolCap);
    assert(tSaver.cpuWarmTemp < tBal.cpuWarmTemp && tBal.cpuWarmTemp < tPerf.cpuWarmTemp);
    assert(tSaver.cpuHotTemp < tBal.cpuHotTemp && tBal.cpuHotTemp < tPerf.cpuHotTemp);
    assert(tSaver.gpuHardCoolTemp == 935 && tBal.gpuHardCoolTemp == 935 && tPerf.gpuHardCoolTemp == 935);
    assert(&thermalPolicy(99) == &tBal);
    assert(saving.idleFloor == 1 && automatic.idleFloor == 1 && fast.idleFloor == 1);
    assert(saving.touchNs < automatic.touchNs && automatic.touchNs < fast.touchNs);
    assert(saving.highRateNs < automatic.highRateNs && automatic.highRateNs < fast.highRateNs);
    assert(saving.idleNs <= automatic.idleNs && automatic.idleNs < fast.idleNs);
    // Turning off the panel, losing BCL or entering thermal cooldown must
    // restore the baseline floor and short decay even in Performance mode.
    for (unsigned mask = 0; mask < 8; ++mask) {
        const bool panel = mask & 1, bcl = mask & 2, cooling = mask & 4;
        if (panel && bcl && !cooling) continue;
        const auto fallback = gpuTiming(Performance, panel, bcl, cooling);
        assert(fallback.idleFloor == 1 && fallback.idleNs == automatic.idleNs);
        assert(fallback.downshiftNs == automatic.downshiftNs);
    }
    SustainedLoad load = {};
    uint64_t busy[4] = {1000, 0, 0, 0};
    // Cross-domain sustained load: rotating across P domains every sample still
    // keeps maxP >= 800, so the shared 2-sample window arms from the second sample.
    for (unsigned i = 0; i < 36; ++i) {
        busy[1 + i % 3] = 1000;
        assert(load.update(busy) == (i >= 1));
        assert(!load.peerReady());
        busy[1 + i % 3] = 0;
    }
    assert(!load.update(busy) && !load.peerReady()); // A520 alone resets both histories.
    busy[2] = 800;
    for (unsigned i = 1; i <= 12; ++i) {
        assert(load.update(busy) == (i >= 2));
        assert(load.peerReady() == (i >= 6));
    }
    busy[2] = 799;
    assert(!load.update(busy) && !load.peerReady());

    // A hand-off at sample six keeps bandwidth high but resets CPU eligibility.
    busy[1] = 800;
    for (unsigned i = 0; i < 5; ++i) {
        assert(load.update(busy) == (i > 0));
        assert(!load.peerReady());
    }
    busy[1] = 799;
    busy[2] = 800;
    for (unsigned i = 1; i <= 6; ++i) {
        assert(load.update(busy));
        assert(load.peerReady() == (i == 6));
    }

    // d3 arms the memory vote after two samples and the CPU vote after six.
    CpuDomainActivity d1 = {};
    busy[1] = 0;
    busy[2] = 0;
    for (unsigned i = 0; i < 16; ++i) {
        busy[3] = i >= 11 ? 1000 : 0;
        assert(load.update(busy) == (i >= 12));
        assert(!load.peerReady());
        assert(!d1.update(Balanced, 1, 249, false, true, false));
    }
    busy[1] = 300;
    assert(load.update(busy) && load.peerReady());
    assert(d1.update(Balanced, 1, busy[1], load.peerReady(), true, false) == normal.cpuFloorKHz[1]);
    assert(!d1.update(Balanced, 1, 300, true, true, false));
    for (unsigned i = 0; i < 15; ++i) assert(!d1.update(Balanced, 1, 0, true, true, false));
    assert(!d1.update(Balanced, 1, 300, true, true, false));

    for (unsigned mask = 0; mask < 16; ++mask) {
        CpuDomainActivity ready = {16};
        const int mode = (mask & 1) ? Saver : Performance;
        const bool panel = mask & 2, cooling = mask & 4, peer = mask & 8;
        const unsigned floor = ready.update(mode, 2, 250, peer, panel, cooling);
        assert(floor == (mask == 10 ? high.cpuFloorKHz[2] : 0));
        assert(ready.quietTicks == 0);
    }
    CpuDomainActivity ready = {16};
    auto edge = [&ready](unsigned domain, uint64_t pm) {
        auto state = ready;
        return state.update(Balanced, domain, pm, true, true, false);
    };
    assert(!edge(0, 300) && !edge(3, 249) && !edge(3, 720));
    assert(edge(3, 719) == normal.cpuFloorKHz[3]);
    // Keep all lit-panel holds and background demand at or above 4%.
    for (unsigned d = 0; d < 4; ++d) {
        for (unsigned ticks = 0; ticks <= 16; ++ticks) {
            const CpuDomainActivity sample = {ticks};
            for (unsigned mask = 0; mask < 4; ++mask) {
                const bool off = mask & 1, fast = mask & 2;
                const bool hold = d && ticks < (fast ? 16u : 6u);
                assert(sample.holdFloor(d, 39, off, fast) == (hold && !off && d != 1));
                assert(sample.holdFloor(d, 40, off, fast) == hold);
                for (int m = Balanced; m <= Performance; ++m) {
                    const unsigned normalHold = fast ? (m == Performance ? 12u : 4u) : 3u;
                    assert(cpuDownHold(m, off, fast, d == 1) == (off ? 1u : (d == 1 ? 2u : normalHold)));
                }
            }
        }
    }
    CpuPeerThermal thermal = {};
    assert(!thermal.ready(10, 128));
    thermal.update(10, true, true, false);
    thermal.update(100, false, true, false); // Reusing a sample cannot renew it.
    assert(!thermal.ready(9, 128) && thermal.ready(138, 128) && !thermal.ready(139, 128));
    thermal.update(150, true, true, false);
    thermal.update(151, true, false, true); // Invalid TSENS, old temperature still cached.
    assert(!thermal.ready(152, 128));
    thermal.update(160, true, true, true); // Still in the cooling hysteresis band.
    assert(!thermal.ready(161, 128));
    thermal.update(170, true, true, false);
    assert(thermal.ready(171, 128));
    thermal.update(172, false, false, true); // Busy counter failure or worker exit.
    assert(!thermal.ready(173, 128));
    FrameStartup startup = {};
    constexpr uint64_t ms = 1000000;
    assert(!startup.update(Balanced, true, false, ms));
    assert(startup.update(Balanced, true, true, ms));
    assert(startup.update(Balanced, true, false, 240 * ms));
    assert(startup.update(Balanced, true, true, 159 * ms));
    assert(!startup.update(Balanced, true, true, ms));
    assert(!startup.update(Balanced, true, true, 500 * ms));
    assert(!startup.update(Balanced, true, false, ms));
    assert(startup.update(Balanced, true, true, ms));
    assert(!startup.update(Balanced, false, true, ms));
    assert(!startup.update(Balanced, true, false, ms));
    assert(!startup.update(Saver, true, true, ms));
    assert(!startup.update(Performance, true, true, ms));
    assert(startup.update(Balanced, true, true, ms));
    assert(!startup.update(Balanced, true, true, UINT64_MAX));
    SubmitStartup train{};
    assert(train.update(ms, 0, 1, true) == 1);
    assert(train.update(101*ms, 100*ms, 1, true) == 2);
    assert(train.update(113*ms, 12*ms, UINT32_MAX, true) == 2);
    assert(train.update(121*ms, 8*ms, 1, true) == 0);
    assert(train.update(420*ms, 299*ms, 8, true) == 0);
    assert(train.update(720*ms, 300*ms, 2, true) == 2);
    assert(!train.update(721*ms, ms, 5, false));
    assert(train.update(722*ms, ms, 1, true) == 1);
    assert(!train.update(3, 0, 5, true));  // backwards clock
    assert(!train.update(4, UINT64_MAX, 0, true));
}
