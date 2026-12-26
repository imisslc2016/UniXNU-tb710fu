// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace tb710fu_torch {
enum Result { Applied, OffAfterFailure, RetryOff };

// Call under the same lock as the PMIC writes. Thermal protection remains
// with the PMIC. This additional timeout is a continuous-use limit.
struct Gate {
    bool suspended;
    bool terminal;
    bool retryOff;
    bool configured;

    bool permit(bool worker, uint64_t now, uint64_t deadline) const {
        return worker && !suspended && !terminal && !retryOff && (!deadline || now < deadline);
    }
    bool expired(uint64_t now, uint64_t deadline, bool resumedBus = false) const {
        // During DarkWake the key poller can confirm SPMI access before
        // FullWake. Allow only a failed shutdown, never a fresh enable.
        return !terminal && (!suspended || (retryOff && resumedBus)) &&
               deadline && now >= deadline;
    }
    void park(bool stop) { suspended = true; terminal |= stop; }
    void resume() { if (!terminal) suspended = false; }
    uint64_t after(Result result, int ma, uint64_t now, uint64_t deadline, uint64_t duration) {
        retryOff = result == RetryOff;
        if (retryOff) return now + 250000000ull;
        configured = true; // Applied or confirmed off after a failed enable
        if (result != Applied || ma <= 0) return 0;
        return deadline ? deadline : now + duration; // brightness changes cannot extend the timeout
    }
};

// One 5 mA step per channel. This is a register target, never a measurement.
inline uint8_t channelCode(int ma) {
    const unsigned steps = ma > 0 ? (unsigned)ma / 10u : 0u;
    return (uint8_t)(steps > 128u ? 127u : (steps ? steps - 1u : 0u));
}
inline int targetMa(const Gate &gate, int ma) {
    if (gate.retryOff || !gate.configured) return -1;
    return ma > 0 ? (channelCode(ma) + 1) * 10 : 0;
}

// Serialized by the caller. Never advance to enable after a failed transfer.
template<class Read, class Write>
Result apply(int ma, Read read8, Write write8)
{
    /* TB710FU rear flash uses channels 1 & 4 (0-based indices 0 and 3, mask 0x09)
     * on PM8550 MVFLASH 4-ch (leds-qcom-flash.c mvflash_4ch_regs). */
    constexpr uint8_t kChanMask = (1u << 0) | (1u << 3);
    constexpr uint8_t kRegChanTimer0 = 0x3Eu;
    constexpr uint8_t kRegITarget0   = 0x42u;
    constexpr uint8_t kRegModuleEn   = 0x46u;
    constexpr uint8_t kRegIRes       = 0x49u;
    constexpr uint8_t kRegStrobe0    = 0x4Au;
    constexpr uint8_t kRegChanEn     = 0x4Eu;

    uint8_t curChanEn = 0;
    const bool known = read8(kRegChanEn, &curChanEn) == 0;
    // MODULE_EN is common to all four outputs. Leave a sibling's module
    // running during reconfiguration, teardown and failed-enable rollback.
    // With no channel snapshot retain the emergency module-off fallback.
    const bool shared = known && (curChanEn & 0x06u);
    const auto stop = [&]() {
        const bool channels = known && write8(kRegChanEn, (uint8_t)(curChanEn & ~kChanMask)) == 0;
        const bool module = shared || write8(kRegModuleEn, 0) == 0;
        return channels && module;
    };
    if (!stop()) return RetryOff;
    if (!ma) return Applied;
    if (shared) {
        // Do not energize stale sibling bits if another owner left the
        // module disabled. The two torch channels are already off.
        uint8_t module = 0;
        if (read8(kRegModuleEn, &module) != 0 || !(module & 0x80u))
            return OffAfterFailure;
    }

    /* Split total current across 2 channels with 5 mA/step torch resolution */
    const uint8_t itarget = channelCode(ma);

    uint8_t ires = 0;
    if (read8(kRegIRes, &ires) != 0) return OffAfterFailure;
    ires |= kChanMask;
    int rc = 0;
    if (!rc) rc = write8(kRegITarget0 + 0u, itarget);
    if (!rc) rc = write8(kRegITarget0 + 3u, itarget);
    if (!rc) rc = write8(kRegIRes, ires);
    if (!rc) rc = write8(kRegChanTimer0 + 0u, 0x00u); /* disable flash timeout for torch */
    if (!rc) rc = write8(kRegChanTimer0 + 3u, 0x00u);
    if (!rc && !shared) rc = write8(kRegModuleEn, 0x80u);        /* MODULE_EN bit 7 */
    if (!rc) rc = write8(kRegStrobe0 + 0u, 0x01u);    /* SW_STROBE | LEVEL | ACTIVE_HIGH */
    if (!rc) rc = write8(kRegStrobe0 + 3u, 0x01u);
    if (!rc) rc = write8(kRegChanEn, (uint8_t)(curChanEn | kChanMask));

    if (!rc) return Applied;
    return stop() ? OffAfterFailure : RetryOff;
}
} // namespace tb710fu_torch
