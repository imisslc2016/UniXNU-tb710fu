# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the board's L3 vote and both sleep callbacks against an EPSS LUT."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest


class L3Sleep(unittest.TestCase):
    def test_vote_round_trip(self):
        source = (Path(__file__).resolve().parents[1] / "package/Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")

        def section(start, end):
            i = source.index(start)
            return source[i:source.index(end, i)]

        constants = re.findall(
            r"^constexpr \w+ (?:kDomains|kRegL3Vote|kRegFreqLut|kLutEntries|kXoKHz|kGpllHalfKHz) = .*?;",
            source, re.MULTILINE)
        parts = [r"""
#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "Tb710fuPowerPolicy.h"
struct IOMemoryMap;
struct sysctl_oid {};
""", *constants,
            section("struct sysctl_oid gPowerModeOid;", "struct sysctl_oid gSleepCpuOid;"),
            section("struct Window {", "struct LlccCpussState {"),
            section("inline uint32_t lutKHz(", "// SM8650 CPU TSENS"),
            r"""
Window gDomain[kDomains], gL3;
Levels gLevels[kDomains], gL3Levels;
uint32_t gCapKHz, gFloorKHz, lut[kLutEntries], row, writes;
uint32_t gFramingCached, gTouchActiveCached, gCurBusyPm[kDomains];
uint64_t gSubmitStart, gWiActiveEnd;
bool held, *gLock = &held;
void IOLockLock(bool *p) { assert(!*p); *p = true; }
void IOLockUnlock(bool *p) { assert(*p); *p = false; }
struct { bool ready; unsigned curLevel; } gDdr{};
TbPower::QuantumPeakWindow gQuantumPeak{};
TbPower::GpuSample gDcvsSample{};
const TbPower::GpuSample *tb710fu_dcvs_sample() { return &gDcvsSample; }
bool sendCpuDdrVote(unsigned) { assert(false); return false; }
void setDomainLevel(unsigned, unsigned) { assert(false); }
uint64_t mach_absolute_time() { return 1; }
void tb710fu_governor_policy_changed() { assert(!held); }
uint32_t rd32(uintptr_t base, uint32_t reg) {
    const unsigned i = (reg - kRegFreqLut) / 4;
    assert(base == gL3.va && i < kLutEntries);
    return lut[i];
}
void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    assert(held && base == gL3.va && reg == kRegL3Vote);
    row = value;
    ++writes;
}
""",
            section("void buildLevels(", "inline bool filterTurboForDomain("),
            section("void setL3Level(", "void initEnabledWindows(")]
        # The domain-lock variant uses the same L3 code. No CPU window is mapped here.
        if "uint32_t sleepCycle()" in source:
            parts += [section("uint32_t sleepCycle()", "uint32_t votedMHz("), r"""
struct IOSimpleLock {};
using IOInterruptState = unsigned;
IOSimpleLock *gPerfVoteLock[kDomains];
uint32_t gPerfCapLevel[kDomains];
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { assert(false); return 0; }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) { assert(false); }
"""]
        parts += [section('extern "C" void tb710fu_cpu_sleep_prepare(', "// The touch and display workloops"),
                  r"""
void check(std::initializer_list<unsigned> multipliers, unsigned floorMHz, unsigned capMHz,
           std::initializer_list<unsigned> rows) {
    unsigned n = 0;
    for (auto m : multipliers) lut[n++] = (1u << 30) | m;
    if (n < kLutEntries) lut[n] = lut[n - 1]; // EPSS repeats the last frequency
    gFloorKHz = floorMHz * 1000;
    gCapKHz = capMHz * 1000;
    gL3.va = 1;
    buildLevels(gL3, gL3Levels, false);
    assert(gL3Levels.count == rows.size());
    gL3.voted = -1;
    writes = 0;
    gSubmitStart = 42;
    gQuantumPeak.publish(42, sleepCycle(), TbPower::Performance);
    assert(gQuantumPeak.stamp);
    tb710fu_cpu_sleep_prepare();
    assert(!gSubmitStart && !gQuantumPeak.stamp);
    tb710fu_cpu_sleep_resume();
    assert(!gSubmitStart);
    assert(writes == 0 && strstr(gSleepCpuReport, "l3=-1 restore=0"));
    unsigned at = 0;
    for (auto expected : rows) {
        gL3.voted = -1;
        writes = 0;
        IOLockLock(gLock);
        setL3Level(at);
        setL3Level(at);
        IOLockUnlock(gLock);
        assert(row == expected && writes == 1);
        const auto freq = gL3.votedKHz;
        tb710fu_cpu_sleep_prepare();
        tb710fu_cpu_sleep_prepare();
        assert(row == *rows.begin() && gL3.votedKHz == lutKHz(lut[row]));
        tb710fu_cpu_sleep_resume();
        tb710fu_cpu_sleep_resume();
        assert(row == expected && gL3.votedKHz == freq && freq == lutKHz(lut[row]));
        assert(!held && writes == (at ? 3u : 1u));
        ++at;
    }
}
int main() {
    check({16,32,48,64}, 0, 0, {0,1,2,3});
    check({16,32,48,64}, 500, 0, {1,2,3});  // shifted and out-of-range raw rows
    check({32,16,48,64}, 0, 0, {1,0,2,3});  // raw row zero is not the floor
    check({16,64,32,48}, 0, 1000, {0,2,3});
    check({16,32,48,64}, 1500, 0, {3});
    check({16,32,48,64}, 0, 100, {});  // cap excludes the entire LUT
}
"""]
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "l3.cpp"
            cpp.write_text("\n".join(parts), encoding="utf-8")
            exe = cpp.with_suffix(".exe")
            cmd = shlex.split(os.environ.get("CXX", "c++")) + shlex.split(os.environ.get("CXXFLAGS", ""))
            include = Path(__file__).resolve().parents[1] / "package"
            subprocess.run([*cmd, "-std=c++17", "-I", str(include), str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
