"""Replay PON and independent volume GPIO samples through the board key filter."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


INPUT = Path(__file__).resolve().parents[1] / "package/Tb710fuInput"

REPLAY = r"""
#include "Tb710fuKeys.h"
#include "Tb710fuInputHardware.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)
static struct tb710fu_key_filter filter;
static struct tb710fu_keys keys = {1, 2, 1, 1};
static unsigned pon_reads, gpio_reads;
static int pon_error, gpio_error;
static uint8_t pon, gpio;

int tb710fu_spmi_find_apid(const struct tb710fu_spmi *s, uint32_t ppid, int *apid)
{
    (void)s; (void)ppid; (void)apid;
    return 3;
}

int tb710fu_spmi_read8(const struct tb710fu_spmi *s, int apid, uint8_t reg, uint8_t *value)
{
    (void)s; (void)reg;
    if (apid == keys.pon_apid) {
        ++pon_reads;
        if (!pon_error) *value = pon;
        return pon_error;
    }
    ++gpio_reads;
    if (!gpio_error) *value = gpio;
    return gpio_error;
}

static int poll_keys(uint8_t raw_pon, int up, uint8_t expected, uint8_t fresh)
{
    unsigned before = pon_reads, before_gpio = gpio_reads;
    uint8_t sample = 0;
    pon = raw_pon;
    gpio_error = up < 0 ? 2 : 0;
    gpio = up ? 0 : TB710FU_PM_GPIO_RT_STS_LOW;
    int rc = tb710fu_keys_sample(NULL, &keys, &sample);
    CHECK(pon_reads == before + 1);
    CHECK(gpio_reads == before_gpio + (keys.have_gpio && !pon_error));
    CHECK(rc == pon_error);
    if (!rc) CHECK(tb710fu_key_filter_step(&filter, sample, 0, 0) == fresh);
    CHECK(filter.stable == expected);
    return 0;
}

int main(void)
{
    const uint8_t power = TB710FU_KEY_SAMPLE_POWER, up = TB710FU_KEY_SAMPLE_VOLUME_UP;
    const uint8_t both = power | TB710FU_KEY_SAMPLE_VOLUME_DOWN;
    const uint8_t p = TB710FU_PON_GEN3_KPDPWR, pd = p | TB710FU_PON_GEN3_RESIN;
    /* GPIO failure cannot discard a new power press or its release. */
    CHECK(!poll_keys(p, -1, 0, 0));
    CHECK(!poll_keys(p, -1, power, power));
    CHECK(!poll_keys(0, -1, power, 0));
    CHECK(!poll_keys(0, 0, 0, 0));
    /* A GPIO error breaks the run of matching press samples. */
    CHECK(!poll_keys(0, 1, 0, 0));
    CHECK(!poll_keys(0, -1, 0, 0));
    CHECK(!poll_keys(0, 1, 0, 0));
    CHECK(!poll_keys(0, 1, up, up));
    /* Keep held volume up stable while both PON keys change. */
    CHECK(!poll_keys(pd, 1, up, 0));
    CHECK(!poll_keys(pd, -1, up | both, both));
    CHECK(!poll_keys(pd, -1, up | both, 0));
    CHECK(!poll_keys(pd, 0, up | both, 0));
    CHECK(!poll_keys(pd, -1, up | both, 0));
    CHECK(!poll_keys(pd, 0, up | both, 0));
    CHECK(!poll_keys(pd, 0, both, 0));
    pon_error = 1;
    CHECK(!poll_keys(0, 1, both, 0));
    pon_error = 0;
    keys.have_gpio = 0;
    CHECK(!poll_keys(0, 0, both, 0));
    CHECK(!poll_keys(0, 0, 0, 0));
    return 0;
}
"""


DEADLINE_TEST = r"""
#include "Tb710fuInputHardware.h"
#include "Tb710fuKeys.h"
#include "Tb710fuTorch.h"
#include <cassert>
#include <cstring>
@FILTER@
@HELPER@

int main() {
    constexpr uint64_t ms = 1000000ull, limit = TB710FU_TORCH_AUTO_OFF_NS;
    constexpr unsigned fast = TB710FU_KEY_POLL_MS, idle = 2 * fast;
    for (unsigned i = 0; i < 4; ++i) {
        auto wait = [i](uint64_t dl, uint64_t now) {
            uint64_t d[4] = {};
            d[i] = dl;
            return keys_poll_wait_ms(false, now, d[0], d[1], d[2], d[3]);
        };
        assert(wait(0, limit) == idle && wait(limit, limit - idle * ms - 1) == idle);
        assert(wait(limit, limit - idle * ms) == fast);
        assert(wait(limit, limit) == fast && wait(limit - 1, limit) == fast);
        assert(wait(UINT64_MAX, UINT64_MAX - 10 * ms) == fast);
        assert(wait(UINT64_MAX, 1) == idle);
    }
    assert(keys_poll_wait_ms(false, 1, limit, 0, ms, limit) == fast);

    tb710fu_torch::Gate gate{};
    uint64_t t = ms;
    auto deadline = gate.after(tb710fu_torch::Applied, 80, t, 0, limit);
    unsigned ticks = 0;
    while (!gate.expired(t, deadline)) {
        t += keys_poll_wait_ms(false, t, 0, 0, 0, deadline) * ms;
        ++ticks;
    }
    assert(t == deadline && ticks == 3001);
    deadline = gate.after(tb710fu_torch::RetryOff, 0, t, deadline, limit);
    while (!gate.expired(t, deadline))
        t += keys_poll_wait_ms(false, t, 0, 0, 0, deadline) * ms;
    assert(t == deadline && gate.retryOff);
    // Two matching samples for each 30 ms tap, at every phase of the idle poll.
    for (unsigned bit = 0; bit < TB710FU_KEY_SAMPLE_COUNT; ++bit) {
        for (unsigned phase = 1; phase <= idle; ++phase) {
            tb710fu_key_filter filter{};
            unsigned hits = 0;
            for (unsigned at = 0; at < 100; ) {
                const uint8_t sample = at >= phase && at < phase + 30 ? 1u << bit : 0u;
                if (tb710fu_key_filter_step(&filter, sample, 0, 0)) ++hits;
                at += keys_poll_wait_ms(sample || filter.stable, at * ms, 0, 0, 0, limit);
            }
            assert(hits == 1 && !filter.stable);
        }
    }
}
"""


class PowerKeysTest(unittest.TestCase):
    def test_independent_gpio_read_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "keys.c"
            source.write_text(REPLAY, encoding="ascii")
            exe = Path(tmp) / ("keys.exe" if os.name == "nt" else "keys")
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(INPUT),
                            str(source), str(INPUT / "Tb710fuKeys.c"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_keys_poll_deadlines(self):
        src = (INPUT / "Tb710fuInputProbe.cpp").read_text(encoding="utf-8")
        start = src.index("static unsigned keys_poll_wait_ms(")
        helper = src[start:src.index("\n}", start) + 2]
        keys = (INPUT / "Tb710fuKeys.c").read_text(encoding="utf-8")
        body = keys[keys.index("uint8_t tb710fu_key_filter_step("):keys.index("unsigned tb710fu_keys_hid_bits(")]
        replay = DEADLINE_TEST.replace("@HELPER@", helper).replace("@FILTER@", body)
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "poll_wait.cpp"
            source.write_text(replay, encoding="utf-8")
            exe = Path(tmp) / ("poll_wait.exe" if os.name == "nt" else "poll_wait")
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            cxxflags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*cxx, *cxxflags, "-UNDEBUG", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(INPUT), str(source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
