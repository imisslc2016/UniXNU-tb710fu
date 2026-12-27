// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuPowerPolicy.h"
#include <cassert>

int main() {
    using namespace TbPower;
    assert(!valid(-1) && valid(0) && valid(1) && valid(2) && !valid(3));
    const auto &low = policies[Saver], &normal = policies[Balanced], &high = policies[Performance];
    for (unsigned i = 0; i < 4; ++i) {
        assert(low.cpuFloorKHz[i] <= saverCapKHz[i]);
        assert(low.cpuFloorKHz[i] < normal.cpuFloorKHz[i]);
        assert(normal.cpuFloorKHz[i] <= high.cpuFloorKHz[i]);
    }
    assert(low.interactionMs < normal.interactionMs && normal.interactionMs < high.interactionMs);
    assert(low.idleGpuMs == 40 && normal.idleGpuMs == 16 && high.idleGpuMs == 24);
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
}
