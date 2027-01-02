# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay LPM wake guard and masked sleep transitions with mocked hardware."""
from pathlib import Path
import runpy
import os
import shlex
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "package/Tb710fuSleepLpm.cpp"


def part(start, end=None):
    body = SOURCE.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:] if end is None else body[pos:body.index(end, pos)]


class LpmWakeGuard(unittest.TestCase):
    def test_standby_poll_guard_and_wake_lifecycle(self):
        builder = Path(__file__).resolve().parents[1] / "scripts/build-tb710fu-armcpu.py"
        source = (
            "#include <cerrno>\n#include <cstring>\n#include <cassert>\n#include <stddef.h>\n#include <stdint.h>\nnamespace {\n"
            + runpy.run_path(str(builder))["ARMCPU_WAKE_SPI"]
            + part("enum PmicRoute :", "IOReturn gPmicAttachRc =")
            + part("constexpr uint32_t kSpmiIrqStatus =", "constexpr uint32_t kPdcVersion =")
            + part("constexpr uint32_t kSleepStates[4] =", "// RPMh TCS layout")
            + r"""
struct SleepVoteTable {};
struct sysctl_oid {}; struct sysctl_req { const void *newptr; };
int sysctl_handle_int(sysctl_oid *, void *p, int, sysctl_req *r) {
    if (r->newptr) memcpy(p, r->newptr, sizeof(int));
    return 0;
}
int writeSysctl(int (*fn)(sysctl_oid *, void *, int, sysctl_req *), int v) {
    sysctl_oid o; sysctl_req r{&v};
    return fn(&o, nullptr, 0, &r);
}
unsigned pmicMapFails, rpmhCalls;
struct PmicSrc { uint8_t bit; int32_t rc; volatile uint8_t *chn; int32_t apid; uint32_t owner; };

volatile uint32_t armcpu_sleep_deep[8];
volatile uint8_t keyChn, alarmChn;
PmicSrc gPmicKey, gPmicAlarm;
uint32_t gSpmiApids;
volatile uint8_t *gIntrVa;
uint32_t intrWords[32];
bool gPmicInited, gRpmhReady;
volatile int gSleepDepth, gSleepRpmhMode, gSleepUfsMode;
volatile int32_t gLastOsiRc, gLastVotesRc, gUfsParkRc, gUfsUnparkRc, gAlarmRc;
volatile uint32_t gVotesActive, gPmicIrqs, gPmicKeyHits, gPmicAlarmHits;
volatile uint32_t gPmicIdleRun, gPmicWakeReason;
uint64_t gPmicIdleTick;
uint32_t gArmedState, gWakeKnownCount, gSleepKeyHits;
bool gSleepKeyArmed, gEntryKeyWake;
struct { bool parked; } gUfsState;
SleepVoteTable gDdrTable, gBusTable, gFullTable;

bool pmicPresent, rpmhPresent, lastMaskedState;
bool gpuAtRest, displayAtRest, audioAtRest;
int storageRc;
unsigned audioChecks;
bool (*tb710fu_a750_sleep_ready)();
bool (*tb710fu_gop_sleep_ready)();
int bootDepth, psciRet, alarmSetRet, (*tickSuspendHook)(void);
uint32_t alarmSetCalls, alarmOffCalls, lastAlarmSeconds, wakeAfterSeconds, wakeAfterSetCalls;
bool stormOnSet, injectKeyOnRead, injectKeyOnPark, injectKeyOnSnapshot;
bool injectKeyOnIntrRead, injectAlarmOnIntrRead;
unsigned keyClears, alarmClears, intrClears, ufsParkCalls, ufsUnparkCalls, alarmOffFailures;
unsigned gicStatusCalls, intrReads, keyStatusReads, alarmStatusReads;
uint32_t gicStatusVal, injectKeyOnGic, injectAlarmOnGic;
uint32_t psciSetCalls, lastPsciSet, osiCalls, lastOsiMode;
uint32_t osiDenyMode, osiFailures, osiPauseUs, pendingAt;
int32_t osiError;
uint32_t rscWakeWrites, votesWrites, votesClears, spiMaskCalls, lastMaskedSpi, keyIrqStatus, alarmIrqStatus;
uint32_t tcsReadyCalls, snapshotCalls, spin10Calls, injectKeyOnSpin, injectAlarmOnSpin;
uint64_t spinTickStep;
int tcsReadySeq[16], tcsReadyDefault, tcsWriteRet;
unsigned tcsReadySeqLen;

bool PE_parse_boot_argn(const char *, int *out, size_t) { *out = bootDepth; return true; }
int armcpu_sleep_register_deep(int (*fn)(void), void (*)(void)) { tickSuspendHook = fn; return 0; }
int armcpu_sleep_psci_control(int set, uint32_t value) {
    if (!set) return 0;
    ++psciSetCalls; lastPsciSet = value;
    if (psciRet == 0) armcpu_sleep_deep[0] = value;
    if (value && stormOnSet) gPmicRoute = PmicStorm;
    return psciRet;
}
uint32_t armcpu_sleep_wake_after(int set, uint32_t seconds) {
    if (set) { ++wakeAfterSetCalls; wakeAfterSeconds = seconds; }
    return wakeAfterSeconds;
}
int armcpu_spi_mask(uint32_t intid, bool masked) { ++spiMaskCalls; lastMaskedSpi = intid; lastMaskedState = masked; return 0; }
int32_t armcpu_sleep_set_osi(uint32_t mode) {
    ++osiCalls;
    lastOsiMode = mode;
    if (mode != osiDenyMode || !osiFailures) return 0;
    --osiFailures;
    return osiError;
}
uint32_t armcpu_gic_spi_status(uint32_t id) {
    assert(id == kWakeSpiPmic);
    ++gicStatusCalls;
    if (injectKeyOnGic && gicStatusCalls == injectKeyOnGic) keyIrqStatus |= 0x80u;
    if (injectAlarmOnGic && gicStatusCalls == injectAlarmOnGic) alarmIrqStatus |= 0x02u;
    if (gicStatusVal) return gicStatusVal;
    return osiPauseUs >= pendingAt ? 3u : 2u;
}
bool customTicks;
uint64_t mockTicks;
unsigned qtimerCalls, foreignCalls;
uint64_t qtimerTicks() { ++qtimerCalls; return customTicks ? mockTicks : osiPauseUs * 96ull / 5ull; }
uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    if (base == reinterpret_cast<volatile uint8_t *>(intrWords)) {
        ++intrReads;
        const uint32_t val = intrWords[off / 4u];
        if (injectKeyOnIntrRead) { injectKeyOnIntrRead = false; keyIrqStatus |= 0x80u; }
        if (injectAlarmOnIntrRead) { injectAlarmOnIntrRead = false; alarmIrqStatus |= 0x02u; }
        return val;
    }
    if (off != kSpmiIrqStatus) return 0;
    if (base != &keyChn) {
        ++alarmStatusReads;
        return alarmIrqStatus;
    }
    ++keyStatusReads;
    const uint32_t val = keyIrqStatus;
    if (injectKeyOnRead) {
        injectKeyOnRead = false;
        keyIrqStatus |= 0x80u;
    }
    return val;
}
void wr32(volatile uint8_t *base, uint32_t off, uint32_t mask) {
    if (base == &keyChn && off == kSpmiIrqClear) { ++keyClears; keyIrqStatus &= ~mask; }
    else if (base == &alarmChn && off == kSpmiIrqClear) { ++alarmClears; alarmIrqStatus &= ~mask; }
    else if (base == reinterpret_cast<volatile uint8_t *>(intrWords)) { ++intrClears; }
}
int spmiWrite8(volatile uint8_t *base, uint8_t reg, uint8_t mask) {
    if (base == &keyChn && reg == 0x14u) { ++keyClears; keyIrqStatus &= ~mask; }
    else if (base == &alarmChn && reg == 0x14u) { ++alarmClears; alarmIrqStatus &= ~mask; }
    return 0;
}
int spmiAlarmSet(uint32_t seconds) { ++alarmSetCalls; lastAlarmSeconds = seconds; return alarmSetRet; }
int spmiAlarmOff() { return ++alarmOffCalls <= alarmOffFailures ? -4 : 0; }
void dropForeign() { ++foreignCalls; }
bool ensurePmicIrqInited() {
    if (gPmicInited) return (pmicRoute() == PmicArmed);
    if (pmicMapFails) { --pmicMapFails; return false; }
    gPmicInited = true;
    if (pmicPresent) { gPmicKey = {0x80u, 0, &keyChn, 5, 0u}; gPmicAlarm = {0x02u, 0, &alarmChn, 7, 0u}; }
    gPmicRoute = pmicPresent ? PmicArmed : PmicOff;
    return pmicPresent;
}
bool ensureRpmhInited() { ++rpmhCalls; return (gRpmhReady = rpmhPresent); }
bool ensureStatsMapped() { return true; }
bool ensureUfsMapped() { return true; }
uint32_t armedState, beginResidencyCalls, endResidencyCalls;
uint32_t gAdspWaitMs, gAdspAwakeMask;
void beginResidency(uint32_t state) { ++beginResidencyCalls; armedState = state; }
void endResidency() { ++endResidencyCalls; armedState = 0; }
void spinUs(uint32_t us) {
    osiPauseUs += us;
    if (us == 10u) {
        ++spin10Calls;
        if (customTicks && spinTickStep) mockTicks += spinTickStep;
        if (injectKeyOnSpin && spin10Calls == injectKeyOnSpin) keyIrqStatus |= 0x80u;
        if (injectAlarmOnSpin && spin10Calls == injectAlarmOnSpin) alarmIrqStatus |= 0x02u;
    }
}
void rscWriteNextWake(uint64_t) { ++rscWakeWrites; }
bool waitAdspRest() { ++audioChecks; return audioAtRest; }
int ufsPark(int) {
    ++ufsParkCalls;
    if (injectKeyOnPark) keyIrqStatus |= 0x80;
    gUfsState.parked = !storageRc;
    return storageRc;
}
int ufsUnpark() { ++ufsUnparkCalls; gUfsState.parked = false; return 0; }
int activeTcsReady() {
    const unsigned idx = tcsReadyCalls++;
    return idx < tcsReadySeqLen ? tcsReadySeq[idx] : tcsReadyDefault;
}
SleepVoteTable snapshotWakeVotes(const SleepVoteTable &t) {
    ++snapshotCalls;
    if (injectKeyOnSnapshot) keyIrqStatus |= 0x80u;
    return t;
}
int tcsSetsWrite(const SleepVoteTable &) { ++votesWrites; return tcsWriteRet; }
void tcsSetsOff() { ++votesClears; }
"""
            + part("void onPmicIrq(void *) {", "int discoverPmicSources()")
            + part("bool gSleepConfigBusy =", "uint32_t findCmdDbAddr(")
            + part("int sleepDepthSysctl(", "int sleepWakeAfterSysctl(")
            + part("int sleepWakeIrqSysctl(", "int sleepRpmhSysctl(")
            + part("int sleepPsciRawSysctl(", "int usbProbeSysctl(")
            + part("bool pmicWakePending(")
            + r"""
int main() {
    auto reset = [&](bool hasPmic, int depth = 3) {
        injectKeyOnRead = injectKeyOnPark = false;
        injectKeyOnIntrRead = injectAlarmOnIntrRead = false;
        keyClears = alarmClears = intrClears = ufsParkCalls = ufsUnparkCalls = alarmOffFailures = 0;
        gicStatusCalls = intrReads = keyStatusReads = alarmStatusReads = 0;
        gicStatusVal = injectKeyOnGic = injectAlarmOnGic = 0;
        memset(intrWords, 0, sizeof(intrWords));
        gIntrVa = reinterpret_cast<volatile uint8_t *>(intrWords);
        gSpmiApids = 64u;
        pmicMapFails = rpmhCalls = 0;
        pmicPresent = hasPmic; rpmhPresent = true; lastMaskedState = false;
        gpuAtRest = displayAtRest = audioAtRest = true; audioChecks = 0; storageRc = 0;
        tb710fu_a750_sleep_ready = [] { return gpuAtRest; };
        tb710fu_gop_sleep_ready = [] { return displayAtRest; };
        bootDepth = depth; psciRet = alarmSetRet = 0; tickSuspendHook = nullptr;
        alarmSetCalls = alarmOffCalls = lastAlarmSeconds = wakeAfterSeconds = wakeAfterSetCalls = 0;
        gSleepForceWakeSpi = psciSetCalls = lastPsciSet = osiCalls = lastOsiMode = 0;
        osiFailures = osiPauseUs = 0; osiDenyMode = 1; osiError = -3; pendingAt = UINT32_MAX;
        rscWakeWrites = votesWrites = votesClears = spiMaskCalls = lastMaskedSpi = keyIrqStatus = alarmIrqStatus = 0;
        tcsReadyCalls = snapshotCalls = spin10Calls = injectKeyOnSpin = injectAlarmOnSpin = 0;
        spinTickStep = 0u; tcsReadySeqLen = 0u; tcsReadyDefault = 0; tcsWriteRet = 3;
        injectKeyOnSnapshot = false;
        for (auto &w : armcpu_sleep_deep) w = 0u;
        gPmicInited = stormOnSet = gRpmhReady = false;
        gPmicRoute = PmicOff;
        gPmicKey = {0x80u, 1, nullptr, -1, 7u}; gPmicAlarm = {0x02u, 1, nullptr, -1, 7u};
        gSleepDepth = 3; gSleepUfsMode = 0; gSleepRpmhMode = 1;
        gLastOsiRc = gLastVotesRc = 0; gUfsParkRc = gUfsUnparkRc = gAlarmRc = 1;
        gVotesActive = gPmicIrqs = gPmicKeyHits = gPmicAlarmHits = gPmicIdleRun = gPmicWakeReason = 0;
        gPmicIdleTick = 0u;
        customTicks = false; mockTicks = 0u; qtimerCalls = foreignCalls = 0;
        gArmedState = 0u; gSleepKeyHits = 0u; gSleepKeyArmed = gEntryKeyWake = false;
        beginResidencyCalls = endResidencyCalls = 0u;
        gUfsState = {false};
    };
    auto expectRefused = [&](uint32_t sec) {
        wakeAfterSeconds = sec; tb710fu_lpm_before_sleep();
        assert(!alarmSetCalls && tickSuspendHook() == -1 && !alarmSetCalls);
        tb710fu_lpm_enter_masked();
        assert(!gArmedState && !osiCalls && !rscWakeWrites && !votesWrites && !gVotesActive);
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
        assert(!alarmOffCalls && !votesClears && !wakeAfterSeconds && wakeAfterSetCalls == 1u);
    };

    auto attempt = [&](int depth, unsigned mapFails, int psci, bool present = true) {
        reset(present, depth);
        pmicMapFails = mapFails;
        psciRet = psci;
    };
    auto assertWfi = [&] { assert(!gSleepDepth && !armcpu_sleep_deep[0] && !gRpmhReady && !rpmhCalls); };
    attempt(0, 0, 0);
    tb710fu_lpm_init_boot(); tb710fu_lpm_before_sleep();
    assertWfi(); assert(!gPmicInited && !psciSetCalls && !gSleepForceWakeSpi);
    // Transient mapping or PSCI allocation failures retain the requested boot depth.
    for (int d = 1; d <= 3; ++d) for (int k = 0; k < 2; ++k) {
        attempt(d, k == 0, k == 1 ? -12 : 0); tb710fu_lpm_init_boot();
        assertWfi(); assert(!gSleepForceWakeSpi && !selectedWakeIrq() && gPmicInited == (k == 1));
        psciRet = 0; tb710fu_lpm_before_sleep();
        assert(gSleepDepth == d && armcpu_sleep_deep[0] == kSleepStates[d] && gSleepForceWakeSpi == kWakeSpiPmic && selectedWakeIrq() == 1);
        assert(gPmicInited && (pmicRoute() == PmicArmed) && gRpmhReady == (d == 3) && rpmhCalls == (d == 3 ? 1u : 0u));
        assert(!tickSuspendHook()); tb710fu_lpm_enter_masked();
        assert((gVotesActive != 0) == (d == 3) && (votesWrites == 1) == (d == 3));
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    }
    // One attempt per PM preparation. Only pre-write allocation failures can recover.
    attempt(3, 2, 0); tb710fu_lpm_init_boot(); assertWfi(); assert(!gPmicInited);
    tb710fu_lpm_before_sleep(); assertWfi(); assert(!gPmicInited && !pmicMapFails);
    tb710fu_lpm_before_sleep(); assert((pmicRoute() == PmicArmed) && gSleepDepth == 3 && gRpmhReady);
    attempt(3, 0, -12); tb710fu_lpm_init_boot(); tb710fu_lpm_before_sleep(); assertWfi();
    psciRet = 0; tb710fu_lpm_before_sleep(); assert(gSleepDepth == 3 && gSleepForceWakeSpi == kWakeSpiPmic);
    // Permanent errors and storms never retry.
    attempt(3, 0, 0, false); tb710fu_lpm_init_boot(); assertWfi(); assert(gPmicInited && pmicRoute() != PmicArmed);
    pmicPresent = true; tb710fu_lpm_before_sleep(); assertWfi(); assert(pmicRoute() != PmicArmed);
    attempt(3, 0, -22); tb710fu_lpm_init_boot(); psciRet = 0; tb710fu_lpm_before_sleep(); assertWfi(); assert(!gSleepForceWakeSpi && !selectedWakeIrq());
    attempt(3, 0, -12); tb710fu_lpm_init_boot(); for (uint32_t i = 0; i < 1000u; ++i) onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && pmicRoute() != PmicArmed); psciRet = 0; tb710fu_lpm_before_sleep(); assertWfi(); assert(!gSleepForceWakeSpi && !selectedWakeIrq());
    // Explicit sysctl overrides before retry cancel the pending boot retry.
    for (int k = 0; k < 2; ++k) for (int c = 0; c < 5; ++c) {
        attempt(3, k == 0, k == 1 ? -12 : 0); tb710fu_lpm_init_boot(); psciRet = 0;
        decltype(&sleepDepthSysctl) const handlers[] = {sleepDepthSysctl, sleepPsciRawSysctl,
                                                      sleepWakeIrqSysctl, sleepWakeIrqSysctl, sleepDepthSysctl};
        const int values[] = {0, 0, 0, 2, 1};
        assert(writeSysctl(handlers[c], values[c]) == 0);
        tb710fu_lpm_before_sleep();
        if (c < 3) { assertWfi(); assert(!gSleepForceWakeSpi && !selectedWakeIrq()); }
        else if (c == 3) { assertWfi(); assert(gSleepForceWakeSpi == kWakeSpiTlmm && selectedWakeIrq() == 2); }
        else assert(gSleepDepth == 1 && armcpu_sleep_deep[0] == kSleepStates[1] && gSleepForceWakeSpi == kWakeSpiPmic && selectedWakeIrq() == 1 &&
                    !gRpmhReady && !rpmhCalls);
    }

    // A writer cannot race setup or suppress the shallow tick while the route changes.
    reset(true); tb710fu_lpm_init_boot();
    {
        SleepConfigUpdate writer;
        assert(writer.acquired && tickSuspendHook() == -1);
        assert(writeSysctl(sleepDepthSysctl, 0) == EBUSY && writeSysctl(sleepWakeIrqSysctl, 2) == EBUSY);
        assert(writeSysctl(sleepPsciRawSysctl, 0) == EBUSY && gSleepDepth == 3);
    }
    assert(!tickSuspendHook() && gSleepForceWakeSpi == kWakeSpiPmic);

    // A concurrent Hall override survives a late PMIC quarantine.
    assert(writeSysctl(sleepWakeIrqSysctl, 2) == 0);
    armcpu_sleep_drop_wake_spi(kWakeSpiPmic);
    assert(gSleepForceWakeSpi == kWakeSpiTlmm && selectedWakeIrq() == 2);
    // A storm during PSCI setup must roll back both state and depth.
    reset(true); tb710fu_lpm_init_boot(); stormOnSet = true;
    assert(writeSysctl(sleepDepthSysctl, 2) == ENODEV);
    assertWfi(); assert(!gSleepForceWakeSpi && !selectedWakeIrq());

    // A fresh PON edge must survive the transition to masked IRQs. It can
    // race the status read itself, or arrive while UFS enters Hibern8.
    for (int edge = 0; edge <= 5; ++edge) {
        reset(true); tb710fu_lpm_init_boot();
        gSleepUfsMode = 2;
        wakeAfterSeconds = 15;
        tb710fu_lpm_before_sleep();
        if (edge == 0) keyIrqStatus = 0x80;
        assert(tickSuspendHook() == (edge == 0 ? -1 : 0));
        if (edge == 1) keyIrqStatus = 0x80;
        if (edge == 2) injectKeyOnRead = true;
        if (edge == 3) injectKeyOnPark = true;
        if (edge >= 4) alarmIrqStatus = 0x02;
        // A failed alarm disarm is retried once during restore.
        if (edge == 5) alarmOffFailures = 1;
        tb710fu_lpm_enter_masked();
        assert(!keyClears && !injectKeyOnRead && !osiCalls && !votesWrites && !rscWakeWrites);
        assert(ufsParkCalls == (edge == 2 || edge == 3 ? 1u : 0u));
        assert(tb710fu_lpm_pmic_should_wake() == (edge >= 4 ? 2 : 1));
        assert(!keyIrqStatus && keyClears == (edge >= 4 ? 0u : 2u));
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
        assert(!armedState && ufsUnparkCalls == ufsParkCalls && !wakeAfterSeconds);
        assert(alarmSetCalls == (edge == 0 ? 0u : 1u));
        assert(alarmOffCalls == alarmSetCalls + alarmOffFailures);
    }
    // Neither an already-serviced press nor another bit on the PON APID
    // should suppress the normal E3 sequence.
    reset(true); tb710fu_lpm_init_boot();
    keyIrqStatus = 0x80; onPmicIrq(nullptr);
    assert(!keyIrqStatus && gPmicKeyHits == 1u);
    keyIrqStatus = 0x40;
    tb710fu_lpm_before_sleep(); assert(tickSuspendHook() == 0);
    tb710fu_lpm_enter_masked();
    assert(gVotesActive && votesWrites == 1 && !tb710fu_lpm_pmic_should_wake() && !keyIrqStatus);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    // A cancelled PM notification never reaches tick suspension.
    reset(true); tb710fu_lpm_init_boot();
    wakeAfterSeconds = 3;
    tb710fu_lpm_before_sleep();
    assert(!alarmSetCalls && !alarmOffCalls && !gArmedState);
    tb710fu_lpm_before_sleep();
    assert(!alarmSetCalls && !tickSuspendHook() && alarmSetCalls == 1);
    tb710fu_lpm_enter_masked();
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(alarmOffCalls == 1 && !wakeAfterSeconds);

    // Normal untimed standby uses PMIC wake without borrowing the RTC.
    reset(true); tb710fu_lpm_init_boot();
    tb710fu_lpm_before_sleep();
    assert(!tickSuspendHook() && !alarmSetCalls);
    tb710fu_lpm_enter_masked();
    assert(gVotesActive && votesWrites == 1 && osiCalls == 2 && armedState == kSleepStates[3]);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(!alarmOffCalls && !wakeAfterSetCalls && !gVotesActive && !armedState);

    // Additional shared-bus votes require all producers parked. Neither
    // an absent implementation nor disabled UFS parking counts as success.
    for (int mode = 0; mode <= 3; ++mode) {
        for (int ufs = 0; ufs <= 2; ++ufs) {
            for (unsigned failure = 0; failure <= 7; ++failure) {
                reset(true); tb710fu_lpm_init_boot();
                gSleepRpmhMode = mode; gSleepUfsMode = ufs;
                if (failure == 1) gpuAtRest = false;
                if (failure == 2) displayAtRest = false;
                if (failure == 3) audioAtRest = false;
                if (failure == 4) storageRc = -11;
                if (failure == 5) tb710fu_a750_sleep_ready = nullptr;
                if (failure == 6) tb710fu_gop_sleep_ready = nullptr;
                if (failure == 7) pendingAt = 0;
                tb710fu_lpm_before_sleep();
                assert(!tickSuspendHook());
                tb710fu_lpm_enter_masked();
                const bool optional = mode >= 2 && ufs >= (mode == 3 ? 2 : 1);
                const bool liveDdr = mode == 1 && ufs >= 1 && failure == 4;
                const bool allowed = (mode == 1 && !liveDdr) || (optional && !failure);
                assert((votesWrites == 1) == allowed && (gVotesActive != 0) == allowed);
                assert(audioChecks == (optional && (!failure || failure == 3) ? 1u : 0u));
                assert((gLastVotesRc < 0) == ((mode >= 2 && !allowed) || liveDdr));
                if (liveDdr) assert(gLastVotesRc == -111 && !tcsReadyCalls && !snapshotCalls);
                tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
                assert(votesClears == votesWrites);
                if (liveDdr) assert(!ufsUnparkCalls);
            }
        }
    }

    // DDR-only mode suppresses TCS votes on ufsPark == -11 (live/unreadable
    // UTRLDBR or UTMRLDBR), keeps RSC wake/OSI, never unparks, and recovers
    // on the next clean cycle. Unrequested UFS mode 0 and other errors remain unchanged.
    for (int ufs = 1; ufs <= 2; ++ufs) {
        reset(true); tb710fu_lpm_init_boot();
        gSleepRpmhMode = 1; gSleepUfsMode = ufs; storageRc = -11;
        tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
        tb710fu_lpm_enter_masked();
        assert(rscWakeWrites == 1u && osiCalls == 2u && !gLastOsiRc && gUfsParkRc == -11);
        assert(gLastVotesRc == -111 && !tcsReadyCalls && !snapshotCalls && !votesWrites && !gVotesActive);
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
        assert(!votesClears && !ufsUnparkCalls);

        storageRc = 0;
        tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
        tb710fu_lpm_enter_masked();
        assert(rscWakeWrites == 2u && osiCalls == 4u && !gLastOsiRc && !gUfsParkRc);
        assert(gLastVotesRc == 3 && tcsReadyCalls == 1u && snapshotCalls == 1u && votesWrites == 1u && gVotesActive);
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
        assert(votesClears == 1u && !gVotesActive && ufsUnparkCalls == 1u);

        constexpr int errors[] = {-12, -10, -5, -4, -3, 1};
        for (int otherErr : errors) {
            reset(true); tb710fu_lpm_init_boot();
            gSleepRpmhMode = 1; gSleepUfsMode = ufs; storageRc = otherErr;
            tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
            tb710fu_lpm_enter_masked();
            assert(gUfsParkRc == otherErr && gLastVotesRc == 3 && snapshotCalls == 1u && votesWrites == 1u && gVotesActive);
            tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
            assert(votesClears == 1u && !ufsUnparkCalls);
        }
    }
    reset(true); tb710fu_lpm_init_boot();
    gSleepRpmhMode = 1; gSleepUfsMode = 0; storageRc = -11;
    tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
    tb710fu_lpm_enter_masked();
    assert(!ufsParkCalls && gUfsParkRc == 1 && gLastVotesRc == 3 && snapshotCalls == 1u && votesWrites == 1u && gVotesActive);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(votesClears == 1u && !ufsUnparkCalls);

    // Late CPU_OFF can keep either half of the handshake denied for >3 ms.
    for (unsigned deny = 0; deny <= 1; ++deny) {
        reset(true); tb710fu_lpm_init_boot(); tb710fu_lpm_before_sleep();
        osiDenyMode = deny; osiFailures = 70;
        assert(tickSuspendHook() == 0);
        tb710fu_lpm_enter_masked();
        assert(gLastOsiRc == 0 && !osiFailures && lastOsiMode == 1 && votesWrites == 1);
        assert(osiPauseUs >= 3000 && osiPauseUs < 20000);
        const unsigned calls = osiCalls;
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
        assert(osiCalls == calls && votesClears == 1);
    }

    // Permanent failure and pending PON must not enter a long masked wait.
    for (int error = -1; error >= -3; --error) {
        reset(true); tb710fu_lpm_init_boot(); tb710fu_lpm_before_sleep();
        osiError = error; osiFailures = 5000;
        if (error == -3) pendingAt = 500;
        assert(tickSuspendHook() == 0);
        tb710fu_lpm_enter_masked();
        assert(gLastOsiRc == error && !votesWrites && !gVotesActive);
        assert(osiPauseUs == (error == -3 ? 500u : 0u));
        tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    }
    reset(true); tb710fu_lpm_init_boot(); tb710fu_lpm_before_sleep();
    osiFailures = 5000;
    assert(tickSuspendHook() == 0);
    tb710fu_lpm_enter_masked();
    assert(gLastOsiRc == -3 && !votesWrites && !gVotesActive && osiCalls <= 400);
    assert(osiPauseUs >= 3000 && osiPauseUs < 20000);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    // A WFI cycle must not reuse a previous timed E3 arm.
    reset(true); tb710fu_lpm_init_boot();
    assert(tickSuspendHook == suspendStandbyPoll && gSleepDepth == 3 && selectedWakeIrq() == 1);
    assert(gSleepForceWakeSpi == kWakeSpiPmic && armcpu_sleep_deep[0] == kSleepStates[3] && !alarmSetCalls);
    wakeAfterSeconds = 30u; tb710fu_lpm_before_sleep();
    assert(!alarmSetCalls && tickSuspendHook() == 0 && alarmSetCalls == 1u && lastAlarmSeconds == 30u && !gAlarmRc);
    tb710fu_lpm_enter_masked();
    assert(!gArmedState && osiCalls == 2u && lastOsiMode == 1u && !gLastOsiRc && rscWakeWrites == 1u && votesWrites == 1u && gVotesActive);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(alarmOffCalls == 1u && gAlarmRc == 1 && votesClears == 1u && !gVotesActive && !wakeAfterSeconds && wakeAfterSetCalls == 1u);
    armcpu_sleep_deep[0] = 0u; tb710fu_lpm_before_sleep();
    assert(tickSuspendHook() == -1 && alarmSetCalls == 1u);
    tb710fu_lpm_enter_masked();
    assert(!gArmedState && osiCalls == 2u && rscWakeWrites == 1u && votesWrites == 1u && !gVotesActive);
    tb710fu_lpm_exit_masked();
    assert(alarmOffCalls == 1u && votesClears == 1u);

    // Alarm failure keeps the poll for one cycle, preserving the requested policy.
    reset(true); tb710fu_lpm_init_boot();
    wakeAfterSeconds = 15u; alarmSetRet = -4; tb710fu_lpm_before_sleep();
    assert(!alarmSetCalls && tickSuspendHook() == -1 && alarmSetCalls == 1u && gAlarmRc == -4);
    assert(gSleepDepth == 3 && selectedWakeIrq() == 1 && gSleepForceWakeSpi == kWakeSpiPmic && armcpu_sleep_deep[0] == kSleepStates[3]);
    tb710fu_lpm_enter_masked();
    assert(!gArmedState && !osiCalls && !rscWakeWrites && !votesWrites && !gVotesActive);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(!alarmOffCalls && !wakeAfterSeconds && wakeAfterSetCalls == 1u);
    wakeAfterSeconds = 20u; alarmSetRet = 0; tb710fu_lpm_before_sleep();
    assert(tickSuspendHook() == 0 && alarmSetCalls == 2u && lastAlarmSeconds == 20u && !gAlarmRc);
    tb710fu_lpm_enter_masked();
    assert(!gArmedState && osiCalls == 2u && rscWakeWrites == 1u && votesWrites == 1u && gVotesActive);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(alarmOffCalls == 1u && votesClears == 1u && !wakeAfterSeconds && wakeAfterSetCalls == 2u);

    // An IRQ storm before sleep quarantines SPI 513 and blocks deep sleep.
    reset(true); tb710fu_lpm_init_boot();
    for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
    assert(pmicRoute() != PmicStorm && (pmicRoute() == PmicArmed) && gSleepForceWakeSpi == kWakeSpiPmic && !spiMaskCalls);
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && pmicRoute() != PmicArmed && spiMaskCalls == 1u && lastMaskedSpi == kWakeSpiPmic && lastMaskedState);
    assert(!gSleepForceWakeSpi && !selectedWakeIrq());
    expectRefused(10u);

    // An absent PMIC or a failed context allocation leaves only WFI.
    reset(false); tb710fu_lpm_init_boot();
    assert(tickSuspendHook == suspendStandbyPoll && !gSleepDepth && !selectedWakeIrq() && !armcpu_sleep_deep[0]);
    assert(psciSetCalls == 1u && !lastPsciSet);
    expectRefused(10u);
    reset(true); psciRet = -12; tb710fu_lpm_init_boot();
    assert(!gSleepDepth && !selectedWakeIrq() && !armcpu_sleep_deep[0]);
    expectRefused(10u);

    // Raw C4 while depth=3 arms C4 only (no OSI, no RSC wake, no votes).
    reset(true); tb710fu_lpm_init_boot();
    armcpu_sleep_deep[0] = kSleepStates[1]; wakeAfterSeconds = 12u; tb710fu_lpm_before_sleep();
    assert(!alarmSetCalls && tickSuspendHook() == 0 && alarmSetCalls == 1u && lastAlarmSeconds == 12u && gArmedState == kSleepStates[1]);
    tb710fu_lpm_enter_masked();
    assert(!gArmedState && !osiCalls && !rscWakeWrites && !votesWrites && !gVotesActive);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();
    assert(alarmOffCalls == 1u && !votesClears && !wakeAfterSeconds && wakeAfterSetCalls == 1u);

    // A disabled wake SPI or Hall-only override keeps power-key polling.
    reset(true); tb710fu_lpm_init_boot();
    gSleepForceWakeSpi = 0u;
    expectRefused(10u);
    reset(true); tb710fu_lpm_init_boot();
    gSleepForceWakeSpi = kWakeSpiTlmm;
    expectRefused(10u);

    // The reset vector may lose GIC pending bits. Recover only real latches
    // and break the empty IRQ run only for a positively identified wake.
    for (unsigned test = 0; test < 64; ++test) {
        reset(true); tb710fu_lpm_init_boot();
        const bool armedAlarm = test & 1u;
        if (armedAlarm) wakeAfterSeconds = 10u;
        tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
        tb710fu_lpm_enter_masked();
        gPmicIdleRun = 999u;
        const bool seen = test & 2u;
        if (seen) {
            keyIrqStatus = 0x80u;
            assert(tb710fu_lpm_pmic_should_wake() == 1 && !keyIrqStatus);
        }
        keyIrqStatus = (test & 4u ? 0x40u : 0u) | (test & 8u ? 0x80u : 0u);
        alarmIrqStatus = (test & 16u ? 4u : 0u) | (test & 32u ? 2u : 0u);
        const int expected = seen || (test & 8u) ? 1 : (armedAlarm && (test & 32u) ? 2 : 0);
        const unsigned clears = (seen ? 2u : 0u) + (keyIrqStatus ? 2u : 0u);
        assert(tb710fu_lpm_exit_masked() == expected);
        assert(gPmicWakeReason == static_cast<uint32_t>(expected));
        assert(!keyIrqStatus && keyClears == clears && gAlarmRc == 1);
        assert(alarmOffCalls == (armedAlarm ? 1u : 0u));
        assert(!gPmicIrqs && !gPmicKeyHits && !gPmicAlarmHits);
        assert(gPmicIdleRun == (expected ? 0u : 999u));
        tb710fu_lpm_after_wake();
    }

    // Masked key breaks a 999 empty IRQ run before the next awake blank IRQ;
    // a normal storm and an unclassified restore still quarantine at 1000.
    reset(true); tb710fu_lpm_init_boot();
    for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 999u && gPmicIrqs == 999u && !gPmicKeyHits && !gPmicAlarmHits);
    tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
    tb710fu_lpm_enter_masked();
    keyIrqStatus = 0x80u;
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicWakeReason == 1u && gPmicIdleRun == 0u);
    assert(gPmicIrqs == 999u && !gPmicKeyHits && !gPmicAlarmHits);
    tb710fu_lpm_after_wake();
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 1u && gPmicIrqs == 1000u && !spiMaskCalls && gSleepForceWakeSpi == kWakeSpiPmic);
    for (uint32_t i = 0u; i < 998u; ++i) onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 999u && !spiMaskCalls);
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && spiMaskCalls == 1u && lastMaskedSpi == kWakeSpiPmic && lastMaskedState && !gSleepForceWakeSpi);

    reset(true); tb710fu_lpm_init_boot();
    for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
    tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
    tb710fu_lpm_enter_masked();
    keyIrqStatus = 0x40u;
    assert(tb710fu_lpm_exit_masked() == 0 && gPmicWakeReason == 0u && gPmicIdleRun == 999u);
    tb710fu_lpm_after_wake();
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && spiMaskCalls == 1u && lastMaskedSpi == kWakeSpiPmic && lastMaskedState && !gSleepForceWakeSpi);

    // Preserve the PON route across sparse IRQs and quarantine a real burst.
    constexpr uint64_t kSec = 19200000ull;

    // 3600 empty events spaced >1 s apart never storm and keep deep sleep armed.
    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = kSec;
    for (uint32_t i = 0u; i < 3600u; ++i) {
        onPmicIrq(nullptr);
        assert(pmicRoute() == PmicArmed && gPmicIdleRun == 1u && !spiMaskCalls);
        mockTicks += kSec + 1ull;
    }
    assert(foreignCalls == 3600u && qtimerCalls == 3600u);
    assert(gSleepForceWakeSpi == kWakeSpiPmic && selectedWakeIrq() == 1);
    tb710fu_lpm_before_sleep(); assert(tickSuspendHook() == 0);
    tb710fu_lpm_enter_masked();
    assert(gVotesActive && armedState == kSleepStates[3]);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    // Exact 1 s boundary: 999 fast -> 1 s quiet -> 1st event stays at 999,
    // 2nd fast event hits 1000 and quarantines.
    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = 10ull * kSec;
    for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 999u && !spiMaskCalls);
    mockTicks = 11ull * kSec; // exact 1 full second since accounted tick
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 999u && !spiMaskCalls && gSleepForceWakeSpi == kWakeSpiPmic);
    tb710fu_lpm_before_sleep(); assert(tickSuspendHook() == 0);
    mockTicks += kSec - 1ull;
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && gPmicIdleRun == 1000u && spiMaskCalls == 1u &&
           lastMaskedSpi == kWakeSpiPmic && lastMaskedState && !gSleepForceWakeSpi && !selectedWakeIrq());
    // State stays quarantined even after a long gap, positive latch, and re-init.
    mockTicks += 3600ull * kSec;
    keyIrqStatus = 0x80u; onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && gPmicIdleRun == 0u && gPmicIdleTick == 0u &&
           !gSleepForceWakeSpi && !selectedWakeIrq() && !ensurePmicIrqInited());
    tb710fu_lpm_before_sleep(); assert(tickSuspendHook() == -1);

    // Invalid clocks must all quarantine on event 1000.
    for (int mode = 0; mode < 5; ++mode) {
        reset(true); tb710fu_lpm_init_boot();
        customTicks = true;
        for (uint32_t i = 0u; i < 1000u; ++i) {
            if (mode == 0) mockTicks = 0u;
            else if (mode == 1) mockTicks = 50ull * kSec;
            else if (mode == 2) mockTicks = (2000ull - i) * kSec;
            else if (mode == 3) mockTicks = (i & 1u) ? 50ull * kSec : 100ull * kSec;
            else mockTicks = (i & 1u) ? 0u : 100ull * kSec;
            onPmicIrq(nullptr);
            assert(gPmicIdleRun == i + 1u);
            assert((pmicRoute() == PmicStorm) == (i == 999u));
        }
        assert(spiMaskCalls == 1u && !gSleepForceWakeSpi && !selectedWakeIrq());
    }

    // Regression: old near-1Hz sub-second spacing and 0.99/1.01 s jittered 1 Hz
    // never trip quarantine across 3600 events.
    for (int kind = 0; kind < 2; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        customTicks = true; mockTicks = kSec;
        for (uint32_t i = 0u; i < 3600u; ++i) {
            onPmicIrq(nullptr);
            assert(pmicRoute() == PmicArmed && gPmicIdleRun <= 2u && !spiMaskCalls);
            const uint64_t jitter = kSec / 100u;
            mockTicks += kind ? ((i & 1u) ? kSec + jitter : kSec - jitter) : kSec - 1ull;
        }
        assert(gSleepForceWakeSpi == kWakeSpiPmic && selectedWakeIrq() == 1);
    }

    // True sustained 2 Hz and fast 1000-in-1s bursts still quarantine at run 1000.
    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = kSec;
    uint32_t hz2Count = 0u;
    for (; hz2Count < 4000u && pmicRoute() != PmicStorm; ++hz2Count) {
        onPmicIrq(nullptr);
        mockTicks += kSec / 2ull;
    }
    assert(pmicRoute() == PmicStorm && gPmicIdleRun == 1000u && hz2Count == 1998u &&
           spiMaskCalls == 1u && !gSleepForceWakeSpi && !selectedWakeIrq());

    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = kSec;
    for (uint32_t i = 0u; i < 999u; ++i) {
        onPmicIrq(nullptr);
        assert(pmicRoute() == PmicArmed && gPmicIdleRun == i + 1u && !spiMaskCalls);
        if (i < 998u) mockTicks += 1000ull;
    }
    mockTicks = kSec + (kSec - 1ull);
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicStorm && gPmicIdleRun == 1000u &&
           spiMaskCalls == 1u && !gSleepForceWakeSpi && !selectedWakeIrq());

    // Large gaps saturate at zero without underflow; post-UINT64_MAX wraps do not credit.
    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = kSec;
    for (uint32_t i = 0u; i < 10u; ++i) { onPmicIrq(nullptr); mockTicks += 1000ull; }
    assert(gPmicIdleRun == 10u);
    mockTicks += 5ull * kSec; onPmicIrq(nullptr);
    assert(gPmicIdleRun == 6u);
    mockTicks = UINT64_MAX; onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 1u && gPmicIdleTick == UINT64_MAX);
    mockTicks = kSec; onPmicIrq(nullptr);
    assert(gPmicIdleRun == 2u && gPmicIdleTick == UINT64_MAX);

    // Positive key/alarm latches clear run and timestamp without calling qtimerTicks.
    for (int kind = 0; kind < 2; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        customTicks = true; mockTicks = 100ull * kSec;
        for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
        assert(gPmicIdleRun == 999u && gPmicIdleTick == 100ull * kSec);
        const unsigned callsBefore = qtimerCalls;
        if (kind == 0) keyIrqStatus = 0x80u; else alarmIrqStatus = 0x02u;
        onPmicIrq(nullptr);
        assert(gPmicIdleRun == 0u && gPmicIdleTick == 0u && qtimerCalls == callsBefore);
        assert((kind == 0 ? gPmicKeyHits : gPmicAlarmHits) == 1u && pmicRoute() == PmicArmed);
        keyIrqStatus = alarmIrqStatus = 0u;
        mockTicks = 50ull * kSec; onPmicIrq(nullptr);
        assert(gPmicIdleRun == 1u && gPmicIdleTick == 50ull * kSec && pmicRoute() == PmicArmed);
    }

    // Verified masked wake clears both idle run and timestamp.
    reset(true); tb710fu_lpm_init_boot();
    customTicks = true; mockTicks = 100ull * kSec;
    for (uint32_t i = 0u; i < 999u; ++i) onPmicIrq(nullptr);
    assert(gPmicIdleRun == 999u && gPmicIdleTick == 100ull * kSec);
    tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
    tb710fu_lpm_enter_masked();
    keyIrqStatus = 0x80u;
    assert(tb710fu_lpm_exit_masked() == 1 && gPmicIdleRun == 0u && gPmicIdleTick == 0u);
    tb710fu_lpm_after_wake();
    onPmicIrq(nullptr);
    assert(pmicRoute() == PmicArmed && gPmicIdleRun == 1u && !spiMaskCalls);

    // Bounded active TCS drain before snapshotWakeVotes: transient, timeouts, corruption, PMIC preemption, gates.
    auto enterDrain = [&] {
        tb710fu_lpm_before_sleep(); assert(!tickSuspendHook());
        tb710fu_lpm_enter_masked();
    };
    auto exitDrain = [&] { tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake(); };

    // Transient busy clears on read #4 (30 us) and on boundary read #11 (100 us).
    const unsigned transientBusy[2] = {3u, 10u};
    for (unsigned busyReads : transientBusy) {
        reset(true); tb710fu_lpm_init_boot();
        for (unsigned i = 0u; i < busyReads; ++i) tcsReadySeq[i] = -16;
        tcsReadySeq[busyReads] = 0; tcsReadySeqLen = busyReads + 1u;
        enterDrain();
        assert(rscWakeWrites == 1u && tcsReadyCalls == busyReads + 1u && osiPauseUs == busyReads * 10u);
        assert(snapshotCalls == 1u && votesWrites == 1u && gVotesActive == 1u && gLastVotesRc == 3);
        exitDrain();
    }

    // Timeout via 100 us / 11 reads, faster elapsed clock, and no simulated elapsed time.
    for (int kind = 0; kind < 3; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        tcsReadyDefault = -16;
        if (kind >= 1) { customTicks = true; mockTicks = 1000u; spinTickStep = kind == 1 ? 960u : 0u; }
        enterDrain();
        assert(rscWakeWrites == 1u && !snapshotCalls && !votesWrites && !gVotesActive && gLastVotesRc == -16);
        assert(tcsReadyCalls == (kind == 1 ? 3u : 11u) && osiPauseUs == (kind == 1 ? 20u : 100u));
        exitDrain();
    }

    // Corruption (-5) stops immediately without further spins or snapshot.
    const unsigned corruptBusy[2] = {0u, 2u};
    for (unsigned busyReads : corruptBusy) {
        reset(true); tb710fu_lpm_init_boot();
        for (unsigned i = 0u; i < busyReads; ++i) tcsReadySeq[i] = -16;
        tcsReadySeq[busyReads] = -5; tcsReadySeqLen = busyReads + 1u;
        enterDrain();
        assert(rscWakeWrites == 1u && tcsReadyCalls == busyReads + 1u && osiPauseUs == busyReads * 10u);
        assert(!snapshotCalls && !votesWrites && !gVotesActive && gLastVotesRc == -5);
        exitDrain();
    }

    // PMIC preemption (SPI 513 pending or wakeLatched key/alarm) aborts drain without snapshot.
    for (int kind = 0; kind < 5; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        tcsReadyDefault = -16;
        if (kind == 0) pendingAt = 0u;
        else if (kind == 1) pendingAt = 30u;
        else if (kind == 2) injectKeyOnSpin = 2u;
        else if (kind == 3) { wakeAfterSeconds = 10u; injectAlarmOnSpin = 2u; }
        else { tcsReadySeq[0] = -16; tcsReadySeq[1] = 0; tcsReadySeqLen = 2u; injectKeyOnSpin = 1u; }
        enterDrain();
        const uint32_t wantCalls = kind == 0 || kind == 4 ? 1u : (kind == 1 ? 3u : 2u);
        const uint32_t wantUs = kind == 0 ? 0u : (kind == 1 ? 30u : (kind == 4 ? 10u : 20u));
        assert(rscWakeWrites == 1u && tcsReadyCalls == wantCalls && osiPauseUs == wantUs);
        assert(!snapshotCalls && !votesWrites && !gVotesActive && gLastVotesRc == -16 && !keyClears);
        exitDrain();
    }

    // Existing gates still prevent any drain poll; rscWriteNextWake(~0ULL) remains intact.
    for (int gate = 0; gate < 3; ++gate) {
        reset(true); tb710fu_lpm_init_boot();
        tcsReadyDefault = -16;
        if (gate == 0) gSleepRpmhMode = 0;
        else if (gate == 1) { osiError = -1; osiFailures = 5u; }
        else { gSleepRpmhMode = 2; gSleepUfsMode = 1; gpuAtRest = false; }
        enterDrain();
        assert(rscWakeWrites == 1u && !tcsReadyCalls && !osiPauseUs && !snapshotCalls && !votesWrites);
        exitDrain();
    }

    reset(true); tb710fu_lpm_init_boot();
    injectKeyOnSnapshot = true;
    enterDrain();
    assert(snapshotCalls == 1u && !votesWrites && !gVotesActive && gLastVotesRc == -114);
    assert(!keyClears && keyIrqStatus == 0x80u);
    exitDrain();

    // Late busy or corruption reported by tcsSetsWrite leaves votes inactive.
    const int lateRets[2] = {-16, -5};
    for (int ret : lateRets) {
        reset(true); tb710fu_lpm_init_boot();
        tcsReadySeq[0] = -16; tcsReadySeq[1] = 0; tcsReadySeqLen = 2u; tcsWriteRet = ret;
        enterDrain();
        assert(tcsReadyCalls == 2u && osiPauseUs == 10u && snapshotCalls == 1u && votesWrites == 1u);
        assert(!gVotesActive && gLastVotesRc == ret);
        exitDrain();
    }

    // Confirmed foreign-only INTID 513 lets default mode-1 OSI (-3) and TCS
    // drain (-16) retries finish without clearing or masking any IRQ.
    for (unsigned deny = 0u; deny <= 1u; ++deny) {
        reset(true); tb710fu_lpm_init_boot();
        gPmicKey.apid = 5; gPmicAlarm.apid = 7; // same word
        gSpmiApids = 35u;
        intrWords[0] = 1u << 12;
        pendingAt = 0u; osiDenyMode = deny; osiFailures = 2u;
        tcsReadySeq[0] = -16; tcsReadySeq[1] = -16; tcsReadySeq[2] = 0; tcsReadySeqLen = 3u;
        enterDrain();
        assert(gLastOsiRc == 0 && !osiFailures && osiCalls == (deny ? 6u : 4u));
        assert(tcsReadyCalls == 3u && osiPauseUs == 120u && snapshotCalls == 1u);
        assert(votesWrites == 1u && gVotesActive == 1u && gLastVotesRc == 3);
        assert(keyStatusReads >= 2u && alarmStatusReads >= 2u);
        assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
        exitDrain();
    }

    // Key and alarm in separate words with foreign APID in the second word.
    reset(true); tb710fu_lpm_init_boot();
    gPmicKey.apid = 5; gPmicAlarm.apid = 33;
    intrWords[1] = 1u << 2; // APID 34
    pendingAt = 0u; osiFailures = 2u;
    tcsReadySeq[0] = -16; tcsReadySeq[1] = 0; tcsReadySeqLen = 2u;
    enterDrain();
    assert(gLastOsiRc == 0 && votesWrites == 1u && gVotesActive == 1u && gLastVotesRc == 3);
    assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
    exitDrain();

    // Non-mode-1 (0, 2, 3) preserves original raw abort even on confirmed foreign APID.
    const int otherModes[3] = {0, 2, 3};
    for (int mode : otherModes) {
        reset(true); tb710fu_lpm_init_boot();
        gSleepRpmhMode = mode; intrWords[0] = 1u << 12;
        pendingAt = 0u; osiFailures = 5u;
        enterDrain();
        assert(gLastOsiRc == -3 && !osiPauseUs && !intrReads && !votesWrites && !gVotesActive);
        assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
        exitDrain();
    }
    const int optInModes[2] = {2, 3};
    for (int mode : optInModes) {
        reset(true); tb710fu_lpm_init_boot();
        gSleepRpmhMode = mode; gSleepUfsMode = 2; intrWords[0] = 1u << 12;
        pendingAt = 0u; osiFailures = 0u; tcsReadyDefault = -16;
        enterDrain();
        assert(gLastOsiRc == 0 && !votesWrites && !gVotesActive && gLastVotesRc == -114);
        assert(!tcsReadyCalls && !intrReads && !keyClears && !alarmClears && !intrClears);
        exitDrain();
    }

    // Real wake edge during OSI retry, TCS drain, or classification aborts immediately.
    for (int kind = 0; kind < 4; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        intrWords[0] = 1u << 12; pendingAt = 0u; osiFailures = 5u;
        if (kind == 0) injectKeyOnGic = 2u;
        else if (kind == 1) injectAlarmOnGic = 2u;
        else if (kind == 2) injectKeyOnIntrRead = true;
        else injectAlarmOnIntrRead = true;
        enterDrain();
        assert(gLastOsiRc == -3 && !votesWrites && !gVotesActive);
        assert(osiPauseUs == (kind >= 2 ? 0u : 50u));
        assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
        exitDrain();
    }
    for (int kind = 0; kind < 2; ++kind) {
        reset(true); tb710fu_lpm_init_boot();
        intrWords[0] = 1u << 12; pendingAt = 0u; tcsReadyDefault = -16;
        if (kind == 0) injectKeyOnSpin = 1u;
        else injectAlarmOnSpin = 1u; // even with gAlarmRc != 0
        enterDrain();
        assert(gLastOsiRc == 0 && tcsReadyCalls == 1u && osiPauseUs == 10u);
        assert(!snapshotCalls && !votesWrites && !gVotesActive && gLastVotesRc == -16);
        assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
        exitDrain();
    }

    // Normal no-pending path retains the single original GIC status check.
    reset(true); tb710fu_lpm_init_boot();
    gicStatusVal = 2u; intrWords[0] = 1u << 12;
    assert(!pmicWakePending(true) && gicStatusCalls == 1u && !intrReads);
    assert(!keyStatusReads && !alarmStatusReads);

    // Every missing, malformed, or ambiguous case keeps the raw abort.
    for (int bad = 0; bad < 20; ++bad) {
        reset(true); tb710fu_lpm_init_boot();
        intrWords[0] = 1u << 12; gicStatusVal = 3u;
        if (bad == 0) gicStatusVal = 1u; // pending without enabled
        else if (bad == 1) gicStatusVal = 7u;
        else if (bad == 2) gPmicRoute = PmicStorm;
        else if (bad == 3) gSleepForceWakeSpi = kWakeSpiTlmm;
        else if (bad == 4) gIntrVa = nullptr;
        else if (bad == 5) gSpmiApids = 0u;
        else if (bad == 6) gSpmiApids = 1025u;
        else if (bad == 7) gPmicKey.rc = -13;
        else if (bad == 8) gPmicAlarm.rc = -2;
        else if (bad == 9) gPmicKey.owner = 1u;
        else if (bad == 10) gPmicAlarm.owner = 1u;
        else if (bad == 11) gPmicKey.apid = -1;
        else if (bad == 12) gPmicAlarm.apid = static_cast<int32_t>(gSpmiApids);
        else if (bad == 13) gPmicAlarm.apid = gPmicKey.apid;
        else if (bad == 14) intrWords[0] = UINT32_MAX;
        else if (bad == 15) { gSpmiApids = 35u; intrWords[1] = 1u << 3; }
        else if (bad == 16) intrWords[0] = 0u; // no positive foreign APID
        else if (bad == 17) intrWords[0] |= 1u << 5; // key APID in same word
        else if (bad == 18) keyIrqStatus = 0x40u; // unrelated bit on key
        else alarmIrqStatus = 0x04u; // unrelated bit on alarm
        assert(pmicWakePending(true));
        assert(!keyClears && !alarmClears && !intrClears && !spiMaskCalls);
    }
    reset(true); tb710fu_lpm_init_boot();
    intrWords[0] = 1u << 12; gicStatusVal = 3u; gPmicKey.chn = nullptr;
    assert(pmicWakePending(true));
    gPmicKey.chn = &keyChn; gPmicAlarm.chn = nullptr;
    assert(pmicWakePending(true));

    // Entry PON IRQ serviced during WillSleep: captured & consumed once,
    // skips UFS+OSI+RPMh while preserving paired residency, no alarm/clears.
    reset(true); tb710fu_lpm_init_boot();
    gSleepUfsMode = 2; wakeAfterSeconds = 15u;
    tb710fu_lpm_before_sleep();
    keyIrqStatus = 0x80u; onPmicIrq(nullptr);
    assert(!keyIrqStatus && gPmicKeyHits == 1u && keyClears == 2u);
    assert(tickSuspendHook() == 1 && !alarmSetCalls && gAlarmRc == 1 && !gArmedState);
    tb710fu_lpm_enter_masked();
    assert(beginResidencyCalls == 1u && !armedState && !ufsParkCalls && !osiCalls &&
           !rscWakeWrites && !votesWrites && !gVotesActive);
    assert(tb710fu_lpm_pmic_should_wake() == 1 && gPmicWakeReason == 1u && keyClears == 2u);
    assert(tb710fu_lpm_pmic_should_wake() == 0 && keyClears == 2u);
    assert(tb710fu_lpm_exit_masked() == 1 && endResidencyCalls == 1u && !ufsUnparkCalls && !alarmOffCalls);
    tb710fu_lpm_after_wake();
    assert(!wakeAfterSeconds && wakeAfterSetCalls == 1u);

    // Second clean entry after an entry-IRQ cycle enters E3 normally.
    tb710fu_lpm_before_sleep();
    assert(tickSuspendHook() == 0 && gArmedState == kSleepStates[3]);
    tb710fu_lpm_enter_masked();
    assert(beginResidencyCalls == 2u && armedState == kSleepStates[3] && ufsParkCalls == 1u &&
           osiCalls == 2u && rscWakeWrites == 1u && votesWrites == 1u && gVotesActive);
    assert(tb710fu_lpm_pmic_should_wake() == 0);
    assert(tb710fu_lpm_exit_masked() == 0 && endResidencyCalls == 2u && ufsUnparkCalls == 1u && votesClears == 1u);
    tb710fu_lpm_after_wake();

    // Cancelled WillSleep with serviced PON rebaselines on the next WillSleep.
    reset(true); tb710fu_lpm_init_boot();
    tb710fu_lpm_before_sleep();
    keyIrqStatus = 0x80u; onPmicIrq(nullptr);
    assert(gPmicKeyHits == 1u);
    tb710fu_lpm_before_sleep();
    assert(tickSuspendHook() == 0 && gArmedState == kSleepStates[3]);
    tb710fu_lpm_enter_masked();
    assert(gVotesActive && votesWrites == 1u && !tb710fu_lpm_pmic_should_wake());
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    // Unrelated PON APID bits and invalid UINT32_MAX during WillSleep are ignored;
    // raw latched key and non-PMIC routes stay -1.
    reset(true); tb710fu_lpm_init_boot();
    tb710fu_lpm_before_sleep();
    keyIrqStatus = 0x40u; onPmicIrq(nullptr);
    assert(!keyIrqStatus && gPmicKeyHits == 0u && keyClears == 2u);
    keyIrqStatus = UINT32_MAX; onPmicIrq(nullptr);
    assert(keyIrqStatus == UINT32_MAX && gPmicKeyHits == 0u && keyClears == 2u);
    assert(!foreignCalls && gPmicIdleRun == 1u);
    keyIrqStatus = 0u;
    alarmIrqStatus = UINT32_MAX; onPmicIrq(nullptr);
    assert(alarmIrqStatus == UINT32_MAX && !gPmicAlarmHits && !alarmClears && !alarmOffCalls);
    assert(!foreignCalls && gPmicIdleRun == 2u);
    alarmIrqStatus = 0u;
    assert(tickSuspendHook() == 0 && gArmedState == kSleepStates[3]);
    tb710fu_lpm_enter_masked();
    assert(gVotesActive && votesWrites == 1u && !tb710fu_lpm_pmic_should_wake());
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    reset(true); tb710fu_lpm_init_boot();
    tb710fu_lpm_before_sleep();
    keyIrqStatus = 0x80u; onPmicIrq(nullptr);
    keyIrqStatus = 0x80u;
    assert(tickSuspendHook() == -1 && !gEntryKeyWake);
    tb710fu_lpm_enter_masked();
    assert(tb710fu_lpm_pmic_should_wake() == 1 && !keyIrqStatus);
    tb710fu_lpm_exit_masked(); tb710fu_lpm_after_wake();

    reset(true); tb710fu_lpm_init_boot();
    tb710fu_lpm_before_sleep();
    keyIrqStatus = 0x80u; onPmicIrq(nullptr);
    gSleepForceWakeSpi = kWakeSpiTlmm;
    assert(tickSuspendHook() == -1 && !gEntryKeyWake);
}
"""
        )
        self.compile_and_run(source)

    def compile_and_run(self, source):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "lpm_wake.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-UNDEBUG", str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
