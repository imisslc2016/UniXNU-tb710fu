// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace tb710fu_camera {

// No command is a readback from the lens. Track only acknowledged DAC writes
// and never label a pending or failed move as an AF measurement at the target.
constexpr int32_t kFocusUnknown = -1;
constexpr int32_t kCoarseStart = 160;

template<class Write, class Delay>
bool moveFocus(int32_t &applied, int32_t target, Write write, Delay delay)
{
    if (applied < 0 || applied > 1023 || target < 0 || target > 1023) return false;
    constexpr int32_t step = 32;
    while (applied != target) {
        const int32_t diff = target - applied;
        const int32_t next = applied + (diff > step ? step : (diff < -step ? -step : diff));
        if (write(uint16_t(next)) != 0) return false;
        applied = next;
        if (applied != target) delay();
    }
    return true;
}

// Only requested exposure / color targets and scan progress survive an IFE
// handoff. The lens acknowledgement, DMA cursor and stop state never do.
struct ImageSettings {
    uint32_t exposure = 2400u, analogGain = 256u;
    uint32_t ispGain = 256u, awbRGain = 320u, awbBGain = 360u;

    void adjust(bool rear, uint32_t mR, uint32_t mG, uint32_t mB) {
        if (mR > 2u && mG > 2u && mB > 2u) {
            uint32_t tgtR = (mG * 256u) / mR;
            uint32_t tgtB = (mG * 256u) / mB;
            if (tgtR < 192u) tgtR = 192u; else if (tgtR > 580u) tgtR = 580u;
            if (tgtB < 192u) tgtB = 192u; else if (tgtB > 620u) tgtB = 620u;
            awbRGain = (awbRGain * 3u + tgtR) >> 2;
            awbBGain = (awbBGain * 3u + tgtB) >> 2;
        }
        const uint32_t effG = (mG * ispGain) >> 8;
        uint32_t exp = exposure;
        uint32_t gain = analogGain;
        const uint32_t maxExp = rear ? 3180u : 3220u;
        const uint32_t maxGain = rear ? 992u : 2048u;
        if (effG < 34u) {
            if (exp < maxExp)
                exp = (exp * 5u) / 4u + 32u;
            else if (gain < maxGain)
                gain = (gain * 5u) / 4u + 16u;
            else if (ispGain < 768u)
                ispGain = (ispGain * 9u) / 8u + 8u;
        } else if (effG > 72u) {
            if (ispGain > 256u)
                ispGain = (ispGain * 7u) / 8u;
            else if (gain > 64u)
                gain = (gain * 4u) / 5u;
            else if (exp > 32u)
                exp = (exp * 4u) / 5u;
            if (ispGain < 256u) ispGain = 256u;
            if (gain < 64u) gain = 64u;
            if (exp < 24u) exp = 24u;
        }
        if (exp > maxExp) exp = maxExp;
        if (gain > maxGain) gain = maxGain;
        if (ispGain > 768u) ispGain = 768u;
        exposure = exp;
        analogGain = gain;
    }
};

constexpr uint32_t kFocusSettleFrames = 2u;
struct FocusScan {
    uint32_t state = 0;            // 0=idle, 1=coarse, 2=fine, 3=locked
    int32_t  scanPos = 160;
    int32_t  scanEnd = 560;
    int32_t  scanStep = 40;
    int32_t  bestPos = 280;
    uint32_t bestSharp = 0;
    uint32_t lastSharp = 0;
    uint32_t lockSharp = 0;
    uint32_t lockLuma = 0;
    uint32_t settle = 0;
    uint32_t lockFrames = 0;
    uint32_t driftCnt = 0;
    void restart() {
        state = 1u;
        scanPos = kCoarseStart;
        scanEnd = 560;
        scanStep = 40;
        bestPos = 280;
        bestSharp = 0u;
        settle = kFocusSettleFrames;
        lockFrames = 0u;
        driftCnt = 0u;
    }
    int32_t target() const { return state == 3u ? bestPos : scanPos; }

    void measure(uint32_t sharp, uint32_t meanLuma) {
        lastSharp = sharp;

        if (state == 0u) {
            restart();
            return;
        }
        if (state == 1u || state == 2u) {
            if (settle > 0u) {
                --settle;
                return;
            }
            if (sharp > bestSharp) {
                bestSharp = sharp;
                bestPos = scanPos;
            }
            if (scanPos + scanStep <= scanEnd) {
                scanPos += scanStep;
                settle = kFocusSettleFrames;
            } else if (state == 1u) {
                // Transition to fine sweep around coarse peak
                int32_t lo = bestPos - 40;
                int32_t hi = bestPos + 40;
                if (lo < 120) lo = 120;
                if (hi > 640) hi = 640;
                state = 2u;
                scanPos = lo;
                scanEnd = hi;
                scanStep = 10;
                bestSharp = 0u;
                settle = kFocusSettleFrames;
            } else {
                // Lock at peak DAC
                state = 3u;
                lockSharp = bestSharp;
                lockLuma = meanLuma;
                lockFrames = 0u;
                driftCnt = 0u;
            }
            return;
        }

        // Locked: monitor for major scene shift to re-trigger CDAF
        ++lockFrames;
        if (lockFrames < 30u) return;
        const uint32_t lumaDiff = (meanLuma > lockLuma) ? (meanLuma - lockLuma) : (lockLuma - meanLuma);
        const bool lumaShift = (lockLuma > 16u) && (lumaDiff * 5u > lockLuma);
        const bool sharpDrop = (lockSharp > 32u) && (sharp * 100u < lockSharp * 65u);
        if (lumaShift || sharpDrop) {
            if (++driftCnt >= 6u) restart();
        } else {
            driftCnt = 0u;
        }
    }
};

struct StreamSettings {
    ImageSettings image{};
    FocusScan focus{};
    uint32_t focusRevision = 0;  // changed by user focus / scan requests

    void activate(bool rear, bool automatic, const StreamSettings *resume) {
        image = resume ? resume->image : ImageSettings{};
        if (!rear) {
            if (!resume) { image.exposure = 2600u; image.analogGain = 512u; }
            return; // Only the rear camera owns a VCM.
        }
        if (!automatic) { focus.state = 0; return; }
        if (resume && resume->focusRevision == focusRevision && resume->focus.state)
            focus = resume->focus;
        else
            focus.restart();
    }

    // A powered-down VCM must be initialized and acknowledged again. When
    // resuming a shared stream, skip actual DMA frames before the first
    // measurement instead of starting a new two-delivered-frame countdown
    // on every switch. Cold streams retain their original settling behavior.
    uint32_t firstSequence(bool rear, bool resuming, bool acknowledged) {
        if (!rear) return 1u;
        if (!acknowledged) { focus.state = 0; return 1u; }
        if (!resuming) return 1u;
        focus.settle = 0;
        return kFocusSettleFrames + 1u;
    }
};

inline bool frameReady(uint32_t seq, uint32_t previous, uint32_t firstUsable) {
    return seq && seq != previous && (previous || seq >= firstUsable);
}

// Synchronous copies under the camera lock. Never retain pointers to a
// UVC worker's lane, including when the hardware close times out.
int openStream(uint32_t cam, const StreamSettings *resume);
int closeStream(uint32_t cam, StreamSettings *save);

// A timeout reporting a pending close must not release the shared IFE.
inline bool captureBusy(bool active, bool threadExited) { return active || !threadExited; }

} // namespace tb710fu_camera
