# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host regression for ADSP TCS1 vote() and rscIrq() linked with real QcomRpmh.c."""
import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / "package"
SOURCE = (PACKAGE / "Tb710fuAdsp" / "Tb710fuAdsp.cpp").read_text(encoding="utf-8")


def section(start, end):
    i = SOURCE.index(start)
    return SOURCE[i:SOURCE.index(end, i)]


HARNESS = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <vector>
#include "Tb710fuA750/QcomRpmh.h"

namespace {
constexpr uint64_t kRscTcs = 0xd00u, kMillisecondScale = 1000000ull;
constexpr uint32_t kSpiRsc = 5u, kEvRsc = 8u;
constexpr uint32_t kTcs0 = 1u << 0, kTcs1 = 1u << 1, kTcs2 = 1u << 2;

struct Window { volatile uint8_t *va; };
volatile int32_t native_tb710fu_adsp_stats[16]{};
Window gRsc{};
QcomRscLayout gLayout{};
QcomRpmhResource gLcx{}, gLmx{};
uint32_t gRscIrqBits = 0u;
volatile uint32_t gRscDone = 0u, gRscIrqCount = 0u, gRscForeign = 0u;
bool gRscSpiAttached = true;
alignas(4) uint32_t gRegs[0x2000 / 4u]{};

enum WaitMode { WNone, WIrqPeer, WAddPeerIrq, WTimeoutFF, WPollOnly, WIrqOnly, WFaultIrq };

enum Event { Enable, Unmask, Trigger, Finish, Disable, Mask };

struct Mock {
    uint64_t now = 0u;
    uint32_t irqStatus = 0u, lastClear = 0u;
    std::vector<Event> events;
    WaitMode waitMode = WNone;
    bool inWait = false, spiMasked = true, helperLockHeld = false;
    bool peerFlipEnable = false, peerFlipDisable = false;
    bool faultIrqEn = false, forceEnableFail = false, forceDisableFail = false;
    unsigned irqUpdates = 0u, enables = 0u, disables = 0u, clears = 0u;
    unsigned rawEnReads = 0u, rawEnWrites = 0u, tcsWrites = 0u;
    unsigned triggers = 0u, finishes = 0u, wakes = 0u;
    unsigned unmasks = 0u, masks = 0u, waitCalls = 0u, directPolls = 0u;

    void reset(uint32_t initEn) {
        std::memset(gRegs, 0, sizeof gRegs);
        gRegs[kRscTcs / 4u] = initEn;
        *this = Mock{};
    }
    uint32_t irqEn() const { return gRegs[kRscTcs / 4u]; }
} m;

uint32_t (*tb710fu_rpmh_irq_update)(uintptr_t, uint32_t, uint32_t) = nullptr;
int (*armcpu_spi_mask)(uint32_t, bool) = nullptr;

uint32_t helperIrqUpdate(uintptr_t addr, uint32_t mask, uint32_t value) {
    assert(addr == reinterpret_cast<uintptr_t>(gRegs) + kRscTcs);
    assert(mask == kTcs1 && (value == 0u || value == kTcs1) && !m.helperLockHeld);
    m.helperLockHeld = true;
    ++m.irqUpdates;
    if (value == kTcs1) {
        ++m.enables;
        if (m.forceEnableFail) { m.helperLockHeld = false; return UINT32_MAX; }
        if (m.peerFlipEnable) gRegs[kRscTcs / 4u] = kTcs2;
        m.events.push_back(Enable);
    } else {
        ++m.disables;
        if (m.forceDisableFail) { m.helperLockHeld = false; return UINT32_MAX; }
        if (m.peerFlipDisable) gRegs[kRscTcs / 4u] ^= kTcs2;
        m.events.push_back(Disable);
    }
    const uint32_t before = m.faultIrqEn ? UINT32_MAX : gRegs[kRscTcs / 4u];
    if (before != UINT32_MAX) gRegs[kRscTcs / 4u] = (before & ~mask) | (value & mask);
    m.helperLockHeld = false;
    return before;
}

int mockSpiMask(uint32_t irq, bool masked) {
    assert(!m.helperLockHeld && irq == 32u + kSpiRsc);
    m.spiMasked = masked;
    if (masked) { ++m.masks; m.events.push_back(Mask); } else { ++m.unmasks; m.events.push_back(Unmask); }
    return 0;
}

uint32_t rd(const Window &w, uint64_t at) {
    assert(w.va == reinterpret_cast<volatile uint8_t *>(gRegs) && at < sizeof gRegs && (at & 3u) == 0u);
    if (at == kRscTcs) { ++m.rawEnReads; return m.faultIrqEn ? UINT32_MAX : gRegs[at / 4u]; }
    if (at == kRscTcs + gLayout.irq_status) {
        if (!m.inWait && m.waitCalls > 0u) ++m.directPolls;
        return m.irqStatus;
    }
    return gRegs[at / 4u];
}

void wr(const Window &w, uint64_t at, uint32_t value) {
    assert(w.va == reinterpret_cast<volatile uint8_t *>(gRegs) && at < sizeof gRegs && (at & 3u) == 0u);
    if (at == kRscTcs) { ++m.rawEnWrites; assert(value != UINT32_MAX); gRegs[at / 4u] = value; return; }
    if (at == kRscTcs + gLayout.irq_clear) { ++m.clears; m.lastClear = value; assert((value & ~kTcs1) == 0u); return; }
    const uint64_t own = kRscTcs + gLayout.tcs_stride;
    if (at >= own && at < own + gLayout.tcs_stride) ++m.tcsWrites;
    gRegs[at / 4u] = value;
    if (at == own + gLayout.control && value == ((1u << 16) | (1u << 24))) { ++m.triggers; m.events.push_back(Trigger); }
    else if (at == own + gLayout.cmd_enable && value == 0u) { ++m.finishes; m.events.push_back(Finish); }
}

void wake(uint32_t bits) { assert(!m.helperLockHeld && bits == kEvRsc); ++m.wakes; }
void clock_interval_to_deadline(uint32_t ms, uint64_t scale, uint64_t *out) { *out = m.now + uint64_t(ms) * scale; }
uint64_t mach_absolute_time() { return m.now; }
void service(uint32_t) {}
void rscIrq(void *);

uint32_t waitEvents(uint32_t ms) {
    assert(!m.helperLockHeld);
    ++m.waitCalls;
    m.now += uint64_t(ms) * kMillisecondScale;
    m.inWait = true;
    switch (m.waitMode) {
    case WIrqPeer: m.irqStatus = kTcs2 | kTcs1; rscIrq(nullptr); break;
    case WAddPeerIrq: gRegs[kRscTcs / 4u] |= kTcs0; m.irqStatus = kTcs1; rscIrq(nullptr); break;
    case WTimeoutFF: m.irqStatus = UINT32_MAX; if (m.waitCalls == 1u) rscIrq(nullptr); break;
    case WPollOnly: m.irqStatus = kTcs2 | kTcs1; break;
    case WIrqOnly: m.irqStatus = kTcs1; rscIrq(nullptr); break;
    case WFaultIrq: m.faultIrqEn = true; m.irqStatus = kTcs1; rscIrq(nullptr); break;
    case WNone: break;
    }
    m.inWait = false;
    return 0u;
}

""" + section("void rscIrq(void *) {", "\n// Waits for an event") + "\n" + section(
    "int vote(uint32_t lcx, uint32_t lmx) {", "\n// ---- secure world calls ----"
) + r"""

uint32_t stats15() { return static_cast<uint32_t>(native_tb710fu_adsp_stats[15]) & 0xffffu; }

void resetGlobals(bool withHelper) {
    gRsc.va = reinterpret_cast<volatile uint8_t *>(gRegs);
    gLcx.address = 0x41000u; gLmx.address = 0x42000u;
    gRscIrqBits = 0u; gRscDone = 0u; gRscIrqCount = 0u; gRscForeign = 0u; gRscSpiAttached = true;
    for (auto &v : native_tb710fu_adsp_stats) v = 0;
    tb710fu_rpmh_irq_update = withHelper ? helperIrqUpdate : nullptr;
    armcpu_spi_mask = mockSpiMask;
}

void exercise(uint32_t version) {
    gLayout = qcom_rsc_layout(version << 16);
    const uint64_t own = kRscTcs + gLayout.tcs_stride;

    // 1. Active vote with interleaved peer change (TCS0 -> TCS2) on enable.
    resetGlobals(true); m.reset(kTcs0); m.peerFlipEnable = true; m.waitMode = WIrqPeer;
    assert(vote(3u, 5u) == 0 && m.irqUpdates == 2u && m.enables == 1u && m.disables == 1u);
    assert(m.rawEnReads == 0u && m.rawEnWrites == 0u && m.triggers == 1u && m.finishes == 1u);
    assert(m.unmasks == 1u && m.masks == 1u && m.spiMasked && m.irqEn() == kTcs2);
    assert(gRscIrqCount == 1u && m.wakes == 1u && gRscForeign == 0u && m.directPolls == 0u);
    assert(gRegs[(own + gLayout.control) / 4u] == 0u && gRegs[(own + gLayout.cmd_enable) / 4u] == 0u);
    assert(m.events == (std::vector<Event>{Enable, Unmask, Trigger, Finish, Disable, Mask}));
    assert(stats15() == (3u | (5u << 8)));

    // 2. Repeated vote preserves peer bit added during wait and respects TCS2 cleared before disable.
    m.reset(kTcs2); gRscIrqCount = 0u; m.waitMode = WAddPeerIrq; m.peerFlipDisable = true;
    assert(vote(4u, 6u) == 0 && m.irqUpdates == 2u && m.enables == 1u && m.disables == 1u);
    assert(m.rawEnReads == 0u && m.rawEnWrites == 0u && m.spiMasked && m.irqEn() == kTcs0);
    assert(stats15() == (4u | (6u << 8)));

    // 3. Failed enable (helper error and all-ones read): no transfer, unmask, or writeback.
    resetGlobals(true); m.reset(kTcs2); m.forceEnableFail = true;
    assert(vote(2u, 3u) == -EIO && m.irqUpdates == 1u && m.tcsWrites == 0u && m.triggers == 0u);
    assert(m.unmasks == 0u && m.masks == 0u && m.spiMasked && m.irqEn() == kTcs2 && gRscIrqBits == 0u);
    m.reset(kTcs2); m.faultIrqEn = true;
    assert(vote(2u, 3u) == -EIO && m.irqUpdates == 1u && m.tcsWrites == 0u && m.unmasks == 0u && m.spiMasked && m.irqEn() == kTcs2);

    // 4. All-ones status rejected in rscIrq and direct poll; 100ms advisory timeout still returns 0.
    resetGlobals(true); m.reset(kTcs2); m.waitMode = WTimeoutFF;
    assert(vote(1u, 2u) == 0 && gRscDone == 0u && gRscIrqCount == 0u && m.wakes == 0u && gRscForeign == 1u);
    assert(m.waitCalls == 5u && m.directPolls == 1u && m.spiMasked && m.irqEn() == kTcs2);
    assert(stats15() == (1u | (2u << 8) | (1u << 15)));

    // 5. Direct poll accepts valid TCS1 status; peer-only IRQ ignored; valid IRQ clears streak.
    m.reset(kTcs2); gRscForeign = 0u; m.waitMode = WPollOnly;
    assert(vote(2u, 4u) == 0 && m.directPolls == 1u && m.spiMasked && m.irqEn() == kTcs2 && stats15() == (2u | (4u << 8)));
    m.reset(kTcs2); m.irqStatus = kTcs2; rscIrq(nullptr);
    assert(gRscDone == 0u && gRscIrqCount == 0u && gRscForeign == 1u && m.clears == 0u);
    m.irqStatus = kTcs1; rscIrq(nullptr);
    assert(gRscIrqCount == 1u && m.clears == 1u && m.lastClear == kTcs1);

    // 6. Helper disable failure still masks SPI and leaves IRQ_ENABLE untouched.
    m.reset(kTcs2); m.forceDisableFail = true; m.waitMode = WIrqOnly;
    assert(vote(1u, 1u) == 0 && m.disables == 1u && m.masks == 1u && m.spiMasked && m.irqEn() == (kTcs2 | kTcs1));

    // 7. Helper-absent fallback preserves peers and rejects all-ones enable/disable reads.
    resetGlobals(false); m.reset(kTcs2); m.waitMode = WIrqOnly;
    assert(vote(5u, 7u) == 0 && m.rawEnReads == 2u && m.rawEnWrites == 2u && m.spiMasked && m.irqEn() == kTcs2);
    assert(stats15() == (5u | (7u << 8)));
    resetGlobals(false); m.reset(kTcs2); m.faultIrqEn = true;
    assert(vote(5u, 7u) == -EIO && m.rawEnReads == 1u && m.rawEnWrites == 0u && m.tcsWrites == 0u && m.unmasks == 0u && m.spiMasked);
    m.reset(kTcs2); m.waitMode = WFaultIrq;
    assert(vote(6u, 8u) == 0 && m.rawEnReads == 2u && m.rawEnWrites == 1u && m.spiMasked && m.irqEn() == (kTcs2 | kTcs1));
}
}  // namespace

int main() { exercise(2u); exercise(3u); return 0; }
"""


class AdspVoteTests(unittest.TestCase):
    def test_vote_irq_update_and_all_ones_rejection(self):
        with tempfile.TemporaryDirectory() as tmp:
            cpp, obj, exe = Path(tmp) / "adsp_vote.cpp", Path(tmp) / "rpmh.o", Path(tmp) / "adsp_vote.exe"
            cpp.write_text(HARNESS, encoding="utf-8")
            cc = shlex.split(os.environ.get("CC", "cc"))
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            rpmh = PACKAGE / "Tb710fuA750" / "QcomRpmh.c"
            subprocess.run([*cc, *shlex.split(os.environ.get("CFLAGS", "")), "-c", str(rpmh), "-o", str(obj)], check=True)
            subprocess.run([*cxx, *shlex.split(os.environ.get("CXXFLAGS", "")), "-UNDEBUG", "-std=c++17",
                            "-Wall", "-Wextra", "-Werror", "-I", str(PACKAGE), str(cpp), str(obj), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
