# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay RPMh wake vote snapshot and sleep/wake TCS programming on mocked MMIO."""
from pathlib import Path
import os, shlex, subprocess, tempfile, unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "package/Tb710fuSleepLpm.cpp"
RPMH_C = ROOT / "package/Tb710fuA750/QcomRpmh.c"


def part(start, end=None):
    body = SOURCE.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:] if end is None else body[pos:body.index(end, pos)]


def c_compiler(cxx):
    if os.getenv("CC"):
        return shlex.split(os.getenv("CC"))
    mapped = {"c++": "cc", "clang++": "clang", "g++": "gcc"}.get(Path(cxx[0]).name)
    return [str(Path(cxx[0]).with_name(mapped)) if mapped and "/" in cxx[0] else (mapped or "cc")]


class LpmRpmhSnapshot(unittest.TestCase):
    def test_snapshot_and_tcs_sets_both_layouts(self):
        source = (
            "#include <cassert>\n#include <stdint.h>\n#include <string.h>\n#include \"QcomRpmh.h\"\n"
            "namespace {\n"
            + part("constexpr uint64_t kRscSize =", "constexpr uint32_t kRscCtlDataHi =")
            + part("constexpr uint32_t kActiveSets =", "struct SocMode {")
            + part("struct RpmhVote {", "IOMemoryMap *gStatsMap =")
            + r"""
alignas(4) uint8_t rscMmio[kRscSize];
volatile uint8_t *gRscVa = rscMmio;
QcomRscLayout gRscLayout = {};
bool gRpmhReady = true;
uint32_t gWakeKnownCount = 0u, mmioWrites = 0u, mmioReads = 0u;

uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    ++mmioReads;
    assert(base == rscMmio && (off & 3u) == 0u && off + 4u <= kRscSize);
    uint32_t v = 0u; memcpy(&v, rscMmio + off, sizeof(v)); return v;
}
void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    assert(base == rscMmio && (off & 3u) == 0u && off + 4u <= kRscSize);
    memcpy(rscMmio + off, &v, sizeof(v)); ++mmioWrites;
}
"""
            + part("SleepVoteTable snapshotWakeVotes(", "// Write next wakeup timestamp")
            + part("void tcsSetsOff() {", "int sleepDepthSysctl(")
            + r"""
uint32_t regAt(uint32_t off) { return rd32(gRscVa, off); }
uint32_t tcsOff(uint32_t tcs, uint32_t reg) { return kRscTcs + gRscLayout.tcs_stride * tcs + reg; }
uint32_t cmdOff(uint32_t tcs, uint32_t slot, uint32_t reg) {
    return kRscTcs + gRscLayout.tcs_stride * tcs + gRscLayout.cmd_stride * slot + reg;
}
void applyRpmh(const QcomRpmhWrite *w, unsigned n) {
    for (unsigned i = 0u; i < n; ++i) wr32(gRscVa, kRscTcs + w[i].offset, w[i].value);
}
void submitActive(unsigned tcs, const uint32_t *addrs, const uint32_t *vals, unsigned n) {
    QcomRpmhWrite w[24];
    const unsigned m = qcom_rpmh_active_request(&gRscLayout, tcs, addrs, vals, n, w, 24u);
    assert(m > 0u); applyRpmh(w, m);
    const unsigned f = qcom_rpmh_finish(&gRscLayout, tcs, w, 24u);
    assert(f == 3u); applyRpmh(w, f);
    assert(regAt(tcsOff(tcs, gRscLayout.cmd_enable)) == 0u);
}

void verifyLayout(uint32_t drvId) {
    memset(rscMmio, 0, sizeof(rscMmio));
    gRscLayout = qcom_rsc_layout(drvId); gRpmhReady = true; gWakeKnownCount = 99u;
    SleepVoteTable tmpl = {};
    assert(tmpl.add(0u, 0u, 0u) == -1 && tmpl.add(UINT32_MAX, 0u, 0u) == -1);
    assert(tmpl.add(0x00050010u, kVoteNone, 0x63fd4ff5u) == 0);
    assert(tmpl.add(0x00050020u, kVoteNone, kVoteHigh) == 1);
    assert(tmpl.add(0x00030008u, 0u, 6u) == 2);
    assert(tmpl.add(0x00050030u, kVoteNone, kVoteNone) == 3);

    // Cycle 1: retained slots after qcom_rpmh_finish (cmd_enable==0), dedup, BCM bit, corrupt words.
    const uint32_t a0[3] = {0x00050010u, 0x00030008u, 0x00050020u};
    const uint32_t v0[3] = {0x60001111u, 4u, kVoteNone};
    submitActive(0u, a0, v0, 3u);
    const uint32_t a1[1] = {0x00050010u}, v1[1] = {0x20005678u};
    submitActive(1u, a1, v1, 1u);
    const struct { uint32_t msgid, addr, data; } bad[6] = {
        {kMsgWrite | kMsgAnswer, 0x00050020u, UINT32_MAX},
        {kMsgWrite | kMsgAnswer, 0x00030008u, UINT32_MAX},
        {0x00000108u, 0x00050020u, kVoteLow}, {UINT32_MAX, 0x00050020u, kVoteLow},
        {kMsgWrite | kMsgAnswer, 0x00040020u, kVoteLow}, {kMsgWrite | kMsgAnswer, UINT32_MAX, kVoteLow},
    };
    for (uint32_t c = 0u; c < 6u; ++c) {
        wr32(gRscVa, cmdOff(2u, c, gRscLayout.cmd_msgid), bad[c].msgid);
        wr32(gRscVa, cmdOff(2u, c, gRscLayout.cmd_addr), bad[c].addr);
        wr32(gRscVa, cmdOff(2u, c, gRscLayout.cmd_data), bad[c].data);
    }
    const SleepVoteTable c1 = snapshotWakeVotes(tmpl);
    assert(gWakeKnownCount == 2u && c1.count == 4u);
    assert(c1.v[0].wakeVal == 0x60005678u && c1.v[1].wakeVal == kVoteHigh);
    assert(c1.v[2].wakeVal == 4u && c1.v[3].wakeVal == kVoteNone);
    assert(tmpl.v[0].wakeVal == 0x63fd4ff5u && tmpl.v[2].wakeVal == 6u);
    assert(tcsSetsWrite(c1) == 4);
    assert(regAt(cmdOff(kWakeSet, 0u, gRscLayout.cmd_data)) == 0x60005678u);
    assert(regAt(cmdOff(kWakeSet, 2u, gRscLayout.cmd_data)) == 4u);
    assert(regAt(cmdOff(kSleepSet, 0u, gRscLayout.cmd_msgid)) == kMsgWrite);
    assert(regAt(cmdOff(kWakeSet, 0u, gRscLayout.cmd_msgid)) == (kMsgWrite | kMsgAnswer));
    tcsSetsOff();
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t)
        assert(regAt(tcsOff(t, gRscLayout.cmd_enable)) == 0u);

    // Cycle 2: stale-second-cycle fallback and same-cycle diagnostic clearing.
    memset(rscMmio, 0, sizeof(rscMmio));
    const SleepVoteTable c2 = snapshotWakeVotes(tmpl);
    assert(gWakeKnownCount == 0u && c2.v[0].wakeVal == 0x63fd4ff5u && c2.v[2].wakeVal == 6u);
    assert(tcsSetsWrite(c2) == 4 && regAt(cmdOff(kWakeSet, 0u, gRscLayout.cmd_data)) == 0x63fd4ff5u);
    assert(regAt(cmdOff(kWakeSet, 2u, gRscLayout.cmd_data)) == 6u);
    gWakeKnownCount = 7u; gRpmhReady = false;
    const SleepVoteTable c3 = snapshotWakeVotes(tmpl);
    assert(gWakeKnownCount == 0u && c3.v[0].wakeVal == 0x63fd4ff5u);
    gRpmhReady = true;

    // Mask boundaries 1/16/17/25/32 and clearing second TCS set when shrinking to 1.
    const struct { uint32_t n, m0, m1; } bounds[6] = {
        {1u, 0x0001u, 0x0000u}, {16u, 0xffffu, 0x0000u}, {17u, 0xffffu, 0x0001u},
        {25u, 0xffffu, 0x01ffu}, {32u, 0xffffu, 0xffffu}, {1u, 0x0001u, 0x0000u},
    };
    for (const auto &b : bounds) {
        SleepVoteTable tbl = {};
        for (uint32_t i = 0u; i < b.n; ++i)
            assert(tbl.add(0x00050000u + i + 1u, kVoteNone, kVoteLow) == static_cast<int>(i));
        if (b.n == SleepVoteTable::kCap) assert(tbl.add(0x00050099u, kVoteNone, kVoteLow) == -28);
        assert(tcsSetsWrite(tbl) == static_cast<int>(b.n));
        assert(regAt(tcsOff(kSleepSet, gRscLayout.wait_for_cmpl)) == 0u);
        assert(regAt(tcsOff(kSleepSet + 1u, gRscLayout.wait_for_cmpl)) == 0u);
        assert(regAt(tcsOff(kWakeSet, gRscLayout.wait_for_cmpl)) == b.m0);
        assert(regAt(tcsOff(kWakeSet + 1u, gRscLayout.wait_for_cmpl)) == b.m1);
        assert(regAt(tcsOff(kSleepSet, gRscLayout.cmd_enable)) == b.m0);
        assert(regAt(tcsOff(kSleepSet + 1u, gRscLayout.cmd_enable)) == b.m1);
        assert(regAt(tcsOff(kWakeSet, gRscLayout.cmd_enable)) == b.m0);
        assert(regAt(tcsOff(kWakeSet + 1u, gRscLayout.cmd_enable)) == b.m1);
        const uint32_t last = b.n - 1u;
        assert(regAt(cmdOff(kWakeSet + last / kPerSet, last % kPerSet, gRscLayout.cmd_addr)) == 0x00050000u + b.n);
    }

    // No writes when any active TCS is busy or table is corrupt; writes proceed once idle.
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        memset(rscMmio, 0, sizeof(rscMmio));
        wr32(gRscVa, tcsOff(t, gRscLayout.cmd_enable), 1u);
        wr32(gRscVa, tcsOff(t, gRscLayout.status), 0u);
        mmioWrites = 0u;
        assert(tcsSetsWrite(tmpl) == -16 && mmioWrites == 0u);
        wr32(gRscVa, tcsOff(t, gRscLayout.status), 1u);
        assert(tcsSetsWrite(tmpl) == 4 && mmioWrites > 0u);
    }
    SleepVoteTable badTbl = tmpl; badTbl.count = SleepVoteTable::kCap + 1u; mmioWrites = 0u;
    assert(tcsSetsWrite(badTbl) < 0 && mmioWrites == 0u);
    mmioReads = 0;
    assert(tcsSetsWrite(snapshotWakeVotes(badTbl)) < 0 && !mmioReads && !mmioWrites);
    memset(rscMmio, 0, sizeof rscMmio);
    assert(snapshotWakeVotes(tmpl).count == tmpl.count && mmioReads == kActiveSets * kPerSet);
    badTbl = tmpl; badTbl.v[0].wakeVal = UINT32_MAX;
    assert(tcsSetsWrite(badTbl) < 0 && mmioWrites == 0u);

    // Active TCS readiness and no partial writes across all three ACTIVE banks.
    SleepVoteTable alt = {};
    assert(alt.add(0x00050090u, kVoteLow, kVoteHigh) == 0);
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        memset(rscMmio, 0, sizeof(rscMmio));
        assert(tcsSetsWrite(tmpl) == 4);
        const struct { uint32_t en, st; int want; } cases[7] = {
            {1u, 0u, -16}, {1u, 2u, -16},
            {UINT32_MAX, 0u, -5}, {UINT32_MAX, 1u, -5}, {UINT32_MAX, UINT32_MAX, -5},
            {0u, UINT32_MAX, -5}, {1u, UINT32_MAX, -5},
        };
        for (const auto &c : cases) {
            wr32(gRscVa, tcsOff(t, gRscLayout.cmd_enable), c.en);
            wr32(gRscVa, tcsOff(t, gRscLayout.status), c.st);
            mmioWrites = 0u;
            assert(activeTcsReady() == c.want && mmioWrites == 0u);
            assert(tcsSetsWrite(alt) == c.want && mmioWrites == 0u);
            assert(regAt(tcsOff(kSleepSet, gRscLayout.cmd_enable)) == 0xfu);
            assert(regAt(tcsOff(kWakeSet, gRscLayout.cmd_enable)) == 0xfu);
            assert(regAt(cmdOff(kWakeSet, 0u, gRscLayout.cmd_addr)) == 0x00050010u);
        }
        wr32(gRscVa, tcsOff(t, gRscLayout.cmd_enable), 1u);
        wr32(gRscVa, tcsOff(t, gRscLayout.status), 1u);
        mmioWrites = 0u;
        assert(activeTcsReady() == 0 && mmioWrites == 0u);
        assert(tcsSetsWrite(alt) == 1 && mmioWrites > 0u);
        assert(regAt(tcsOff(kSleepSet, gRscLayout.cmd_enable)) == 1u);
    }
    // Corruption on a later active bank overrides busy on an earlier bank.
    memset(rscMmio, 0, sizeof(rscMmio));
    wr32(gRscVa, tcsOff(0u, gRscLayout.cmd_enable), 1u);
    wr32(gRscVa, tcsOff(0u, gRscLayout.status), 0u);
    wr32(gRscVa, tcsOff(2u, gRscLayout.status), UINT32_MAX);
    mmioWrites = 0u;
    assert(activeTcsReady() == -5 && tcsSetsWrite(tmpl) == -5 && mmioWrites == 0u);
}
} // namespace

int main() {
    assert(qcom_rsc_layout(0x00020000u).cmd_stride == 20u);
    assert(qcom_rsc_layout(0x00030000u).cmd_stride == 24u);
    verifyLayout(0x00020000u); verifyLayout(0x00030000u);
    return 0;
}
"""
        )
        self.compile_and_run(source)

    def compile_and_run(self, source):
        with tempfile.TemporaryDirectory() as temp:
            cpp, obj = Path(temp) / "lpm_rpmh.cpp", Path(temp) / "QcomRpmh.o"
            exe = cpp.with_suffix(".exe" if os.name == "nt" else ".out")
            cpp.write_text(source, encoding="utf8")
            cxx = shlex.split(os.getenv("CXX", "c++"))
            cc = c_compiler(cxx)
            cflags, cxxflags = shlex.split(os.getenv("CFLAGS", "")), shlex.split(os.getenv("CXXFLAGS", ""))
            flags = ["-Wall", "-Wextra", "-Werror"]
            subprocess.run([*cc, *cflags, "-std=c11", *flags, "-c", str(RPMH_C), "-o", str(obj)], check=True)
            subprocess.run(
                [*cxx, *cxxflags, "-std=c++17", *flags, "-UNDEBUG", f"-I{RPMH_C.parent}", str(cpp), str(obj), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
