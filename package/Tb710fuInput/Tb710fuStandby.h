// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_STANDBY_H
#define TB710FU_STANDBY_H

#include <stdint.h>

// The key that put us to sleep may still be held. Wait for release, then
// require two consecutive pressed samples at 20 ms intervals. A failed
// observer transaction cannot be interpreted as a release or a press.
struct Tb710fuWakeFilter {
    bool released;
    bool previousDown;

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

// PMK8550 supplies 32-bit little-endian seconds, without a Unix epoch.
// Only the PM callback anchors the clock. The HID poller can run before
// clock_wakeup_calendar_legacy() and must never rebase it at that point.
struct Tb710fuWakeClock {
    uint32_t raw;
    uint64_t seconds;
    uint32_t micros;

    template <typename ReadByte>
    static bool sample(ReadByte readByte, uint32_t &out)
    {
        // No latch. Compare consecutive complete samples so a carry during
        // the first pass can be recovered on the third. Never sleep here.
        uint32_t previous = 0;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            uint32_t value = 0;
            for (unsigned i = 0; i < 4; ++i) {
                uint8_t byte = 0;
                if (!readByte((uint8_t)(0x48u + i), byte)) return false;
                value |= (uint32_t)byte << (8 * i);
            }
            if (attempt && value - previous <= 1u) {
                out = value;
                return true;
            }
            previous = value;
        }
        return false;
    }

    bool valid() const
    {
        return micros < 1000000u && seconds >= 1704067200ull && seconds <= 2524608000ull;
    }

    bool utc(uint32_t now, uint64_t &sec, uint32_t &usec) const
    {
        // Modular subtraction permits a genuine rollover. Reject a reset,
        // stale data or an uninitialised calendar before publishing anything.
        const uint32_t elapsed = now - raw;
        if (!valid() || elapsed > 30u * 86400u || seconds + elapsed > 2524608000ull) return false;
        sec = seconds + elapsed;
        usec = micros;
        return true;
    }
};

#endif
