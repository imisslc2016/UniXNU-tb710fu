// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdio>
#include "../../../package/Tb710fuSensors/Tb710fuMotionPolicy.h"

template <typename ReadVector>
static inline int tbReadQuarterTurnWith(ReadVector readVector) {
    const char *sources[] = { "kern.tb710fu_gravity", "kern.tb710fu_accel" };
    for (const char *name : sources) {
        char buf[64] = {};
        int x, y, z;
        char trailing;
        // A valid flat gravity reading is a deliberate hold. Only an
        // unavailable or malformed reading warrants acceleration fallback.
        if (readVector(name, buf, sizeof(buf) - 1) &&
            std::sscanf(buf, "%d,%d,%d%c", &x, &y, &z, &trailing) == 3)
            return tbQuarterTurn(x, y, z);
    }
    return -1;
}

#if defined(__APPLE__)
#include <sys/sysctl.h>
static inline int tbReadQuarterTurn() {
    return tbReadQuarterTurnWith([](const char *name, char *buf, size_t n) {
        return sysctlbyname(name, buf, &n, nullptr, 0) == 0;
    });
}
#endif
