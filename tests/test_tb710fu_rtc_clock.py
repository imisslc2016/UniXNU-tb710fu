# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the XNU wake-clock reader, including an RTC carry between SPMI bytes."""
from pathlib import Path
import os, shlex, subprocess, tempfile, unittest

PROBE = Path(__file__).resolve().parents[1] / "package/Tb710fuInput/Tb710fuInputProbe.cpp"


class RtcClockRead(unittest.TestCase):
    def test_counter(self):
        body = PROBE.read_text(encoding="utf8")
        start = body.index("bool rtc_read_counter(uint32_t *out)\n{")
        end = body.index("\nvoid rtc_update_anchor(void)", start)
        source = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
struct { bool core; } gSpmi = {true};
int gRtcApid = 7;
uint8_t gRtcCtrl, gRtcOwner;
char gRtcStatus[224];
unsigned reads, sleeps;
void IOSleep(unsigned ms) { assert(ms == 1); ++sleeps; }

struct Sample { uint32_t value; int failByte = -1; };
const Sample *next, *end;
int tb710fu_spmi_read8(void *io, int apid, uint8_t reg, uint8_t *v) {
    assert(io == &gSpmi && apid == 7 && next != end && reg >= 0x48 && reg <= 0x4b);
    ++reads;
    const int byte = reg - 0x48;
    if (next->failByte == byte) { ++next; return 1; }
    *v = uint8_t(next->value >> (8 * byte));
    if (byte == 3) ++next;
    return 0;
}
""" + body[start:end] + r"""
void check(std::initializer_list<Sample> seq, bool ok, uint32_t value, unsigned pauses = 0) {
    next = seq.begin();
    end = seq.end();
    reads = sleeps = 0;
    uint32_t raw = 42;
    assert(rtc_read_counter(&raw) == ok);
    assert(next == end && reads <= 16 && sleeps == pauses);
    assert(raw == (ok ? value : 42));
    if (!ok) assert(strstr(gRtcStatus, "attempts=4 result=read_fail"));
}
int main() {
    assert(!rtc_read_counter(nullptr));
    uint32_t raw = 42;
    gRtcApid = -1;
    assert(!rtc_read_counter(&raw) && raw == 42 && !reads && !sleeps);
    gRtcApid = 7;
    check({{123}, {123}}, true, 123);
    for (uint32_t before : {0xffu, 0xffffu, 0xffffffu, 0xffffffffu}) {
        uint32_t after = before + 1u;
        check({{before}, {after}}, true, after);
        // Low byte from before the carry, high bytes from after.
        check({{after | 0xffu}, {after}, {after}}, true, after);
    }
    for (int byte = 0; byte < 4; ++byte) {
        Sample fault = {0, byte};
        check({{100}, fault, {101}}, true, 101, 1);
        check({fault, fault, fault, {101}}, false, 0, 3);
        check({fault, fault, fault, fault}, false, 0, 3);
    }
    check({{100}, {200}, {100}, {200}}, false, 0);
    check({{101}, {100}, {99}, {98}}, false, 0);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "clock.cpp"
            path.write_text(source, encoding="utf8")
            exe = path.with_suffix(".exe")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-UNDEBUG", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
