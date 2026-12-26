// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <cassert>
#include <cstring>
#include "../tools/tb710fu-touch-suite/OPDTouchControl/TB710FUMotion.h"

static int turn(const char *gravity, const char *accel, int expectedReads)
{
    int reads = 0;
    int result = tbReadQuarterTurnWith([&](const char *name, char *buf, size_t len) {
        const bool first = ++reads == 1;
        assert(!std::strcmp(name, first ? "kern.tb710fu_gravity" : "kern.tb710fu_accel"));
        const char *value = first ? gravity : accel;
        if (!value) return false;
        assert(std::strlen(value) < len);
        std::memcpy(buf, value, std::strlen(value));
        return true;
    });
    assert(reads == expectedReads);
    return result;
}

int main()
{
    assert(turn("9807,0,0", "0,9807,0", 1) == 0);
    assert(turn("0,9807,0", nullptr, 1) == 1);
    assert(turn("-9807,0,0", nullptr, 1) == 2);
    assert(turn("0,-9807,0", nullptr, 1) == 3);
    assert(turn("0,0,9807", "9807,0,0", 1) == -1);
    assert(turn("6900,6900,0", "9807,0,0", 1) == -1);
    assert(turn("unavailable", "9807,0,0", 2) == 0);
    assert(turn("0,9807,0x", "0,-9807,0", 2) == 3);
    assert(turn(nullptr, "-9807,0,0", 2) == 2);
    assert(turn(nullptr, "unavailable", 2) == -1);
    assert(tbQuarterTurn(6500, 0, 0) == -1);
    assert(tbQuarterTurn(6501, -4000, 0) == -1);
    assert(tbQuarterTurn(6501, -3999, -7500) == 0);
    assert(tbQuarterTurn(-6501, 0, 7501) == -1);
    assert(tbQuarterTurn(0, 9807, INT32_MIN) == -1);

    // An unseen, expired or future sample cannot drive rotation.
    assert(!tbMotionFresh(5000, 0));
    assert(tbMotionFresh(5999, 5000));
    assert(!tbMotionFresh(6000, 5000));
    assert(!tbMotionFresh(5000, 5001));
    assert(tbMotionRetryDue(false, 5100, 5000, 0));  // wake
    assert(!tbMotionRetryDue(true, 8099, 5100, 0));
    assert(tbMotionRetryDue(true, 8100, 5100, 0));   // first event missed
    assert(!tbMotionRetryDue(true, 10500, 5100, 10400));
    assert(tbMotionRetryDue(true, 13400, 5100, 10400)); // was live, now silent
    assert(!tbMotionRetryDue(true, 13450, 13400, 10400)); // no retry storm
    assert(!tbMotionRetryDue(true, 17000, 13400, 16950)); // recovered
    std::puts("PASS TB710FU motion freshness, retry and four-way rotation");
}
