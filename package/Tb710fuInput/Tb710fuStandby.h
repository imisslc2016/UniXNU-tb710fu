// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_STANDBY_H
#define TB710FU_STANDBY_H

#include <stdint.h>

// A cancelled full -> dark transition can send both power-on messages even
// though the board was never parked. Only the platform restore callback makes
// the power, cover and ArmCpu reason fields valid for this transition.
struct Tb710fuWakeCycle {
    uint32_t before;
    bool pending;

    void begin(uint32_t restores) {
        before = restores;
        pending = true;
    }
    bool restored(uint32_t restores) const { return pending && before != restores; }
    void finish() { pending = false; }
};

// A fresh debounced press during WillSleep belongs to the transition. It
// must not light a stopped panel or schedule a second sleep on release.
// The notifier drains it after scanout resumes. A real board wake has
// its own observer and does not claim the previous cycle's request.
struct Tb710fuEntryKey {
    enum : uint32_t { Idle, Entering, Pressed };
    uint32_t state;

    void begin()
    {
        uint32_t value = Idle;
        __atomic_compare_exchange_n(&state, &value, Entering, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    bool press()
    {
        uint32_t value = Entering;
        return __atomic_compare_exchange_n(&state, &value, Pressed, false, __ATOMIC_ACQ_REL,
                                           __ATOMIC_ACQUIRE) || value == Pressed;
    }

    bool requested() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == Pressed; }
    bool finish() { return __atomic_exchange_n(&state, Idle, __ATOMIC_ACQ_REL) == Pressed; }
};

// The key that put us to sleep may still be held. Wait for release, then
// require a second pressed sample on the short confirmation tick. A failed
// observer transaction cannot be interpreted as a release or a press.
struct Tb710fuWakeFilter {
    bool released;
    bool previousDown;
    bool halfCoverPeriod;

    // Hall stays on the previous 100 ms cadence. A PON confirmation is
    // extra and must not also count as a second reading of an open cover.
    bool coverDue()
    {
        if (previousDown) return false;
        halfCoverPeriod = !halfCoverPeriod;
        return !halfCoverPeriod;
    }

    bool sample(bool valid, bool down)
    {
        if (!valid) {
            previousDown = false;
            return false;
        }
        if (!down) released = true;
        const bool wake = released && previousDown && down;
        previousDown = released && down;
        return wake;
    }
};

// Keep the wake press out of the running key filter through a bounced
// release. A failed read breaks the consecutive-up run, never the guard.
struct Tb710fuWakeRelease {
    bool active;
    bool previousUp;

    bool consume(bool valid, bool down)
    {
        if (!active) return false;
        const bool up = valid && !down;
        if (up && previousUp) active = false;
        previousUp = up;
        return true;
    }
};

#endif
