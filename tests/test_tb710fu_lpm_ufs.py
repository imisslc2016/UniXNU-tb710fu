# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay ufsPark guards, AHIT/IE restore, and HW counter bounds with mocked MMIO."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "package/Tb710fuSleepLpm.cpp"


def part(start, end):
    body = SOURCE.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:body.index(end, pos)]


class UfsParkGuard(unittest.TestCase):
    def test_ufs_park_guards_and_restore(self):
        source = (
            "#include <cassert>\n#include <cstdint>\n#include <vector>\nnamespace {\n"
            + part("struct UfsBranch {", "IOMemoryMap *gUfsHcMap")
            + "volatile uint8_t hcBuf, gccBuf;\n"
            + "volatile uint8_t *gUfsHcVa = &hcBuf;\n"
            + "volatile uint8_t *gUfsGccVa = &gccBuf;\n"
            + part("struct UfsParkState {", "// PMK8550 PON")
            + r"""
struct RegOp { uint32_t off; uint32_t val; };
uint32_t hcUtr, hcUtmr, hcHcs, hcIe, hcAhit, hcC0, hcC1, hcCfg1;
uint32_t postUtr, postUtmr, postHcs, postFlip;
bool ahitWritten, gccWritten, staleCounters;
uint32_t histReads, h8Calls, exitCalls, spins;
int nextH8Rc;
uint64_t ticks;
std::vector<RegOp> hcOps;

void reset(uint32_t ie = 0x55aa1234u, uint32_t ahit = 0x00000401u) {
    gUfsHcVa = &hcBuf; gUfsGccVa = &gccBuf; gUfsState = {};
    hcUtr = hcUtmr = postUtr = postUtmr = postFlip = 0u;
    hcHcs = postHcs = 0xbu; hcIe = ie; hcAhit = ahit;
    hcC0 = 1u; hcC1 = 1u; hcCfg1 = 1u << 26;
    ahitWritten = gccWritten = staleCounters = false;
    histReads = h8Calls = exitCalls = spins = 0u;
    nextH8Rc = 0; ticks = 0u; hcOps.clear();
}
uint64_t qtimerTicks() { ticks += 19200ull; return ticks; }
void spinUs(uint32_t us) { spins += us; }
uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    if (base == gUfsGccVa) return 1u;
    if (off == 0x58u) return ahitWritten || postFlip ? postUtr : hcUtr;
    if (off == 0x78u) return ahitWritten || postFlip ? postUtmr : hcUtmr;
    if (off == 0x30u) return ahitWritten || postFlip ? postHcs : hcHcs;
    if (off == 0x24u) { ++postFlip; return hcIe; }
    if (off == 0x18u) return hcAhit;
    if (off == 0xdcu) return hcCfg1;
    if (off == 0x2700u) { ++histReads; return hcC0; }
    if (off == 0x270cu) { ++histReads; return staleCounters ? hcC0 + 1u : hcC1; }
    return 0u;
}
void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    if (base == gUfsGccVa) { gccWritten = true; return; }
    hcOps.push_back({off, v});
    if (off == 0x24u) hcIe = v;
    if (off == 0x18u) { hcAhit = v; ahitWritten = true; }
    if (off == 0xdcu) hcCfg1 = v;
}
int ufsHibernate(uint32_t cmd, uint32_t) {
    assert(!gccWritten && !gUfsState.clksGated);
    if (cmd == 0x17u) { ++h8Calls; return nextH8Rc; }
    ++exitCalls; return 0;
}
"""
            + part("int ufsPark(int mode) {", "int ufsUnpark() {")
            + r"""
} // namespace

int main() {
    // 1. Pre-check rejects busy UTRLDBR, UTMRLDBR, or unready HCS without writes.
    for (int c = 0; c < 4; ++c) {
        reset();
        if (c == 0) hcUtr = postUtr = 1u;
        if (c == 1) hcUtmr = postUtmr = 2u;
        if (c == 2) hcHcs = postHcs = 0x3u;
        if (c == 3) hcHcs = postHcs = UINT32_MAX;
        assert(ufsPark(2) == (c >= 2 ? -12 : -11));
        assert(hcOps.empty() && !histReads && !h8Calls && !gccWritten && !gUfsState.parked);
    }
    // 2. Post-AHIT recheck aborts and restores AHIT (if changed) and IE.
    for (int c = 0; c < 3; ++c) {
        reset(0x77u, 0x301u);
        if (c == 0) postUtr = 4u;
        if (c == 1) postUtmr = 8u;
        if (c == 2) postHcs = 0x9u;
        assert(ufsPark(2) == (c == 2 ? -12 : -11));
        assert(hcIe == 0x77u && hcAhit == 0x301u && !h8Calls && !gccWritten && !gUfsState.parked);
        assert(hcOps.size() == 4u && hcOps[2].off == 0x18u && hcOps[3].off == 0x24u && spins == 50u);
    }
    // 3. AHIT==0 never reads HW counters, never writes 0x18u on abort, no gate on mode 1.
    reset(0x42u, 0u); postUtmr = 1u;
    assert(ufsPark(2) == -11);
    assert(!histReads && hcIe == 0x42u && hcOps.size() == 2u && !ahitWritten && !h8Calls && !gccWritten);
    reset(0x42u, 0u);
    assert(ufsPark(1) == 0);
    assert(!histReads && h8Calls == 1u && !gccWritten && !gUfsState.clksGated && gUfsState.parked);
    // 4. Stale unequal HW counters time out cleanly and still allow Hibern8 + GCC gate.
    reset(0x11u, 0x201u); staleCounters = true;
    assert(ufsPark(2) == 0);
    assert(histReads > 2u && h8Calls == 1u && spins == 160u && gccWritten && gUfsState.clksGated && gUfsState.parked);
    // 5. UIC (-3) and link/H8 (-4) errors restore IE/AHIT and never gate clocks.
    for (int err : {-3, -4}) {
        reset(0x99u, 0x101u); nextH8Rc = err;
        assert(ufsPark(2) == err);
        assert(hcIe == 0x99u && hcAhit == 0x101u && !gccWritten && !gUfsState.clksGated);
        assert(!gUfsState.parked && exitCalls == (err <= -4 ? 1u : 0u));
    }
    return 0;
}
"""
        )
        self.compile_and_run(source)

    def compile_and_run(self, source):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "lpm_ufs.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                            str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
