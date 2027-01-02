# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host regression for sendCpuDdrVote completion polling linked with real QcomRpmh.c."""
import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


PACKAGE = Path(__file__).resolve().parents[1] / "package"
SOURCE = (PACKAGE / "Tb710fuCpuFreq.cpp").read_text(encoding="utf-8")


def section(start, end):
    i = SOURCE.index(start)
    return SOURCE[i:SOURCE.index(end, i)]


HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <vector>
#include "Tb710fuA750/QcomRpmh.h"
struct IOMemoryMap;
struct IOLock { bool held = false; } gTcs2Lock{};
bool gNullLock = false;
constexpr uintptr_t kFakeRsc = 0x100000u;
IOLock *tb710fu_rpmh_tcs2_lock() { return gNullLock ? nullptr : &gTcs2Lock; }
void IOLockLock(IOLock *l) { assert(l && !l->held); l->held = true; }
void IOLockUnlock(IOLock *l) { assert(l && l->held); l->held = false; }
""" + section("constexpr uint32_t kRscTcs", "constexpr uint64_t kCmdDbBase") + section(
    "constexpr unsigned kDdrLevels", "constexpr uint32_t kCpuDdrKbps"
) + section("struct BcmInfo {", "unsigned gDdrEnable =") + r"""
constexpr uint32_t kBit = 1u << kOwnedTcs, kOwn = kRscTcs + 672u * kOwnedTcs;
struct Mock {
    uint32_t preWait = 0, preIrq = 0, preStatus = 1, irqEn = 1u, waitReg = 0, ctrlReg = 0, cmdEnReg = 0;
    uint32_t defaultIrq = kBit, defaultStatus = 1u;
    bool forceArmFail = false, triggered = false;
    unsigned irqPolls = 0, statusPolls = 0, delays = 0, irqUpdates = 0, irqClears = 0, barriers = 0;
    std::vector<uint32_t> pollIrq, pollStatus, events;
    void reset(uint32_t preI = 0, uint32_t preS = 1) { *this = Mock{}; preIrq = preI; preStatus = preS; }
} m;
uint32_t tb710fu_rpmh_irq_update(uintptr_t reg, uint32_t mask, uint32_t val) {
    assert(gTcs2Lock.held && reg == kFakeRsc + kRscTcs && mask == kBit && (val == 0 || val == kBit));
    ++m.irqUpdates;
    if (val == kBit && m.forceArmFail) return UINT32_MAX;
    if (val == 0u && m.triggered) {
        assert(!m.waitReg && !m.ctrlReg && !m.cmdEnReg && m.irqClears == 2u);
        m.events.push_back(4u);
    } else if (val == kBit) m.events.push_back(1u);
    const uint32_t prior = m.irqEn;
    m.irqEn = (prior & ~mask) | (val & mask);
    return prior;
}
uint32_t rd32(uintptr_t base, uint32_t reg) {
    assert(gTcs2Lock.held && base == kFakeRsc);
    const auto &l = gDdr.layout;
    if (reg == kOwn + l.wait_for_cmpl) return m.triggered ? m.waitReg : m.preWait;
    if (reg == kRscTcs + l.irq_status) {
        if (!m.triggered) return m.preIrq;
        assert(m.irqEn & kBit);
        const unsigned i = m.irqPolls++;
        return i < m.pollIrq.size() ? m.pollIrq[i] : m.defaultIrq;
    }
    if (reg == kOwn + l.status) {
        if (!m.triggered) return m.preStatus;
        const unsigned i = m.statusPolls++;
        return i < m.pollStatus.size() ? m.pollStatus[i] : m.defaultStatus;
    }
    assert(false); return 0;
}
void wr32Relaxed(uintptr_t base, uint32_t reg, uint32_t val) {
    assert(gTcs2Lock.held && base == kFakeRsc);
    const auto &l = gDdr.layout;
    if (reg == kRscTcs + l.irq_clear && val == kBit) ++m.irqClears;
    else if (reg == kOwn + l.wait_for_cmpl) m.waitReg = val;
    else if (reg == kOwn + l.cmd_enable) m.cmdEnReg = val;
    else if (reg == kOwn + l.control) m.ctrlReg = val;
}
void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    wr32Relaxed(base, reg, val); ++m.barriers;
    if (reg == kOwn + gDdr.layout.control && val == ((1u << 16) | (1u << 24))) {
        assert(!m.triggered && m.irqClears == 1u); m.triggered = true; m.events.push_back(2u);
    } else if (reg == kOwn + gDdr.layout.wait_for_cmpl && val == 0u) {
        assert(m.triggered && !m.ctrlReg && !m.cmdEnReg && m.irqClears == 2u); m.events.push_back(3u);
    }
}
void IODelay(unsigned us) { assert(gTcs2Lock.held && m.triggered && us == (m.delays < 25u ? 2u : 10u)); ++m.delays; }
""" + section("bool sendCpuDdrVote(unsigned level) {", "\nbool mapWindow(") + r"""
void checkClean(bool trig) {
    assert(!gTcs2Lock.held && m.irqEn == 1u && m.triggered == trig);
    if (trig) assert(m.events == (std::vector<uint32_t>{1u, 2u, 3u, 4u}) && !m.waitReg && !m.ctrlReg && !m.cmdEnReg && m.barriers == 2u);
}
void exercise(uint32_t version) {
    gDdr = {}; gDdr.ready = true; gDdr.rscVa = kFakeRsc; gDdr.count = 3u;
    gDdr.layout = qcom_rsc_layout(version << 16);
    for (unsigned j = 0; j < 3u; ++j) gDdr.addrs[j] = 0x40000u + 4u * j;
    m.reset(); assert(sendCpuDdrVote(5u) && gDdr.curLevel == 5u && m.irqPolls == 1u && m.statusPolls == 1u && !m.delays); checkClean(true);
    m.reset(); m.defaultIrq = UINT32_MAX;
    assert(!sendCpuDdrVote(0u) && gDdr.curLevel == 5u && m.irqPolls == 3020u && !m.statusPolls && m.delays == 3020u); checkClean(true);
    m.reset(); m.pollIrq = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    assert(sendCpuDdrVote(0u) && gDdr.curLevel == 0u && m.irqPolls == 4u && m.statusPolls == 1u && m.delays == 3u); checkClean(true);
    m.reset(); m.pollIrq.assign(3019u, UINT32_MAX);
    assert(sendCpuDdrVote(7u) && gDdr.curLevel == 7u && m.irqPolls == 3020u && m.delays == 3019u); checkClean(true);
    m.reset(); m.pollIrq = {UINT32_MAX, kBit, kBit}; m.pollStatus = {0u, 1u};
    assert(sendCpuDdrVote(8u) && gDdr.curLevel == 8u && m.irqPolls == 3u && m.statusPolls == 2u); checkClean(true);
    m.reset(); m.defaultStatus = 0u;
    assert(!sendCpuDdrVote(2u) && gDdr.curLevel == 8u && m.irqPolls == 3020u && m.statusPolls == 3020u); checkClean(true);
    m.reset(UINT32_MAX, 1u); assert(!sendCpuDdrVote(3u) && !m.irqUpdates); checkClean(false);
    m.reset(kBit, 1u); assert(!sendCpuDdrVote(3u) && !m.irqUpdates); checkClean(false);
    m.reset(0u, 0u); assert(!sendCpuDdrVote(4u) && !m.irqUpdates); checkClean(false);
    m.reset(); m.preWait = UINT32_MAX; assert(!sendCpuDdrVote(4u) && !m.irqUpdates); checkClean(false);
    m.reset(); m.forceArmFail = true; assert(!sendCpuDdrVote(4u) && m.irqUpdates == 1u); checkClean(false);
    gNullLock = true; assert(!sendCpuDdrVote(4u)); gNullLock = false;
    assert(!sendCpuDdrVote(kDdrLevels) && gDdr.curLevel == 8u && gDdr.votesOk == 4u && gDdr.votesFail == 8u);
    gDdr.ready = false; assert(!sendCpuDdrVote(1u) && gDdr.votesOk == 4u && gDdr.votesFail == 8u);
}
int main() { exercise(2u); exercise(3u); }
"""


class DdrTransferTests(unittest.TestCase):
    def test_completion_polling_and_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            cpp, obj, exe = Path(tmp) / "ddr.cpp", Path(tmp) / "rpmh.o", Path(tmp) / "ddr.exe"
            cpp.write_text(HARNESS, encoding="utf-8")
            cc = shlex.split(os.environ.get("CC", "cc"))
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            rpmh = PACKAGE / "Tb710fuA750" / "QcomRpmh.c"
            subprocess.run([*cc, *shlex.split(os.environ.get("CFLAGS", "")), "-c", str(rpmh),
                            "-o", str(obj)], check=True)
            subprocess.run([*cxx, *shlex.split(os.environ.get("CXXFLAGS", "")), "-UNDEBUG", "-std=c++17",
                            "-I", str(PACKAGE), str(cpp), str(obj), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
