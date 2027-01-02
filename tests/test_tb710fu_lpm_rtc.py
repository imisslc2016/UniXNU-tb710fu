# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay PMK8550 RTC alarm programming and PMIC wake checks with mocked SPMI I/O."""
from pathlib import Path
import os, shlex, subprocess, tempfile, unittest

LPM_SRC = Path(__file__).resolve().parents[1] / "package/Tb710fuSleepLpm.cpp"


def part(start, end):
    body = LPM_SRC.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:body.index(end, pos)]


class LpmRtcAlarm(unittest.TestCase):
    def test_rtc_alarm_programming_and_wake_arbiter(self):
        source = r"""
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>
struct PmicSrc { uint32_t ppid; uint8_t bit; int32_t apid; uint32_t owner; volatile uint8_t *obs, *chn; int32_t rc; };
constexpr uint32_t kSpmiChnStride = 0x1000u, kSpmiIrqStatus = 0x104u, kSpmiIrqClear = 0x108u;
uint8_t keyBuf[4], clkBuf[4], almBuf[4], intrBuf[4], allBuf[4];
PmicSrc gPmicKey{0x013u, 0x80u, 1, 0u, nullptr, keyBuf, 0},
        gPmicClock{0x061u, 0x00u, 2, 0u, clkBuf, nullptr, 0},
        gPmicAlarm{0x062u, 0x02u, 3, 0u, nullptr, almBuf, 0};
volatile uint8_t *gIntrVa = intrBuf, *gChnAll = allBuf;
uint32_t gSpmiApids = 16u, keySt = 0u, almSt = 0u, intrWord = 0u, intrWord1 = 0u;
volatile int32_t gAlarmRc = 1, gUfsUnparkRc = 1;
bool gSleepKeyArmed, gEntryKeyWake;
volatile uint32_t gPmicForeign = 0u, gPmicForeignLast = 0u, gPmicWakeReason = 0u;
volatile uint32_t gPmicIdleRun = 0u, gVotesActive = 0u;
uint64_t gPmicIdleTick = 0;
struct { bool parked; } gUfsState = {};
void tcsSetsOff() {}
int ufsUnpark() { return 0; }
void endResidency() {}
struct WriteOp { volatile uint8_t *base; uint32_t reg, val; bool mmio; };
std::vector<WriteOp> writes;
std::vector<uint8_t> clkReads;
size_t clkIdx = 0u;
int failReadAt = -1, failReadRc = -3, failWriteReg = -1, failWriteVal = -1, failWriteRc = -3;
bool failWriteOnce = false;
uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    if (base == gPmicKey.chn && off == kSpmiIrqStatus) return keySt;
    if (base == gPmicAlarm.chn && off == kSpmiIrqStatus) return almSt;
    if (base == gIntrVa && off == 0u) return intrWord;
    if (base == gIntrVa && off == 4u) return intrWord1;
    assert(false); return 0u;
}
void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    writes.push_back({base, off, v, true});
    if (base == gPmicKey.chn && off == kSpmiIrqClear) keySt &= ~v;
    if (base == gPmicAlarm.chn && off == kSpmiIrqClear) almSt &= ~v;
    if (base == gChnAll && (off % kSpmiChnStride) == kSpmiIrqClear) {
        const uint32_t apid = off / kSpmiChnStride;
        if (apid < 32u) intrWord &= ~(1u << apid);
        else if (apid < 64u) intrWord1 &= ~(1u << (apid - 32u));
    }
}
int spmiRead8(volatile uint8_t *obs, uint8_t reg, uint8_t *val) {
    assert(obs == gPmicClock.obs && val &&
           reg == static_cast<uint8_t>(0x48u + (clkIdx % 5u == 4u ? 0u : clkIdx % 5u)));
    if (failReadAt >= 0 && static_cast<size_t>(failReadAt) == clkIdx) return failReadRc;
    assert(clkIdx < clkReads.size());
    *val = clkReads[clkIdx++];
    return 0;
}
int spmiWrite8(volatile uint8_t *chn, uint8_t reg, uint8_t val) {
    writes.push_back({chn, reg, val, false});
    if (failWriteReg == static_cast<int>(reg) && (failWriteVal < 0 || failWriteVal == static_cast<int>(val))) {
        if (failWriteOnce) failWriteReg = -1;
        return failWriteRc;
    }
    return 0;
}
"""
        source += part("enum PmicRoute :", "IOReturn gPmicAttachRc =")
        source += part("inline uint16_t le16p(", "bool ensureStatsMapped()")
        source += part("int spmiAlarmOff()", "void onPmicIrq(void *)")
        source += part('extern "C" int tb710fu_lpm_pmic_should_wake(void)',
                       "// Clear one-shot wake_after timer on resume")
        source += r"""
int main() {
    auto reset = [&] {
        writes.clear(); clkReads.clear(); clkIdx = 0u;
        gSpmiApids = 16u; keySt = almSt = intrWord = intrWord1 = 0u; failReadAt = failWriteReg = failWriteVal = -1; failWriteOnce = false;
        gPmicClock.obs = clkBuf; gPmicAlarm.chn = almBuf; gPmicAlarm.rc = 0;
        gPmicKey.chn = keyBuf; gPmicRoute = PmicArmed; gAlarmRc = 1;
        gSleepKeyArmed = gEntryKeyWake = false;
        gPmicForeign = gPmicForeignLast = gPmicWakeReason = gPmicIdleRun = 0u;
    };
    auto isOp = [&](size_t i, volatile uint8_t *b, bool m, uint32_t r, uint32_t v) {
        return i < writes.size() && writes[i].base == b && writes[i].mmio == m && writes[i].reg == r && writes[i].val == v;
    };
    auto isOffSeq = [&](size_t at) {
        return isOp(at, almBuf, false, 0x46u, 0u) && isOp(at + 1u, almBuf, false, 0x48u, 1u) &&
               isOp(at + 2u, almBuf, true, kSpmiIrqClear, 0x02u) && isOp(at + 3u, almBuf, false, 0x14u, 0x02u);
    };
    // Turn OFF without clock.obs; arming still requires clock.obs and ready alarm.
    reset(); gPmicClock.obs = nullptr;
    assert(spmiAlarmSet(0u) == 0 && writes.size() == 4u && isOffSeq(0u));
    writes.clear(); assert(spmiAlarmSet(5u) == -2 && writes.empty());
    gPmicClock.obs = clkBuf; gPmicAlarm.rc = -2;
    assert(spmiAlarmSet(0u) == -2 && writes.empty());

    // Low-byte 0xff -> 0x00 carry straddle retries once and programs coherent target.
    reset(); clkReads = {0xffu, 0x01u, 0u, 0u, 0u, 0u, 0x01u, 0u, 0u, 0u};
    assert(spmiAlarmSet(10u) == 0 && clkIdx == 10u && writes.size() == 9u && isOffSeq(0u));
    const uint8_t want[4] = {0x0au, 0x01u, 0u, 0u};
    for (uint32_t i = 0u; i < 4u; ++i) assert(isOp(4u + i, almBuf, false, 0x40u + i, want[i]));
    assert(isOp(8u, almBuf, false, 0x46u, 0x80u));

    // Repeated incoherence stops after 3 attempts; overflow rejected, max boundary accepted.
    reset(); clkReads = {1u, 0u, 0u, 0u, 2u, 2u, 0u, 0u, 0u, 3u, 3u, 0u, 0u, 0u, 4u};
    assert(spmiAlarmSet(5u) < 0 && clkIdx == 15u && writes.size() == 4u && isOffSeq(0u));
    reset(); clkReads = {0xfcu, 0xffu, 0xffu, 0xffu, 0xfcu};
    assert(spmiAlarmSet(4u) < 0 && writes.size() == 4u && isOffSeq(0u));
    reset(); clkReads = {0xfcu, 0xffu, 0xffu, 0xffu, 0xfcu};
    assert(spmiAlarmSet(3u) == 0 && writes.size() == 9u && isOp(4u, almBuf, false, 0x40u, 0xffu));

    // Disable/clear, clock read, target write, and ambiguous enable rollback failures.
    for (int reg : {0x46, 0x48, 0x14}) {
        reset(); failWriteReg = reg; failWriteRc = -3;
        assert(spmiAlarmSet(5u) == -3 && clkIdx == 0u && writes.size() == 4u);
        writes.clear(); assert(spmiAlarmSet(0u) == -3 && writes.size() == 4u);
    }
    reset(); clkReads = {1u, 0u, 0u, 0u, 1u}; failReadAt = 2; failReadRc = -4;
    assert(spmiAlarmSet(5u) == -4 && writes.size() == 4u);
    reset(); clkReads = {1u, 0u, 0u, 0u, 1u}; failWriteReg = 0x42; failWriteRc = -3;
    assert(spmiAlarmSet(5u) == -3 && writes.size() == 7u && writes.back().reg == 0x42u);
    reset(); clkReads = {1u, 0u, 0u, 0u, 1u};
    failWriteReg = 0x46; failWriteVal = 0x80; failWriteRc = -4; failWriteOnce = true;
    assert(spmiAlarmSet(5u) == -4 && writes.size() == 13u && isOffSeq(0u) &&
           isOp(8u, almBuf, false, 0x46u, 0x80u) && isOffSeq(9u));

    // Wake arbiter: unarmed, key priority, alarm+non-wake clear, non-wake+foreign drop.
    reset(); gPmicRoute = PmicOff; keySt = 0x80u; almSt = 0x02u;
    assert(tb710fu_lpm_pmic_should_wake() == 0 && writes.empty());
    reset(); keySt = 0x80u; almSt = 0x02u;
    assert(tb710fu_lpm_pmic_should_wake() == 1 && gPmicWakeReason == 1u &&
           keySt == 0u && almSt == 0x02u && writes.size() == 2u && isOp(0u, keyBuf, true, kSpmiIrqClear, 0x80u));
    reset(); almSt = 0x02u;
    assert(tb710fu_lpm_pmic_should_wake() == 2 && almSt == 0u &&
           writes.size() == 4u && isOffSeq(0u));
    reset(); almSt = 0x06u;
    assert(tb710fu_lpm_pmic_should_wake() == 2 && gPmicWakeReason == 2u && almSt == 0u &&
           writes.size() == 6u && isOp(0u, almBuf, true, kSpmiIrqClear, 0x04u) &&
           isOp(1u, almBuf, false, 0x14u, 0x04u) && isOffSeq(2u));
    reset(); almSt = 0x04u; intrWord = (1u << 1) | (1u << 3) | (1u << 7);
    assert(tb710fu_lpm_pmic_should_wake() == 0 && gPmicWakeReason == 0u && almSt == 0u &&
           gPmicForeign == 1u && gPmicForeignLast == 7u && intrWord == ((1u << 1) | (1u << 3)) &&
           writes.size() == 3u && isOp(0u, almBuf, true, kSpmiIrqClear, 0x04u) &&
           isOp(1u, almBuf, false, 0x14u, 0x04u) && isOp(2u, allBuf, true, 7u * kSpmiChnStride + kSpmiIrqClear, 0xffu));

    // Masked exit recovery: key, unrelated bit, armed alarm, simultaneous, earlier key,
    // unarmed/disabled RTC, and disabled/storm route without extra SPMI transactions.
    reset(); keySt = 0x80u; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicWakeReason == 1u && gPmicIdleRun == 0u &&
           keySt == 0u && clkIdx == 0u && writes.size() == 2u &&
           isOp(0u, keyBuf, true, kSpmiIrqClear, 0x80u) && isOp(1u, keyBuf, false, 0x14u, 0x80u));
    reset(); keySt = 0x40u; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gPmicIdleRun == 999u &&
           keySt == 0u && writes.size() == 2u &&
           isOp(0u, keyBuf, true, kSpmiIrqClear, 0x40u) && isOp(1u, keyBuf, false, 0x14u, 0x40u));
    reset(); gAlarmRc = 0; almSt = 0x02u; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 2 && gPmicWakeReason == 2u && gPmicIdleRun == 0u &&
           gAlarmRc == 1 && almSt == 0u && clkIdx == 0u && writes.size() == 4u && isOffSeq(0u));
    reset(); gAlarmRc = 0; almSt = 0x02u; keySt = 0x80u;
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicWakeReason == 1u && gAlarmRc == 1 &&
           almSt == 0u && keySt == 0u && writes.size() == 6u && isOffSeq(0u) &&
           isOp(4u, keyBuf, true, kSpmiIrqClear, 0x80u) && isOp(5u, keyBuf, false, 0x14u, 0x80u));
    reset(); gAlarmRc = 0; almSt = 0x02u; keySt = 0x80u;
    assert(tb710fu_lpm_pmic_should_wake() == 1 && gPmicWakeReason == 1u && gAlarmRc == 0 && keySt == 0u);
    writes.clear();
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicWakeReason == 1u && gAlarmRc == 1 &&
           almSt == 0u && writes.size() == 4u && isOffSeq(0u));
    reset(); almSt = 0x02u; // pending RTC not armed by current sleep
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && almSt == 0x02u && writes.empty());
    reset(); gAlarmRc = 0; gPmicAlarm.rc = -2; almSt = 0x02u; // disabled RTC
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gAlarmRc == 1 && almSt == 0x02u && writes.empty());
    reset(); gPmicRoute = PmicOff; gAlarmRc = 0; almSt = 0x02u; keySt = 0x80u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gAlarmRc == 1 &&
           keySt == 0x80u && almSt == 0u && writes.size() == 4u && isOffSeq(0u));
    reset(); gPmicRoute = PmicStorm; gAlarmRc = 0; almSt = 0x02u; keySt = 0x80u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gAlarmRc == 1 &&
           keySt == 0x80u && almSt == 0u && writes.size() == 4u && isOffSeq(0u));

    // Unreadable 0xffffffff status: fail-safe wake without clearing latches or foreign APIDs.
    reset(); keySt = UINT32_MAX; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           keySt == UINT32_MAX && gPmicForeign == 0u && intrWord == (1u << 7) && writes.empty());
    reset(); almSt = UINT32_MAX; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           almSt == UINT32_MAX && gPmicForeign == 0u && intrWord == (1u << 7) && writes.empty());
    reset(); keySt = UINT32_MAX; almSt = UINT32_MAX; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           keySt == UINT32_MAX && almSt == UINT32_MAX && gPmicForeign == 0u &&
           intrWord == (1u << 7) && writes.empty());
    reset(); keySt = UINT32_MAX; gPmicAlarm.rc = -2; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           keySt == UINT32_MAX && gPmicForeign == 0u && writes.empty());

    // Unreadable source with valid simultaneous other source.
    reset(); gAlarmRc = 0; keySt = UINT32_MAX; almSt = 0x06u;
    assert(tb710fu_lpm_pmic_should_wake() == 2 && gPmicWakeReason == 2u && gAlarmRc == 1 &&
           keySt == UINT32_MAX && almSt == 0u && writes.size() == 6u &&
           isOp(0u, almBuf, true, kSpmiIrqClear, 0x04u) &&
           isOp(1u, almBuf, false, 0x14u, 0x04u) && isOffSeq(2u));
    reset(); keySt = 0x80u; almSt = UINT32_MAX;
    assert(tb710fu_lpm_pmic_should_wake() == 1 && gPmicWakeReason == 1u &&
           keySt == 0u && almSt == UINT32_MAX && writes.size() == 2u &&
           isOp(0u, keyBuf, true, kSpmiIrqClear, 0x80u) && isOp(1u, keyBuf, false, 0x14u, 0x80u));
    reset(); keySt = UINT32_MAX; almSt = 0x04u; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           keySt == UINT32_MAX && almSt == 0u && gPmicForeign == 0u && writes.size() == 2u &&
           isOp(0u, almBuf, true, kSpmiIrqClear, 0x04u) && isOp(1u, almBuf, false, 0x14u, 0x04u));
    reset(); keySt = 0x40u; almSt = UINT32_MAX; intrWord = 1u << 7;
    assert(tb710fu_lpm_pmic_should_wake() == -1 && gPmicWakeReason == 0u &&
           keySt == 0u && almSt == UINT32_MAX && gPmicForeign == 0u && writes.size() == 2u &&
           isOp(0u, keyBuf, true, kSpmiIrqClear, 0x40u) && isOp(1u, keyBuf, false, 0x14u, 0x40u));

    // Poisoned interrupt bank skipped in dropForeign; valid later bank still serviced.
    reset(); intrWord = UINT32_MAX;
    assert(tb710fu_lpm_pmic_should_wake() == 0 && gPmicWakeReason == 0u &&
           gPmicForeign == 0u && gPmicForeignLast == 0u && intrWord == UINT32_MAX && writes.empty());
    reset(); gSpmiApids = 40u; intrWord = UINT32_MAX; intrWord1 = 1u << 2;
    assert(tb710fu_lpm_pmic_should_wake() == 0 && gPmicWakeReason == 0u &&
           gPmicForeign == 1u && gPmicForeignLast == 34u &&
           intrWord == UINT32_MAX && intrWord1 == 0u && writes.size() == 1u &&
           isOp(0u, allBuf, true, 34u * kSpmiChnStride + kSpmiIrqClear, 0xffu));

    // Masked exit with unreadable status: no bulk clears, preserve armed RTC cleanup and real reason.
    reset(); keySt = UINT32_MAX; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gPmicIdleRun == 999u &&
           keySt == UINT32_MAX && writes.empty());
    reset(); gAlarmRc = 0; almSt = UINT32_MAX; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gPmicIdleRun == 999u &&
           gAlarmRc == 1 && writes.size() == 4u && isOffSeq(0u));
    reset(); gAlarmRc = 0; keySt = UINT32_MAX; almSt = UINT32_MAX; gPmicIdleRun = 999u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gPmicIdleRun == 999u &&
           gAlarmRc == 1 && keySt == UINT32_MAX && writes.size() == 4u && isOffSeq(0u));
    reset(); gAlarmRc = 0; keySt = UINT32_MAX; almSt = 0x02u;
    assert(tb710fu_lpm_exit_masked() == 2 && gPmicWakeReason == 2u && gAlarmRc == 1 &&
           keySt == UINT32_MAX && almSt == 0u && writes.size() == 4u && isOffSeq(0u));
    reset(); gAlarmRc = 0; keySt = 0x80u; almSt = UINT32_MAX;
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicWakeReason == 1u && gAlarmRc == 1 &&
           keySt == 0u && writes.size() == 6u && isOffSeq(0u) &&
           isOp(4u, keyBuf, true, kSpmiIrqClear, 0x80u) && isOp(5u, keyBuf, false, 0x14u, 0x80u));
    reset(); gAlarmRc = 0; keySt = UINT32_MAX; almSt = 0x02u;
    failWriteReg = 0x46; failWriteRc = -3; failWriteOnce = true;
    assert(tb710fu_lpm_pmic_should_wake() == 2 && gPmicWakeReason == 2u && gAlarmRc == 0);
    writes.clear();
    assert(tb710fu_lpm_exit_masked() == 2 && gPmicWakeReason == 2u && gAlarmRc == 1 &&
           keySt == UINT32_MAX && writes.size() == 4u && isOffSeq(0u));
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "lpm_rtc.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-UNDEBUG", "-std=c++17", str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
