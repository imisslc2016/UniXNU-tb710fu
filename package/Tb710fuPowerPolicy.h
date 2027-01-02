// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Values are the macOS LowPowerMode preference (pmset powermode).
namespace TbPower {
enum Mode : int { Balanced = 0, Saver = 1, Performance = 2 };

// Independent, boot-local comparisons in automatic mode. Zero selects
// the original policy. A720 dispatch and the bright idle streak default on.
enum LatencyOption : int {
    A720Dispatch = 1,
    BrightIdleStreak = 2,
    EarlyGpuVote = 4,
    LatencyMask = A720Dispatch | BrightIdleStreak | EarlyGpuVote
};

struct Policy {
    unsigned cpuFloorKHz[4]; // EPSS domains, not logical CPU numbers
    unsigned l3FloorKHz;
    unsigned gpuFloor;
    unsigned interactionMs;
    unsigned idleGpuMs;
    unsigned idleCpuMs;
};

constexpr Policy policies[] = {
    {{ 960000, 1344000, 1497600, 1344000},  960000, 3, 200, 32, 24},
    {{ 729600,  960000, 1075200,  960000},  729600, 2, 100, 64, 32},
    {{1459200, 2112000, 2419200, 2112000}, 1536000, 6, 400, 24, 24},
};
constexpr unsigned saverCapKHz[] = {1344000, 1497600, 1708800, 1497600};

constexpr bool valid(int mode) { return mode >= Balanced && mode <= Performance; }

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

constexpr unsigned cpuDownHold(int mode, bool screenOff, bool fastPoll, bool d1Idle) {
    if (screenOff) return 1u;
    if (d1Idle) return 2u;
    if (!fastPoll) return 3u;
    return mode == Performance ? 12u : 4u;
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
    return {1u, (mode == Saver ? 80 : 150) * ms, 100 * ms, (mode == Saver ? 80 : 120) * ms,
            80 * ms, 300 * ms, 80 * ms, 100 * ms};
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

// The submit lock serializes the single writer. Publish the dark-job generation
// and the number of lit submissions since it together. Each governor has its
// own cursor, so a dark interval between polls also breaks frame history.
struct LitSubmissions {
    uint64_t state;

    uint64_t snapshot() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }

    void record(bool lit) {
        const uint64_t old = __atomic_load_n(&state, __ATOMIC_RELAXED);
        const uint64_t generation = (old >> 32) + (lit ? 0u : 1u);
        const uint32_t count = lit ? uint32_t(old) + 1u : 0u;
        __atomic_store_n(&state, (generation << 32) | count, __ATOMIC_RELEASE);
    }

    uint32_t consume(uint64_t &cursor, bool &reset) const {
        const uint64_t now = snapshot();
        reset = (now >> 32) != (cursor >> 32);
        const uint32_t delta = uint32_t(now) - (reset ? 0u : uint32_t(cursor));
        cursor = now;
        return delta;
    }
};

// A short submission train can finish before the busy average has risen.
// Each consumer owns one instance. Keep the original start time, even on a
// steady stream, and rearm only after a quiet interval. Never span a reset.
struct SubmitStartup {
    static constexpr uint64_t durationNs = 120000000ull;
    static constexpr uint64_t rearmNs = 300000000ull;
    uint64_t start, remainingNs, quietNs;
    unsigned jobs;

    unsigned update(uint64_t now, uint64_t elapsedNs, uint32_t delta, bool allowed) {
        if (!allowed || !now || now < start) {
            *this = {};
            return 0;
        }
        remainingNs = elapsedNs >= remainingNs ? 0 : remainingNs - elapsedNs;
        quietNs = elapsedNs >= rearmNs - quietNs ? rearmNs : quietNs + elapsedNs;
        if (delta) {
            if (!start || quietNs == rearmNs) {
                start = now;
                remainingNs = durationNs;
                jobs = 0;
            }
            quietNs = 0;
            if (remainingNs) jobs = delta >= 2u - jobs ? 2u : jobs + delta;
        }
        return remainingNs ? jobs : 0;
    }
};

// Newest first. Consume each burst once so steady traffic keeps the same
// renewal cadence.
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

// The governor samples whole intervals. On a fall, keep the highest demand
// seen during the hold. Count elapsed time even when events shorten a tick.
struct DdrVoteWindow {
    uint64_t lowNs;
    unsigned peak, base;
    int mode;
    uint32_t cycle;
    bool wasDark, retrying;

    void lowerFailed() {
        // One prompt retry. Persistent timeouts can spend tens of ms in
        // the TCS poll, so require another window before trying again.
        if (retrying) lowNs = peak = 0;
        retrying = true;
    }

    unsigned target(unsigned current, unsigned want, unsigned cap, int newMode,
                    uint32_t awakeCycle, bool dark, bool fast, uint64_t ns) {
        const bool transition = cycle != awakeCycle || mode != newMode || wasDark != dark;
        if (transition || base != current) {
            // Never charge a long dark interval against a new lit hold.
            if (transition) ns = 0;
            cycle = awakeCycle;
            mode = newMode;
            wasDark = dark;
            base = current;
            lowNs = peak = 0;
            retrying = false;
        }
        if (want > cap) want = cap;
        if (dark || current > cap || want >= current) {
            lowNs = peak = 0;
            retrying = false;
            return want;
        }
        if (want > peak) peak = want;
        const uint64_t hold = fast ? 192000000ull : 64000000ull;
        // A failed lower leaves 'current' unchanged. Keep the expired
        // window for the first retry unless demand catches up.
        if (lowNs >= hold || ns >= hold - lowNs) {
            lowNs = hold;
            return peak;
        }
        lowNs += ns;
        return current;
    }
};

// A single lit job must have settled for this long in both governors.
constexpr uint64_t sparseQuietNs = 80000000ull;

// DCVS publishes the last completed interval. Readers never access MMIO.
// Atomic payload and timestamp let them skip an in-progress replacement.
struct GpuSample {
    static constexpr uint32_t quietBit = 1u << 31;
    uint64_t stamp;
    uint32_t packed;
    LitSubmissions submissions;
    void publish(uint64_t now, unsigned mhz, unsigned pct, int tempDeciC, bool valid,
                 bool quiet = false) {
        __atomic_store_n(&stamp, 0ull, __ATOMIC_RELAXED);
        if (!valid || !now || !mhz || mhz > 4095 || pct > 100 ||
            tempDeciC <= 0 || tempDeciC >= 1500) return;
        const uint32_t word = mhz | (pct << 12) | (static_cast<unsigned>(tempDeciC) << 19) |
                              (quiet ? quietBit : 0u);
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
        tempDeciC = (word >> 19) & 4095u;
        return true;
    }

    bool quiet(uint64_t now, uint64_t maxAge, uint64_t cursor) const {
        const uint64_t t = __atomic_load_n(&stamp, __ATOMIC_ACQUIRE);
        if (!t || t > now || now - t > maxAge) return false;
        const uint32_t word = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        if (t != __atomic_load_n(&stamp, __ATOMIC_ACQUIRE)) return false;
        return (word & quietBit) != 0u && submissions.snapshot() == cursor;
    }
};

// Governor publishes the latest thermally clean sample for P-core quantum
// revisits. Readers never touch MMIO, clocks or the governor lock.
struct QuantumPeakWindow {
    static constexpr uint64_t maxAgeNs = 32000000ull;
    uint64_t stamp;
    uint64_t meta;

    void clear() {
        __atomic_store_n(&stamp, 0ull, __ATOMIC_RELEASE);
    }

    void publish(uint64_t now, uint32_t cycle, uint32_t mode) {
        if (!now || (cycle & 1u) || (mode != Balanced && mode != Performance)) {
            clear();
            return;
        }
        const uint64_t word = (static_cast<uint64_t>(cycle) << 32) | mode;
        if (__atomic_load_n(&meta, __ATOMIC_RELAXED) != word) {
            clear();
            __atomic_store_n(&meta, word, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&stamp, now, __ATOMIC_RELEASE);
    }

    bool eligible(uint32_t mode, uint32_t cycle, uint64_t now, uint64_t maxAge) const {
        if (!maxAge || (cycle & 1u) || (mode != Balanced && mode != Performance)) return false;
        const uint64_t t = __atomic_load_n(&stamp, __ATOMIC_ACQUIRE);
        if (!t || now < t || now - t > maxAge) return false;
        const uint64_t word = __atomic_load_n(&meta, __ATOMIC_ACQUIRE);
        if (t != __atomic_load_n(&stamp, __ATOMIC_ACQUIRE)) return false;
        return word == ((static_cast<uint64_t>(cycle) << 32) | mode);
    }
};
} // namespace TbPower

extern const TbPower::GpuSample *tb710fu_dcvs_sample();

extern "C" int tb710fu_power_mode(void);
extern "C" int tb710fu_latency_policy(void);
extern "C" bool tb710fu_backlight_is_off(void);
extern "C" bool tb710fu_dp_dpu_is_active(void);
extern "C" bool tb710fu_cpu_frame_idle(void);
extern "C" bool tb710fu_a750_cpu_peer_ready(uint64_t now, uint64_t maxAge);
extern "C" void tb710fu_interaction_started(uint64_t now);
extern "C" void tb710fu_governor_policy_changed(void);
extern "C" void tb710fu_governor_wait(unsigned ms, uint64_t lastSample,
                                       const uint32_t *pending = nullptr,
                                       const uint32_t *idleArmed = nullptr);

// Both queries are single atomic loads; DP active means actively scanning out.
inline bool tb710fu_displays_off(void) {
    return tb710fu_backlight_is_off() && !tb710fu_dp_dpu_is_active();
}
