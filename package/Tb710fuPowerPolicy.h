// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Values are the macOS LowPowerMode preference (pmset powermode).
namespace TbPower {
enum Mode : int { Balanced = 0, Saver = 1, Performance = 2 };

struct Policy {
    unsigned cpuFloorKHz[4]; // EPSS domains, not logical CPU numbers
    unsigned l3FloorKHz;
    unsigned gpuFloor;
    unsigned interactionMs;
    unsigned idleGpuMs;
    unsigned idleCpuMs;
};

constexpr Policy policies[] = {
    // A first submission interrupts these GPU waits. Keep even the
    // longest lit-panel interval within the 128 ms thermal freshness bound.
    {{1459200, 1920000, 2169600, 1920000}, 1344000, 6, 300, 48, 16},
    {{ 998400, 1344000, 1555200, 1344000},  960000, 4, 120, 80, 16},
    {{1459200, 2112000, 2419200, 2112000}, 1536000, 6, 400, 48, 24},
};
constexpr unsigned saverCapKHz[] = {1689600, 2112000, 2419200, 2112000};

constexpr bool valid(int mode) { return mode >= Balanced && mode <= Performance; }

// Only for a cool, idle GPU with the panel lit. The old 40 ms Saver
// cadence sampled TSENS on every second tick. Match that 80 ms period
// with one wait. Charge any time since the last reading to this budget,
// including a transition from the short polling path.
constexpr unsigned gpuIdleWaitMs(int mode, uint64_t sampleAgeNs) {
    const unsigned interval = policies[valid(mode) ? mode : Balanced].idleGpuMs;
    const uint64_t budgetNs = (mode == Saver ? 80u : 64u) * 1000000ull;
    if (sampleAgeNs >= budgetNs) return 1u;
    const unsigned left = static_cast<unsigned>((budgetNs - sampleAgeNs) / 1000000ull);
    if (!left) return 1u;
    return left < interval ? left : interval;
}

// SM8650Q-AB fuses off 2 of 8 physical cores per unit (binning varies per device).
// Map physical MPIDR Aff1 ((mpidr >> 8) & 0xff) to the SM8650 EPSS domain:
//   0x000, 0x100 -> domain 0 (0x17d91000, A520 E-cores, hw slots=2)
//   0x200..0x400 -> domain 3 (0x17d94000, A720-high,    hw slots=3)
//   0x500, 0x600 -> domain 1 (0x17d92000, A720-low,     hw slots=2)
//   0x700        -> domain 2 (0x17d93000, Cortex-X4,    hw slots=1)
constexpr int sm8650DomainForMpidr(uint32_t mpidr) {
    const unsigned core = (mpidr >> 8) & 0xffu;
    if (core <= 1u) return 0;
    if (core <= 4u) return 3;
    if (core <= 6u) return 1;
    if (core == 7u) return 2;
    return -1;
}

// Battery/power-mode-aware CPU + GPU thermal envelopes (deci-degrees Celsius).
// Hard emergency cutoff (93.5 C, 1.5 C below 95 C silicon trip) is invariant.
struct ThermalPolicy {
    int gpuSoftTemp;     // start smooth GPU taper
    int gpuCoolTemp;     // enter GPU cooling cap
    int gpuResumeTemp;   // exit GPU cooling hysteresis
    int gpuHardCoolTemp; // emergency 231 MHz GPU floor
    unsigned gpuSoftFloor; // minimum OPP level during soft taper
    unsigned gpuCoolCap;   // maximum OPP level while cooling
    int cpuWarmTemp;     // apply kWarmCapKHz on CPU domains
    int cpuHotTemp;      // apply kHotCapKHz on CPU domains
};

constexpr ThermalPolicy thermalPolicies[] = {
    // Balanced (0): moderate envelope, matches conservative 84/91/86 C profile
    {840, 910, 860, 935, 6u, 4u, 880, 920},
    // Saver (1): cooler envelope for lower skin temp & battery preservation
    {780, 860, 810, 935, 4u, 3u, 820, 870},
    // Performance (2): sustained high-FPS gaming envelope; GPU soft floor >= 680 MHz
    // avoids >8 ms slow GPU frames while keeping full 90..94 C envelope for CPU-only loads.
    {870, 925, 890, 935, 8u, 7u, 900, 940},
};

constexpr const ThermalPolicy &thermalPolicy(int mode) {
    return thermalPolicies[valid(mode) ? mode : Balanced];
}

// HFI counts the off entry. Never infer a high bin from a malformed count.
constexpr unsigned gpuTableTop(unsigned count, unsigned maxLevel) {
    return count > 1u && count - 1u <= maxLevel ? count - 1u : 1u;
}

constexpr unsigned gpuCeiling(unsigned top, bool extended) {
    return !extended && top > 4u ? 4u : top;
}

// Apply after every request source, including diagnostic votes. Cooling
// may lower the current vote but cannot ramp up within the hysteresis band.
constexpr unsigned limitGpuVote(int mode, unsigned requested, unsigned current,
                                unsigned ceiling, bool validSample, bool cooling, int temp) {
    const auto &p = thermalPolicy(mode);
    if (!validSample || temp >= p.gpuHardCoolTemp) return 1u;
    unsigned limit = ceiling;
    if (cooling || temp >= p.gpuCoolTemp) {
        if (limit > p.gpuCoolCap) limit = p.gpuCoolCap;
        if (limit > current) limit = current;
    } else if (temp > p.gpuSoftTemp && limit > p.gpuSoftFloor) {
        const unsigned span = static_cast<unsigned>(p.gpuCoolTemp - p.gpuSoftTemp);
        const unsigned headroom = static_cast<unsigned>(p.gpuCoolTemp - temp);
        limit = p.gpuSoftFloor + (limit - p.gpuSoftFloor) * headroom / span;
    }
    if (mode == Saver && limit > 8u) limit = 8u; // 680 MHz
    return requested < limit ? requested : limit;
}

constexpr unsigned cpuQuietPm = 250, cpuTopPm = 720, cpuQuietFastTicks = 16;
constexpr unsigned cpuIdlePm = 40;

// Only stretch a fully settled, lit desktop. Use elapsed time, not the
// number of governor ticks: a short interaction tick or a long suspend
// must not by itself qualify a window. Dark-panel cadence is independent.
struct CpuQuiet {
    uint64_t quietNs;
    static constexpr uint64_t qualifyNs = 1000000000ull;

    void observe(uint64_t elapsedNs, bool settled) {
        if (!settled || !elapsedNs || elapsedNs >= 100000000ull) quietNs = 0;
        else if (quietNs < qualifyNs) quietNs += elapsedNs;
    }

    unsigned waitMs(int mode, bool dark, bool deepIdle, bool fast) const {
        if (dark) return deepIdle ? 1000u : 250u;
        if (fast) return 6u;
        if (deepIdle && quietNs >= qualifyNs && mode != Performance)
            return mode == Saver ? 32u : 24u;
        return policies[mode].idleCpuMs;
    }
};

constexpr unsigned cpuDownHold(int mode, bool screenOff, bool fastPoll, bool d1Idle) {
    if (screenOff) return 1u;
    if (d1Idle) return 2u;
    if (!fastPoll) return 3u;
    return mode == Performance ? 12u : 7u;
}

// GPU DCVS publishes the sample separately from the last known temperature.
// Invalid readings must revoke the extra vote without clearing existing caps.
struct CpuPeerThermal {
    uint64_t sampleMach;

    void update(uint64_t now, bool sampled, bool valid, bool cooling) {
        if (sampled || !valid || cooling)
            __atomic_store_n(&sampleMach, valid && !cooling ? now : 0ull, __ATOMIC_RELEASE);
    }
    bool ready(uint64_t now, uint64_t maxAge) const {
        const uint64_t sample = __atomic_load_n(&sampleMach, __ATOMIC_ACQUIRE);
        return sample && now >= sample && now - sample <= maxAge;
    }
};

// A new worker can occupy only part of its first sample while another
// performance domain is already saturated. Borrow the interaction floor for
// that edge only. A domain below cpuTopPm cannot itself be the >=800 pm peer.
struct CpuDomainActivity {
    unsigned quietTicks;

    // Six idle samples span 1.5 s with the panel dark. Release the temporary
    // floor at the same <4% threshold already used for the shared APC1 rail.
    bool holdFloor(unsigned domain, uint64_t busyPm, bool screenOff, bool fastPoll) const {
        if (!domain || ((screenOff || domain == 1u) && busyPm < cpuIdlePm)) return false;
        return quietTicks < (fastPoll ? cpuQuietFastTicks : 6u);
    }

    unsigned update(int mode, unsigned domain, uint64_t busyPm, bool hotDomain,
                    bool screenOn, bool cooling) {
        const bool wasQuiet = quietTicks >= cpuQuietFastTicks;
        if (busyPm < cpuQuietPm) {
            if (!wasQuiet) ++quietTicks;
            return 0;
        }
        quietTicks = 0;
        if (!wasQuiet || !domain || !hotDomain || !screenOn || cooling ||
            mode == Saver || busyPm >= cpuTopPm) return 0;
        return policies[mode].cpuFloorKHz[domain];
    }
};

struct GpuTiming {
    unsigned idleFloor;
    uint64_t touchNs, displayWaitNs, highRateNs, fenceNs;
    uint64_t idlePollNs, downshiftNs, idleNs;
};

// Extended holds and the 366 MHz idle vote are opt-in while the panel is lit.
constexpr GpuTiming gpuTiming(int mode, bool screenOn, bool extended, bool cooling) {
    constexpr uint64_t ms = 1000000ull;
    if (mode == Performance && screenOn && extended && !cooling) {
        return {1u, 500 * ms, 250 * ms, 350 * ms, 350 * ms, 450 * ms, 250 * ms, 450 * ms};
    }
    return {1u, (mode == Saver ? 100 : 200) * ms, 180 * ms, (mode == Saver ? 100 : 220) * ms,
            150 * ms, 400 * ms, 120 * ms, 180 * ms};
}

// Only the leading edge of a confirmed interaction can start a warm-up.
// A continuous animation must not keep the performance floor indefinitely.
struct FrameStartup {
    uint64_t remainingNs;
    bool active;

    bool update(int mode, bool screenOn, bool interacting, uint64_t elapsedNs) {
        if (!screenOn || mode != Balanced) {
            remainingNs = 0;
            active = false;
            return false;
        }
        remainingNs = elapsedNs >= remainingNs ? 0 : remainingNs - elapsedNs;
        if (interacting && !active && !remainingNs)
            remainingNs = policies[Performance].interactionMs * 1000000ull;
        active = interacting;
        return remainingNs != 0;
    }
};

// Newest first. Consume each burst once so steady traffic keeps the same
// renewal cadence. Ages include polls where the fence query was unavailable.
struct SubmitWindow {
    uint64_t ageNs[3];
    unsigned count;

    void reset() { count = 0; }

    bool update(uint64_t elapsedNs, uint32_t delta) {
        constexpr uint64_t window = 250000000ull;
        for (unsigned i = 0; i < count; ++i) {
            if (elapsedNs >= window - ageNs[i]) {
                count = i;
                break;
            }
            ageNs[i] += elapsedNs;
        }
        if (!delta) return false;
        if (delta >= 2 || count == 3 || (count && ageNs[0] <= 24000000ull)) {
            reset();
            return true;
        }
        for (unsigned i = count; i; --i) ageNs[i] = ageNs[i - 1];
        ageNs[0] = 0;
        ++count;
        return false;
    }
};

// L3 and DDR follow a busy thread across performance domains. An extra CPU
// vote requires a sustained load on one domain, even if the thread migrates.
struct SustainedLoad {
    static constexpr unsigned memorySamples = 2;
    static constexpr unsigned peerSamples = 6;
    unsigned ticks[4];
    unsigned anyPTicks;

    bool update(const uint64_t busy[4]) {
        bool any = false;
        for (unsigned d = 1; d < 4; ++d) {
            if (busy[d] < 800) {
                ticks[d] = 0;
            } else {
                any = true;
                if (ticks[d] < peerSamples) ++ticks[d];
            }
        }
        if (!any) anyPTicks = 0;
        else if (anyPTicks < memorySamples) ++anyPTicks;
        return anyPTicks == memorySamples;
    }

    bool peerReady() const {
        return ticks[1] == peerSamples || ticks[2] == peerSamples || ticks[3] == peerSamples;
    }
};
// DCVS publishes the last completed interval. Readers never access MMIO.
// Atomic payload and timestamp let them skip an in-progress replacement.
struct GpuSample {
    uint64_t stamp;
    uint32_t packed;
    static constexpr uint32_t sparseBit = 1u << 31;
    void publish(uint64_t now, unsigned mhz, unsigned pct, int tempDeciC, bool valid,
                 bool sparse = false) {
        __atomic_store_n(&stamp, 0ull, __ATOMIC_RELAXED);
        if (!valid || !now || !mhz || mhz > 4095 || pct > 100 ||
            tempDeciC <= 0 || tempDeciC >= 1500) return;
        const uint32_t word = mhz | (pct << 12) | (static_cast<unsigned>(tempDeciC) << 19) |
                              (sparse ? sparseBit : 0u);
        __atomic_store_n(&packed, word, __ATOMIC_RELEASE);
        __atomic_store_n(&stamp, now, __ATOMIC_RELEASE);
    }

    bool read(uint64_t now, uint64_t maxAge, unsigned &mhz, unsigned &pct, unsigned &tempDeciC) const {
        const uint64_t t = __atomic_load_n(&stamp, __ATOMIC_ACQUIRE);
        if (!t || t > now || now - t > maxAge) return false;
        const uint32_t word = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        if (t != __atomic_load_n(&stamp, __ATOMIC_ACQUIRE)) return false;
        mhz = word & 4095u;
        pct = (word >> 12) & 127u;
        tempDeciC = (word & ~sparseBit) >> 19;
        return true;
    }

    // Require a *later* completed A750 sample for this submission. A sample
    // from a previous frame, a stalled GPU or a concurrent replacement cannot
    // release the regular CPU frame floor.
    bool sparseAfter(uint64_t submitted, uint64_t now, uint64_t maxAge) const {
        const uint64_t t = __atomic_load_n(&stamp, __ATOMIC_ACQUIRE);
        if (!submitted || t <= submitted || t > now || now - t > maxAge) return false;
        return (__atomic_load_n(&packed, __ATOMIC_ACQUIRE) & sparseBit) &&
               t == __atomic_load_n(&stamp, __ATOMIC_ACQUIRE);
    }
};
} // namespace TbPower

extern const TbPower::GpuSample *tb710fu_dcvs_sample();

extern "C" int tb710fu_power_mode(void);
extern "C" bool tb710fu_a750_cpu_peer_ready(uint64_t now, uint64_t maxAge);
extern "C" void tb710fu_interaction_started(uint64_t now);
extern "C" void tb710fu_governor_policy_changed(void);
extern "C" void tb710fu_governor_wait(unsigned ms, uint64_t lastSample);
