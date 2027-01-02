# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise PMIC discovery, PON setup and IRQ publication without hardware."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "package/Tb710fuSleepLpm.cpp"


def part(start, end):
    body = SOURCE.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:body.index(end, pos)]


class LpmPmicInit(unittest.TestCase):
    def test_pmic_mapping_and_attach(self):
        program = (
            "#include <cassert>\n#include <cstdint>\n#include <string>\n"
            + part("constexpr uint64_t kSpmiCore =", "// SM8650 Gunyah")
            + part("constexpr uint32_t kWakeSpiPmic =", "constexpr uint32_t kWakeSpiTlmm =")
            + r"""
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnNotReady = -1;
struct IOMemoryMap {
    uint64_t pa;
    uint8_t tag;
    bool live;
    void release() { assert(live); live = false; }
} maps[16];
"""
            + part("struct PmicSrc {", "volatile uint32_t gPmicWakeReason =")
            + r"""
std::string fault;
unsigned used, attaches, pdcWrites, keyWrites, alarmWrites;
volatile uint8_t *mapPageSlice(uint64_t pa, uint64_t, bool, IOMemoryMap **keep) {
    // Core/config are temporary. An APID map retained after a failed
    // allocation must not be dropped or mapped a second time.
    for (unsigned i = 0; i < used; ++i) assert(!maps[i].live || maps[i].pa != pa);
    if (fault == "map" + std::to_string(used)) { fault.clear(); return nullptr; }
    assert(used < 16);
    auto &m = maps[used++];
    m = {pa, 0, true};
    *keep = &m;
    return &m.tag;
}
uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    for (const auto &m : maps) {
        if (&m.tag != base) continue;
        assert(m.live);
        if (m.pa == kSpmiCore) {
            if (!off) return fault == "version" ? 0u : 0x70010000u;
            if (off == 4u) return fault == "empty" ? 0u : 8u;
            if (off == 0x2004u && fault != "missing") return 0x01300u;
            if (off == 0x2008u) return 0x06100u;
            if (off == 0x200cu) return 0x06200u;
        }
        if (m.pa == kSpmiCnfg && off == 4u && fault == "owner") return 3u;
        if (m.pa == kPdcBase && off == kPdcVersion) return fault == "pdc" ? UINT32_MAX : kPdcEnableInConfig;
        return 0;
    }
    assert(false);
}
void wr32(volatile uint8_t *base, uint32_t, uint32_t) {
    if (base == gPdcVa) ++pdcWrites;
    else assert(base == gPmicKey.chn || base == gPmicAlarm.chn);
}
int spmiRead8(volatile uint8_t *, uint8_t, uint8_t *v) { *v = 0; return 0; }
int spmiWrite8(volatile uint8_t *chn, uint8_t, uint8_t) {
    if (chn == gPmicKey.chn) {
        assert(gPmicKey.owner == 0u);
        ++keyWrites;
        return fault == "write" ? -4 : 0;
    }
    assert(chn == gPmicAlarm.chn);
    ++alarmWrites;
    return fault == "rtc" ? -4 : 0;
}
int spmiAlarmOff() { return 0; }
inline uint64_t qtimerTicks() { return 0u; }
int armcpu_spi_mask(uint32_t id, bool mask) { assert(id == kWakeSpiPmic && mask); return 0; }
void armcpu_sleep_drop_wake_spi(uint32_t id) { assert(id == kWakeSpiPmic && fault == "storm"); }
int armcpu_spi_attach(uint32_t id, bool edge, void (*fn)(void *), void *ctx, uint32_t *, uint64_t *) {
    assert(id == kWakeSpiPmic && !edge && !attaches);
    ++attaches;
    if (fault == "storm") for (unsigned i = 0; i < 1000; ++i) fn(ctx);
    return fault == "attach" ? -1 : 0;
}
"""
            + part("void spmiArmSrc(", "int spmiAlarmOff()")
            + part("void dropForeign()", "bool gSleepConfigBusy =")
            + r"""
int main(int argc, char **argv) {
    assert(argc == 2);
    fault = argv[1];
    bool ready = ensurePmicIrqInited();
    if (std::string(argv[1]).find("map") == 0) {
        assert(fault.empty());
        assert(!ready && !attaches && !pdcWrites && !alarmWrites && !keyWrites);
        ready = ensurePmicIrqInited();
    }
    for (const auto &m : maps) if (m.pa == kSpmiCore || m.pa == kSpmiCnfg) assert(!m.live);
    assert(ready == (pmicRoute() == PmicArmed) && gPmicInited);
    if (fault.empty() || fault == "rtc") {
        assert(ready && attaches == 1 && gPmicKey.rc == 0 && pdcWrites == 1);
        assert((gPmicAlarm.rc < 0) == (fault == "rtc"));
    } else if (fault == "storm" || fault == "attach") {
        assert(!ready && attaches == 1 && (pmicRoute() == PmicStorm) == (fault == "storm"));
    } else {
        assert(!ready && !attaches && !pdcWrites && !alarmWrites);
        assert(keyWrites == (fault == "write" ? 1u : 0u));
    }
    const auto count = used, writes = keyWrites;
    assert(ensurePmicIrqInited() == ready && used == count && keyWrites == writes);
}
"""
        )
        with tempfile.TemporaryDirectory() as temp:
            src = Path(temp) / "pmic.cpp"
            exe = src.with_suffix(".exe" if os.name == "nt" else ".out")
            src.write_text(program, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-UNDEBUG", str(src), "-o", str(exe)], check=True)
            cases = ["version", "empty", "missing", "owner", "pdc", "write", "attach", "storm", "rtc"]
            # Seven required maps up to and including the PON channel.
            for fault in cases + [f"map{i}" for i in range(7)]:
                with self.subTest(fault=fault):
                    subprocess.run([str(exe), fault], check=True)
