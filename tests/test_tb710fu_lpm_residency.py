# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay LPM residency counters, validation, and formatting with mocked HW."""
from pathlib import Path
import os, shlex, subprocess, tempfile, unittest

SOURCE = Path(__file__).resolve().parents[1] / "package/Tb710fuSleepLpm.cpp"
ADSP = SOURCE.parent / "Tb710fuAdsp/Tb710fuAdsp.cpp"


def part(start, end, path=SOURCE):
    body = path.read_text(encoding="utf8")
    p = body.index(start)
    return body[p:body.index(end, p)]


class LpmResidencyTest(unittest.TestCase):
    def test_residency_counters_validation_and_format(self):
        source = (
            "#include <cassert>\n#include <stddef.h>\n#include <stdint.h>\n"
            "#include <stdio.h>\n#include <string.h>\nnamespace {\n"
            + part("struct SocMode {", "struct RpmhVote {")
            + r"""
namespace smem {
struct QcomSmemPartition {};
struct { bool va; } gSmemW = {true};
enum { QcomSmemOk = 0, QCOM_SMEM_HOST_APPS = 0, QCOM_SMEM_HOST_GLOBAL = 0xffff };
int gSmem;
uint32_t sizeBytes, reads;
int qcom_smem_partition(int *, uint16_t, uint16_t, QcomSmemPartition *) { return 0; }
int qcom_smem_find(int *, QcomSmemPartition *, uint16_t, uint32_t *, uint32_t *n) {
    *n = sizeBytes;
    return 0;
}
uint32_t qcom_smem_read32(int *, uint32_t off) { ++reads; return off; }
"""
            + part('extern "C" int tb710fu_adsp_smem_peek(', 'extern "C" void tb710fu_adsp_probe(', ADSP)
            + r"""
} // namespace smem
volatile uint8_t *gStatsVa = nullptr, statsDummy;
SocMode gBefore[kResidencyModes] = {};
uint64_t gWindowStart = 0, nowTicks = 0;
uint32_t gWindowState = 0, rd32Calls = 0;
Residency gResidency = {};
constexpr uint32_t kMs = 19200u;
struct Slot { uint32_t tag, cnt, hi, lo; int hiChurn, cntChurn; } slots[3];
struct Sub { int rc; bool torn; uint32_t w[8]; } apssSub, adspSub;
uint32_t smemReads, gAdspAwakeMask, gAdspWaitMs, pauses, sleepAfter, wakeAfter;
constexpr uint32_t kWakeSpiPmic = 513;
uint32_t armcpu_gic_spi_status(uint32_t id) { assert(id == kWakeSpiPmic); return pauses >= wakeAfter ? 3u : 2u; }
int (*tb710fu_adsp_smem_peek)(uint16_t, uint16_t, uint32_t *, uint32_t) = nullptr;

uint64_t qtimerTicks() { return nowTicks; }
uint32_t rd32(volatile uint8_t *, uint32_t off) {
    ++rd32Calls;
    if (off < 0x48u || off >= 0xa8u) return 0u;
    auto &s = slots[(off - 0x48u) / 0x20u];
    const uint32_t r = (off - 0x48u) % 0x20u;
    if (r == 0u) return s.tag;
    if (r == 4u) { uint32_t v = s.cnt; if (s.cntChurn > 0) { --s.cntChurn; ++s.cnt; } return v; }
    if (r == 0x18u) return s.lo;
    if (r == 0x1cu) { uint32_t v = s.hi; if (s.hiChurn > 0) { --s.hiChurn; ++s.hi; s.lo = 7u; } return v; }
    return 0u;
}
int mockSmemPeek(uint16_t host, uint16_t item, uint32_t *out, uint32_t count) {
    assert(++smemReads < 2000);
    Sub *s = (host == 0xffffu && item == 631u) ? &apssSub : (host == 2u && item == 606u) ? &adspSub : nullptr;
    if (!s || s->rc != 8 || count < 8u) return s ? s->rc : -1;
    memcpy(out, s->w, 8u * sizeof(uint32_t));
    if (s->torn) { s->torn = false; ++s->w[6]; }
    return 8;
}
Sub makeSub(uint32_t c, uint64_t in, uint64_t out, uint64_t acc, int rc = 8, bool torn = false) {
    auto lo = [](uint64_t v) { return static_cast<uint32_t>(v); };
    auto hi = [](uint64_t v) { return static_cast<uint32_t>(v >> 32); };
    return {rc, torn, {0u, c, lo(in), hi(in), lo(out), hi(out), lo(acc), hi(acc)}};
}
void spinUs(uint32_t us) {
    nowTicks += us * 96ull / 5;
    if (++pauses == sleepAfter) adspSub = makeSub(4, nowTicks, 1, 80);
}
"""
            + part("void readSocModes(SocMode out[3]) {", "volatile uint8_t *mapPageSlice(")
            + part("SocMode readSubsystem(", "inline void spinUs(")
            + part("// Read subsystem sleep stats", "bool ensureUfsMapped()")
            + part("int formatResidency(", "int lpmStatsSysctl(")
            + r"""
} // namespace

int main() {
    // A short SMEM record must not be padded into a valid zero duration.
    uint32_t words[8] = {};
    smem::sizeBytes = 31;
    assert(smem::tb710fu_adsp_smem_peek(2, 606, words, 8) < 0 && !smem::reads);
    smem::sizeBytes = 32;
    assert(smem::tb710fu_adsp_smem_peek(2, 606, words, 8) == 8 && smem::reads == 8 && words[7] == 28);

    SocMode m[3];
    // Missing map: no reads/allocation, all invalid.
    gStatsVa = nullptr; rd32Calls = 0u; readSocModes(m);
    assert(rd32Calls == 0u && !m[0].valid && !m[1].valid && !m[2].valid);

    // Valid AOSD/CXSD/DDR tags, valid zero, rollover & bounded retries.
    gStatsVa = &statsDummy;
    slots[0] = {0x44534f41u, 0u, 0u, 0u, 0, 0};            // AOSD valid zero
    slots[1] = {0x64737863u, 5u, 1u, 0xfffffff0u, 1, 0};   // cxsd hi rollover settles
    slots[2] = {0x20524444u, 8u, 0u, 42u, 0, 1};           // DDR  count churn settles
    readSocModes(m);
    assert(m[0].valid && !m[0].count && !m[0].accum);
    assert(m[1].valid && m[1].count == 5u && m[1].accum == ((2ull << 32) | 7ull));
    assert(m[2].valid && m[2].count == 9u && m[2].accum == 42ull);
    slots[0] = {0xdeadbeefu, 1u, 0u, 10u, 0, 0};           // bad tag
    slots[1] = {0x64737863u, 5u, 1u, 0u, 6, 0};            // hi churn exhausts retries
    slots[2] = {0x20726464u, 5u, 0u, 10u, 0, 6};           // count churn exhausts retries
    rd32Calls = 0u; readSocModes(m);
    assert(!m[0].valid && !m[1].valid && !m[2].valid && rd32Calls == 30u);

    // SMEM: missing symbol, error/short/torn/zero/future, stale APSS, ongoing ADSP, overflow.
    nowTicks = 1000u * kMs;
    tb710fu_adsp_smem_peek = nullptr; assert(!readSubsystem(0xffffu, 631u).valid);
    tb710fu_adsp_smem_peek = mockSmemPeek;
    const Sub badApss[] = {
        makeSub(1u, 10u, 20u, 10u, -1), makeSub(1u, 10u, 20u, 10u, 4),
        makeSub(1u, 10u, 20u, 10u, 8, true), makeSub(0u, 0u, 0u, 0u),
        makeSub(1u, nowTicks + 1u, 20u, 5u), makeSub(1u, 10u, nowTicks + 1u, 5u),
        makeSub(2u, 500u * kMs, 400u * kMs, 50u * kMs), // stale APSS (in > out)
    };
    for (const Sub &s : badApss) { apssSub = s; assert(!readSubsystem(0xffffu, 631u).valid); }
    adspSub = makeSub(3u, 900u * kMs, 800u * kMs, 50u * kMs);
    const SocMode ad = readSubsystem(2u, 606u);
    assert(ad.valid && ad.count == 3u && ad.accum == 150u * kMs);
    adspSub = makeSub(3u, 900u * kMs, 800u * kMs, UINT64_MAX - 10u);
    assert(!readSubsystem(2u, 606u).valid);

    // Cycle 1 (armed): AOSD valid, CXSD valid zero, DDR missing, APSS valid, ADSP ongoing.
    nowTicks = 1000u * kMs;
    slots[0] = {0x64736f61u, 10u, 0u, 200u * kMs, 0, 0};
    slots[1] = {0x64737863u, 20u, 0u, 300u * kMs, 0, 0};
    slots[2] = {0u, 0u, 0u, 0u, 0, 0};
    apssSub = makeSub(4u, 500u * kMs, 600u * kMs, 100u * kMs);
    adspSub = makeSub(7u, 950u * kMs, 900u * kMs, 400u * kMs);
    beginResidency(0x0100c344u);
    nowTicks = 1100u * kMs; slots[0].cnt = 11u; slots[0].lo = 260u * kMs;
    apssSub = makeSub(5u, 1010u * kMs, 1090u * kMs, 180u * kMs);
    endResidency();
    auto &r = gResidency;
    assert(r.cycles == 1u && r.armed == 1u && r.valid == 1u && r.ticks == 100u * kMs && r.lastTicks == 100u * kMs);
    assert(r.lastState == 0x0100c344u && r.lastMask == 0x1bu);
    assert(r.samples[kCxsd] == 1u && !r.last[kCxsd] && !r.samples[kDdr]);
    assert(r.last[kAosd] == 60u * kMs && r.lastCount[kAosd] == 1u && r.last[kApss] == 80u * kMs && r.last[kAdsp] == 100u * kMs);

    // Cycle 2 (WFI): counter reset, regressing accum, overlong span, stale APSS, valid ADSP.
    nowTicks = 2000u * kMs;
    slots[0] = {0x64736f61u, 10u, 0u, 500u * kMs, 0, 0};
    slots[1] = {0x64737863u, 20u, 0u, 500u * kMs, 0, 0};
    slots[2] = {0x20726464u, 30u, 0u, 500u * kMs, 0, 0};
    apssSub = makeSub(5u, 1500u * kMs, 1600u * kMs, 180u * kMs);
    adspSub = makeSub(8u, 1900u * kMs, 1950u * kMs, 600u * kMs);
    beginResidency(0u);
    nowTicks = 2050u * kMs;
    slots[0].cnt = 9u;  slots[0].lo = 510u * kMs;                // counter reset
    slots[1].cnt = 21u; slots[1].lo = 490u * kMs;                // regressing accum
    slots[2].cnt = 31u; slots[2].lo = 550u * kMs + 1u;           // overlong (> span)
    apssSub = makeSub(6u, 2040u * kMs, 2030u * kMs, 190u * kMs); // stale APSS
    adspSub = makeSub(9u, 2010u * kMs, 2030u * kMs, 620u * kMs); // valid
    endResidency();
    assert(r.cycles == 2u && r.armed == 1u && r.valid == 2u && r.ticks == 150u * kMs && !r.lastState && r.lastMask == 0x10u);
    assert(r.samples[kAosd] == 1u && r.samples[kCxsd] == 1u && !r.samples[kDdr] && r.samples[kApss] == 1u && r.samples[kAdsp] == 2u);
    assert(r.total[kAosd] == 60u * kMs && r.total[kApss] == 80u * kMs && r.total[kAdsp] == 120u * kMs && r.last[kAdsp] == 20u * kMs);
    assert(!r.last[kAosd] && !r.last[kCxsd] && !r.last[kDdr] && !r.last[kApss]);

    // Format output and small-buffer failures.
    char buf[512];
    const char *want =
        " res_v=1 res_cycles=2 res_armed=1 res_valid=2 res_ms=150 last_state=0 last_mask=0x10 last_ms=50"
        " aosd_ok=1 aosd_ms=60 last_aosd_ms=0 cxsd_ok=1 cxsd_ms=0 last_cxsd_ms=0"
        " ddr_ok=0 ddr_ms=0 last_ddr_ms=0 apss_ok=1 apss_ms=80 last_apss_ms=0 adsp_ok=2 adsp_ms=120 last_adsp_ms=20";
    const int n = formatResidency(buf, sizeof(buf), r, r.cycles);
    assert(n == static_cast<int>(strlen(want)) && strcmp(buf, want) == 0);
    const size_t caps[] = {0u, 32u, 110u, static_cast<size_t>(n)};
    for (size_t cap : caps) assert(formatResidency(buf, cap, r, r.cycles) == -1);
    assert(formatResidency(buf, static_cast<size_t>(n) + 1u, r, r.cycles) == n);

    // Cycle 3 (armed): invalid clock window (end < start) rejected without accumulation.
    nowTicks = 3000u * kMs; beginResidency(0x00000004u);
    nowTicks = 2999u * kMs; slots[2].cnt = 32u; slots[2].lo = 560u * kMs;
    endResidency();
    assert(r.cycles == 3u && r.armed == 2u && r.valid == 2u && r.ticks == 150u * kMs && !r.lastTicks && !r.lastMask);
    assert(r.lastState == 0x00000004u && !r.samples[kDdr] && r.total[kAdsp] == 120u * kMs && !r.last[kAdsp] && !r.lastCount[kAdsp]);

    // Only coherent, positive evidence of ADSP rest permits bus voting.
    // Missing WPSS and SOCCP remain visible separately in the diagnostic.
    wakeAfter = sleepAfter = UINT32_MAX;
    tb710fu_adsp_smem_peek = nullptr;
    assert(!waitAdspRest() && (gAdspAwakeMask & 0x200u) && !pauses);
    tb710fu_adsp_smem_peek = mockSmemPeek;
    adspSub = makeSub(3, 5, 1, 70, 4);
    assert(!waitAdspRest() && (gAdspAwakeMask & 0x200u) && !pauses);
    adspSub = makeSub(3, 5, 1, 70, 8, true);
    assert(!waitAdspRest() && (gAdspAwakeMask & 0x200u) && !pauses);
    adspSub = makeSub(3, 5, 10, 70); sleepAfter = 4;
    assert(waitAdspRest() && gAdspAwakeMask == 0x500u && pauses == 4 && gAdspWaitMs == 4u);
    assert(waitAdspRest() && gAdspWaitMs == 0u && pauses == 4);
    adspSub = makeSub(3, 5, 10, 70); pauses = 0; sleepAfter = UINT32_MAX; wakeAfter = 2;
    assert(!waitAdspRest() && (gAdspAwakeMask & 2u) && pauses == 2 && gAdspWaitMs == 2);
    pauses = smemReads = 0; wakeAfter = UINT32_MAX;
    assert(!waitAdspRest() && (gAdspAwakeMask & 2u) && gAdspWaitMs <= 500 && gAdspWaitMs >= 499);
    assert(smemReads <= 1004); // two reads per ms and one check of each other subsystem

    // An empty SMEM baseline is usable only for one fully witnessed
    // APSS interval. Cross the 32-bit low word between enter and exit.
    constexpr uint64_t start = (1ull << 32) - 40ull;
    constexpr uint32_t e3 = 0x0100c344u;
    const Sub empty = makeSub(0, 0, 0, 0);
    const Sub first = makeSub(1, start + 20, start + 60, 40);
    auto initial = [&](Sub before, Sub after, uint32_t state = e3) {
        gResidency = {};
        smemReads = 0;
        slots[0] = slots[1] = slots[2] = {};
        nowTicks = start;
        apssSub = adspSub = before;
        beginResidency(state);
        nowTicks += 100;
        apssSub = adspSub = after;
        endResidency();
        assert(r.cycles == 1 && r.lastTicks == 100 && !r.samples[kAdsp]);
        return r.lastMask;
    };
    assert(initial(empty, first) == (1u << kApss));
    assert(r.lastCount[kApss] == 1 && r.samples[kApss] == 1 && r.total[kApss] == 40);
    beginResidency(e3);
    nowTicks += 100;
    apssSub = makeSub(2, start + 130, start + 160, 70);
    endResidency();
    assert(r.cycles == 2 && r.samples[kApss] == 2 && r.total[kApss] == 70);
    assert(!initial(empty, first, 0) && !initial(empty, empty));
    assert(!initial(makeSub(0, 0, 0, 0, -1), first));
    assert(!initial(makeSub(0, 0, 0, 0, 4), first));
    assert(!initial(makeSub(0, 0, 0, 0, 8, true), first));
    assert(!initial(empty, makeSub(1, start - 1, start + 39, 40)));
    assert(!initial(empty, makeSub(1, start, start + 101, 101)));
    assert(!initial(empty, makeSub(1, start + 20, start + 60, 41)));
    assert(!initial(empty, makeSub(1, start + 20, start + 20, 0)));
    assert(!initial(empty, makeSub(2, start + 20, start + 60, 40)));
}
"""
        )
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "lpm_residency.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-UNDEBUG", str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    unittest.main()
