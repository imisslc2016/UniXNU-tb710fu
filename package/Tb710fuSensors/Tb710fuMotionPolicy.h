// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The TB710FU panel is landscape at zero degrees. The physical accelerometer
// and the fused gravity stream use the same axes, in milli-m/s^2.
static inline int tbQuarterTurn(int32_t x, int32_t y, int32_t z)
{
    if (z > 7500 || z < -7500) return -1;
    if ((x > 6500 || x < -6500) && y > -4000 && y < 4000) return x > 0 ? 0 : 2;
    if ((y > 6500 || y < -6500) && x > -4000 && x < 4000) return y > 0 ? 1 : 3;
    return -1;
}

// SSC produces gravity at 10 Hz and raw IMU data at 20 Hz. After ten missed
// gravity updates let the UI fall back to acceleration. Rate-limit requests
// independently of lifetime event counters, including after screen wake.
static inline bool tbMotionFresh(uint64_t nowMs, uint64_t sampleMs)
{
    return sampleMs != 0 && nowMs >= sampleMs && nowMs - sampleMs < 1000;
}

static inline bool tbMotionRetryDue(bool sent, uint64_t nowMs, uint64_t requestMs, uint64_t sampleMs)
{
    if (!sent) return true;
    if (nowMs >= requestMs && nowMs - requestMs < 3000) return false;
    return sampleMs == 0 || nowMs < sampleMs || nowMs - sampleMs >= 3000;
}
