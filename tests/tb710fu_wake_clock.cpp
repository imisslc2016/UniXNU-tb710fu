// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuInput/Tb710fuStandby.h"
#include <cassert>
#include <cstdio>

static void sample(uint32_t a, uint32_t b, uint32_t c, int errorAt, unsigned reads, bool ok, uint32_t expected)
{
    const uint32_t input[] = {a, b, c};
    unsigned offset = 0;
    uint32_t result = 42;
    bool success = Tb710fuWakeClock::sample([&](uint8_t reg, uint8_t &byte) {
        assert(offset < 12 && reg == 0x48u + offset % 4);
        const unsigned i = offset++;
        if ((int)i == errorAt) return false;
        byte = (uint8_t)(input[i / 4] >> (8 * (i % 4)));
        return true;
    }, result);
    assert(success == ok && offset == reads && result == (ok ? expected : 42u));
}

int main()
{
    sample(493487, 493487, 0, -1, 8, true, 493487);
    sample(493487, 493488, 0, -1, 8, true, 493488);
    sample(0x1ff, 0x100, 0x100, -1, 12, true, 0x100); // carry during first pass
    sample(UINT32_MAX, 0, 0, -1, 8, true, 0);
    sample(85, 83, 80, -1, 12, false, 0);
    sample(1, 2, 3, 5, 6, false, 0);

    uint64_t sec = 0;
    uint32_t usec = 0;
    Tb710fuWakeClock anchor{493487, 1798438058, 123456};
    assert(anchor.utc(493645, sec, usec) && sec == 1798438216 && usec == 123456);
    assert(anchor.utc(anchor.raw + 30 * 86400, sec, usec));
    assert(!anchor.utc(anchor.raw + 30 * 86400 + 1, sec, usec));
    assert(!anchor.utc(0, sec, usec));
    anchor.raw = UINT32_MAX - 2;
    assert(anchor.utc(1, sec, usec) && sec == 1798438062);
    anchor.seconds = 0;
    assert(!anchor.utc(1, sec, usec));
    anchor.seconds = 2524608000;
    assert(!anchor.utc(1, sec, usec));
    anchor.micros = 1000000;
    assert(!anchor.utc(anchor.raw, sec, usec));
    assert(sec == 1798438062 && usec == 123456);
    puts("PASS bounded PMK8550 reads, torn samples, 158 s sleep, wrap and invalid time");
}
