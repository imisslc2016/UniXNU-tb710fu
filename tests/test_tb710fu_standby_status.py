"""Replay standby timing and display recovery with simulated board I/O."""
from pathlib import Path
import os
import runpy
import shlex
import subprocess
import tempfile
import unittest

BOARD = Path(__file__).resolve().parents[1] / "package/Tb710fuInput"


def part(name, start, end):
    body = (BOARD / name).read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:body.index(end, pos)]


class StandbyStatus(unittest.TestCase):
    def test_distributor_sleep_mask_excludes_ppis_and_lpis(self):
        builder = BOARD.parents[1] / "scripts/build-tb710fu-armcpu.py"
        header = runpy.run_path(str(builder))["ARM_GIC_LPI_HEADER"]
        self.compile_and_run(header.removeprefix("#pragma once") + r"""
static_assert(armGicIrqClass(513) == ArmGicIrqClass::legacy);
static_assert(!armGicSleepSpi(27, 32) && !armGicSleepSpi(31, 32));
static_assert(armGicSleepSpi(32, 2) && armGicSleepSpi(240, 8));
static_assert(!armGicSleepSpi(513, 16) && armGicSleepSpi(513, 17));
static_assert(armGicSleepSpi(1019, 32) && !armGicSleepSpi(1020, 32));
static_assert(!armGicSleepSpi(1023, 32) && !armGicSleepSpi(8192, 32));
static_assert(!armGicSleepSpi(0xffffff, 32));
int main() {}
""")

    def test_inline_psci_retry_and_standby_poll(self):
        builder = BOARD.parents[1] / "scripts/build-tb710fu-armcpu.py"
        recovery = runpy.run_path(str(builder))["SLEEP_INLINE_RECOVERY"]
        self.compile_and_run(r"""
#include <stdint.h>
#include <assert.h>
constexpr uint64_t ARMCPU_SLEEP_NEVER = UINT64_MAX, tickTicks = 200;
static uint64_t timeNow, nextTimer, wakeAt, tickAt, firstEmpty;
static unsigned emptyInlines, writes;
static bool tickSuspended;
static uint32_t deepState;
static uint64_t counter() { return timeNow; }
static void sleepArmTimer(uint64_t at) { nextTimer = at; ++writes; }
static uint64_t armcpu_sleep_next(uint64_t a, uint64_t b) { return a < b ? a : b; }
static bool dispatch(uint32_t intid, uint64_t at) {
    timeNow = at;
    do {
""" + recovery + r"""
        return true;
    } while (false);
    return false;
}
int main() {
    // A shallow wait owns its existing timer.
    assert(!dispatch(1023, 0) && !writes);
    tickSuspended = true;
    wakeAt = tickAt = ARMCPU_SLEEP_NEVER;
    // PSCI error plus no IRQ: resume polling at the next 5 Hz interval.
    assert(!dispatch(1023, 5) && tickAt == 205 && nextTimer == 205 && writes == 1);
    assert(dispatch(513, 20) && writes == 1);
    // A real wake and an earlier deadline both survive the handoff to WFI.
    tickAt = ARMCPU_SLEEP_NEVER;
    wakeAt = 150;
    assert(dispatch(27, 50) && tickAt == 250 && nextTimer == 150 && writes == 2);
    deepState = 1;
    tickAt = wakeAt = ARMCPU_SLEEP_NEVER;
    for (unsigned i = 1; i <= 10; ++i) {
        assert(!dispatch(1023, i * tickTicks) && deepState == 1 && writes == 2);
    }
    const uint32_t interrupts[] = {513, 8192};
    for (uint32_t id : interrupts) {
        assert(dispatch(id, 2001) && !emptyInlines);
        for (unsigned i = 0; i < 7; ++i) assert(!dispatch(1023, 2001));
        assert(deepState == 1 && writes == 2);
    }
    assert(!dispatch(1020, 2002) && !deepState && writes == 3);
    assert(tickAt == 2202 && nextTimer == tickAt);
    assert(!dispatch(1023, 2003) && writes == 3);
}
""")

    def test_panel_time_and_invalid_samples(self):
        source = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

static uint64_t ticks;
static bool busy, locked, panelOff, gBlEnabled;
static int gBlLastResult, gNoSleepEnabled, gStandbyFail;
static uint32_t gBlPowerGen, gKeepChanges, tb710fu_wake_ready;
static uint32_t gStandbyRequests, gStandbyWill, gStandbyCancelled, gStandbyRestored, gStandbyPowered;
static struct { uint32_t entries, phase, last_reason; } armcpu_sleep_stats;
struct IOLock {} lock;
static IOLock *ensure_bl_lock() { return &lock; }
static bool IOLockTryLock(IOLock *) { assert(!locked); locked = !busy; return locked; }
static void IOLockUnlock(IOLock *) { assert(locked); locked = false; }
static uint64_t mach_absolute_time() { return ticks; }
static bool tb710fu_backlight_is_off() { assert(locked); return panelOff; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = 500000 * t; }
"""
        source += part("Tb710fuBacklightPm.cpp", "static uint64_t gBlDarkStart",
                       'static bool changeBacklightPower(')
        source += part("Tb710fuInputProbe.cpp", 'extern "C" int tb710fu_no_sleep_get(void)\n{',
                       'extern "C" bool tb710fu_touch_has_fw(void)')
        source += r"""
int main() {
    char text[448];
    auto read = [&]() { auto n = tb710fu_standby_status(text, sizeof(text)); assert(!locked); return n; };
    assert(!read());
    gBlEnabled = true;
    busy = true;
    assert(!read());
    busy = false;
    ticks = 100;
    assert(read());
    assert(strstr(text, "v=1 off=0 edges=0 awake_ms=50 dark_ms=0 "));
    accountPanelEdge(false); panelOff = true;
    ticks = 150;
    assert(read() && strstr(text, "off=1 edges=1 awake_ms=75 dark_ms=25 "));
    assert(read() && strstr(text, "dark_ms=25 "));
    ticks = 99;
    assert(!read());
    ticks = 160;
    accountPanelEdge(true); panelOff = false;
    ticks = 220;
    gBlLastResult = -1;
    assert(!read());
    gBlLastResult = 0;
    ++gBlFailures;
    tb710fu_no_sleep_set(1);
    tb710fu_no_sleep_set(2);
    assert(!tb710fu_standby_status(nullptr, sizeof(text)));
    assert(!tb710fu_standby_status(text, 12));
    assert(read() && strstr(text, "dark_ms=30 failures=1 keep=1 keep_changes=1 "));
    accountPanelEdge(false); panelOff = true;
    ticks = 242;
    tb710fu_no_sleep_set(0);
    armcpu_sleep_stats.entries = 3;
    gStandbyRestored = 2;
    assert(read() && strstr(text, "off=1 edges=3 awake_ms=121 dark_ms=41 failures=1 keep=0 keep_changes=2 "));
    assert(strstr(text, "entries=3 restores=2 powered=0 "));
    const auto length = read();
    assert(length == strlen(text));
}
"""
        self.compile_and_run(source)

    def test_display_ack_and_scanout_both_required(self):
        source = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../GopPanelPower.h"
using IOLock = int;
IOLock lockWord;
bool held, quiet, withFirmware, canStart, canAck, idle, failStop, failOff;
bool dpActive;
bool tb710fu_dp_dpu_is_active() { return dpActive; }
unsigned stops, starts, acks, pauses;
uint32_t gSleepScanoutStoppedMask;
char gSleepScanoutReport[160], gSleepSuspendReport[192];
Tb710fuPanelPower gPanelPower{};
IOLock *tb710fuPanelLock() { return &lockWord; }
void IOLockLock(IOLock *) { assert(!held); held = true; }
void IOLockUnlock(IOLock *) { assert(held); held = false; }
void tb710fu_vblank_switch_quiet(bool on) { assert(held && on != quiet); quiet = on; }
bool (*tb710fu_touch_has_fw)() = [] { return withFirmware; };
void IOSleep(unsigned ms) { assert(ms == 2 && held); ++pauses; }
unsigned dsiSendShortDcsPair(uint8_t cmd) {
    assert(held && quiet);
    if (cmd == 0x28) return failOff ? 5 : 1;
    assert(cmd == 0x29);
    ++acks;
    return canAck ? 1 : 5;
}
bool sleepToggleScanout(bool stop) {
    assert(held && quiet);
    if (stop) {
        assert(!gSleepScanoutStoppedMask);
        ++stops;
        if (failStop || idle) return idle;
        gSleepScanoutStoppedMask = 3;
        return true;
    }
    ++starts;
    assert(gSleepScanoutStoppedMask == 3);
    if (canStart) gSleepScanoutStoppedMask = 0;
    return canStart;
}
"""
        source += part("../GopDisplaySupport.cpp", "static unsigned dsiSendShortDcsRetry(",
                       'extern "C" bool tb710fu_touch_has_fw(')
        suspend = part("../GopDisplaySupport.cpp", 'extern "C" void tb710fu_gop_sleep_suspend(',
                       '/* Lenovo TB710FU NT36532 HFP-DFPS')
        # An external display may still own the panel after the release request.
        # Exercise that path only when the driver has the panel loan interface.
        if "tb710fu_dp_exit_exclusive();" in suspend:
            source += r"""
#define TEST_DP_LOAN 1
bool gLentToDp;
unsigned releases;
void tb710fu_dp_exit_exclusive() {
    assert(!held);
    ++releases;
}
"""
        source += suspend
        source += r"""
int main() {
    bool ready = false;
    tb710fu_gop_sleep_suspend(); // no firmware, no DCS/INTF stop
    assert(!tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_sleep_resume() && !stops && !acks);
    assert(!tb710fu_gop_scanout_stops());
    withFirmware = true;
#ifdef TEST_DP_LOAN
    gLentToDp = true;
    const auto previous = releases;
    tb710fu_gop_sleep_suspend();
    assert(releases == previous + 1 && !held && !quiet && !stops);
    assert(!tb710fu_gop_sleep_ready());
    assert(!tb710fu_gop_scanout_stops());
    gLentToDp = false;
#endif
    tb710fu_gop_sleep_suspend();
    tb710fu_gop_sleep_suspend();
    assert(tb710fu_gop_sleep_ready());
    dpActive = true; // Independent scanout, including a failed DP stop.
    assert(!tb710fu_gop_sleep_ready());
    dpActive = false;
    assert(tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_scanout_stops() == 1);
    assert(!tb710fu_gop_retry_on_power(&ready) && quiet);
    canAck = true;
    assert(!tb710fu_gop_sleep_resume() && !quiet && starts == 2 && acks == 1);
    assert(!tb710fu_gop_sleep_ready());
    tb710fu_gop_sleep_suspend(); // preserve unresolved timing engines
    assert(stops == 1 && quiet);
    canStart = true;
    canAck = false;
    assert(!tb710fu_gop_sleep_resume() && !quiet && starts == 3 && acks == 4 && pauses == 2);
    assert(tb710fu_gop_retry_on_power(&ready) && !ready && !held && acks == 7);
    canAck = true;
    assert(tb710fu_gop_retry_on_power(&ready) && ready && acks == 8);
    assert(!tb710fu_gop_retry_on_power(&ready) && !quiet && !held && starts == 3);
    assert(tb710fu_gop_sleep_resume() && acks == 8); // second resume source
    assert(tb710fu_gop_scanout_stops() == 1);
    idle = true;
    tb710fu_gop_sleep_suspend();
    assert(tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_sleep_resume() && tb710fu_gop_scanout_stops() == 1);
    idle = false;
    failStop = true;
    tb710fu_gop_sleep_suspend();
    assert(!tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_sleep_resume() && tb710fu_gop_scanout_stops() == 1);
    failStop = false;
    tb710fu_gop_sleep_suspend();
    assert(tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_sleep_resume() && tb710fu_gop_scanout_stops() == 2);
    assert(!tb710fu_gop_sleep_ready());
    failOff = true;
    tb710fu_gop_sleep_suspend();
    assert(!tb710fu_gop_sleep_ready());
    assert(tb710fu_gop_sleep_resume() && tb710fu_gop_scanout_stops() == 3);
}
"""
        self.compile_and_run(source)

    def test_panel_loan_respects_sleep_and_pending_wake(self):
        source = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../GopPanelPower.h"
using IOLock = int;
IOLock lockWord;
bool held, stopOk, startOk;
unsigned stops, starts, offCalls, onCalls, pauses, onAck;
uint32_t gSleepScanoutStoppedMask, ctlRegs[4];
Tb710fuPanelPower gPanelPower{};
enum { kCtlFlushStatus = 0 };
constexpr unsigned kIntfBlockBase[2] = {1, 2};
IOLock *tb710fuPanelLock() { return &lockWord; }
bool IOLockTryLock(IOLock *) { assert(!held); held = true; return true; }
void IOLockLock(IOLock *) { assert(!held); held = true; }
void IOLockUnlock(IOLock *) { assert(held); held = false; }
void IODelay(unsigned) { assert(held); }
void IOSleep(unsigned ms) { assert(ms == 2 && held); ++pauses; }
volatile uint32_t *scanoutCtl() { return ctlRegs; }
uint32_t scanoutWord(volatile uint32_t *ctl, unsigned off) { return ctl[off]; }
unsigned dsiSendShortDcsPair(uint8_t cmd) {
    assert(held);
    if (cmd == 0x28u) { ++offCalls; return 1; }
    assert(cmd == 0x29u);
    ++onCalls;
    return onAck;
}
bool sleepToggleScanout(bool stop) {
    assert(held);
    if (stop) {
        ++stops;
        if (!stopOk) return false;
        gSleepScanoutStoppedMask = 3;
        return true;
    }
    ++starts;
    if (startOk) gSleepScanoutStoppedMask = 0;
    return startOk;
}
"""
        source += part("../GopDisplaySupport.cpp", "static unsigned dsiSendShortDcsRetry(",
                       "// An acknowledged DCS command")
        source += part("../GopDisplaySupport.cpp", "static volatile uint32_t gPanelSwitchInFlight;",
                       'extern "C" void tb710fu_gop_sleep_suspend(')
        source += r"""
int main() {
    ctlRegs[1] = ctlRegs[2] = 1;
    onAck = 1;
    stopOk = startOk = true;
    // Blocked while sleeping or pending wake retry.
    gPanelPower = {true, false};
    assert(!tb710fu_gop_lend_panel(true) && !gLentToDp && !gPanelSwitchInFlight && !held);
    gPanelPower = {false, true};
    assert(!tb710fu_gop_lend_panel(true) && !gLentToDp && !gPanelSwitchInFlight && !held);
    assert(!offCalls && !onCalls && !stops && !starts);
    // Successful loan and return.
    gPanelPower = {};
    assert(tb710fu_gop_lend_panel(true) && gLentToDp && gPanelSwitchInFlight && !held);
    assert(!tb710fu_panel_flip_enter());
    assert(!tb710fu_gop_lend_panel(true) && gLentToDp);
    assert(tb710fu_gop_lend_panel(false) && !gLentToDp && !gPanelSwitchInFlight && !gPanelPower.pendingOn);
    assert(tb710fu_panel_flip_enter());
    tb710fu_panel_flip_leave();
    // Failed acquire rollback that blocks further loans pending wake retry.
    stopOk = false;
    onAck = 5;
    assert(!tb710fu_gop_lend_panel(true) && !gLentToDp && !gPanelSwitchInFlight && !held);
    assert(gPanelPower.needsWakeRetry() && pauses == 2);
    const auto prevOff = offCalls, prevOn = onCalls;
    assert(!tb710fu_gop_lend_panel(true) && offCalls == prevOff && onCalls == prevOn);
    // Failed return that blocks further loans pending wake retry.
    gPanelPower = {};
    assert(!gSleepScanoutStoppedMask);
    stopOk = true;
    startOk = false;
    onAck = 1;
    assert(tb710fu_gop_lend_panel(true) && gLentToDp && gPanelSwitchInFlight);
    assert(!tb710fu_gop_lend_panel(false) && !gLentToDp && !gPanelSwitchInFlight && !held);
    assert(gPanelPower.needsWakeRetry() && gSleepScanoutStoppedMask == 3);
    assert(!tb710fu_gop_lend_panel(true) && !gLentToDp && !gPanelSwitchInFlight);
}
"""
        self.compile_and_run(source)

    def test_power_notices_with_and_without_a_board_restore(self):
        source = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include "Tb710fuStandby.h"
using IOLock = int;
IOLock lockWord;
IOLock fwGate, *gTouchFwLock = &fwGate;
unsigned drains;
bool locked, fail, gBlProbed = true, gBlEnabled = true, gAutoJumpNext;
bool closed, panelReady = true, scanout = true;
uint32_t gBlPowerGen, gBlPanelOff, native_legacy_panel_off, gBlSleeps, gBlWakes;
uint32_t gBlNativeOwnsOff, gBlNativeSuppressedLogged, gBlNativeZero;
int gBlLastResult;
enum { kOpPowerOn, kOpPowerOff, kOpProbe };
IOLock *ensure_bl_lock() { return &lockWord; }
void IOLockLock(IOLock *lock) {
    assert(!locked);
    if (lock == gTouchFwLock) ++drains;
    locked = true;
}
void IOLockUnlock(IOLock *) { assert(locked); locked = false; }
void unlockDisplayTransition(IOLock *lock) { IOLockUnlock(lock); }
bool allowIdleBlankLocked(bool, uint64_t, int) { assert(false); return false; }
void startIdleBlankLocked(uint64_t, int) { assert(false); }
void endIdleBlank() { assert(locked); }
struct { bool transferable; } gIdleBlank;
bool adoptIdleBlankLocked(uint32_t *) { assert(locked); return false; }
int darkenIdlePanelLocked() { assert(false); return -1; }
int run_backlight_op(int op, unsigned) {
    assert(locked && (op != kOpPowerOn || scanout));
    return fail ? -1 : 0;
}
void PE_parse_boot_argn(const char *, int *, unsigned) { assert(false); }
#define BL_LOG(...) ((void)0)
uint64_t nowTicks = 5;
unsigned interactionStarts = 0;
unsigned panelDarkNotifications = 0;
unsigned panelLitNotifications = 0;
uint64_t lastInteractionTick = 0;
uint64_t lastPanelNotifyTick = 0;
bool hidDuringSuspend = false;
uint64_t mach_absolute_time() { return nowTicks; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = 500000 * t; }
void tb710fu_interaction_started(uint64_t at) {
    assert(!locked);
    ++interactionStarts;
    lastInteractionTick = at;
}
void notifyPanelChange() {
    assert(!locked);
    if (gBlPanelOff) ++panelDarkNotifications;
    else ++panelLitNotifications;
    lastPanelNotifyTick = nowTicks;
}
uint64_t tb710fu_pen_sleep_token() { return 0; }
void tb710fu_pen_sleep_relit(uint64_t) { assert(!locked); }

using IOReturn = int;
using natural_t = unsigned;
using vm_size_t = unsigned;
enum { kIOReturnSuccess, kIOMessageSystemWillSleep, kIOMessageSystemWillNotSleep,
       kIOMessageSystemWillPowerOn, kIOMessageSystemHasPoweredOn, ArmcpuWakeSource };
struct IOService {
    static IOService *getPMRootDomain() { static IOService root; return &root; }
    unsigned claims = 0, active = 0;
    const char *why = "";
    void claimSystemWakeEvent(IOService *, unsigned, const char *s) { ++claims; why = s; }
    void requestUserActive(void *, const char *) { ++active; }
};
uint32_t gStandbyWill, gStandbyRestored, gStandbyCancelled, gStandbyPowered;
uint32_t gWakeByPower, gWakeByCover, gPogoPadEpoch, gPogoLedResyncPending;
uint32_t pogoKicks;
void pogo_idle_wake() { ++pogoKicks; }
uint32_t gCdcKeepInSleep, reports;
uint32_t gKeyResume, timerReleases, gKeyPowerPresses, gKeyWakes, gNoSleepEnabled, tb710fu_wake_ready = 1;
enum { TB710FU_KEY_SAMPLE_POWER = 1 };
struct { unsigned pending; } gSleepDrain;
struct { unsigned last_reason; } armcpu_sleep_stats;
Tb710fuWakeCycle gWakeCycle{};
Tb710fuEntryKey gEntryKey{};
Tb710fuTouchResume gTouchResume{};
unsigned gTouchCancelResume, touchWakes;
using event_t = void *;
void thread_wakeup(event_t e) { assert(e == &gTouchResume && scanout); ++touchWakes; }
bool gTorchBoardRestored;
int (*tb710fu_lpm_exit_masked)();
void *gKeysDevice;
bool standbyCoverClosed() { return closed; }
extern "C" uint64_t tb710fu_touch_last_mach(void);
static inline void note_hid_interaction(void);
void (*tb710fu_gop_sleep_suspend)() = [] {
    assert(!locked && drains == gStandbyWill && gTouchResume.parked(gTouchResume.ticket()));
    assert(!tb710fu_touch_last_mach());
    scanout = false;
    if (hidDuringSuspend) {
        hidDuringSuspend = false;
        nowTicks += 2;
        note_hid_interaction();
    }
};
bool (*tb710fu_gop_sleep_resume)() = [] { return scanout = panelReady; };
bool (*tb710fu_gop_retry_on_power)(bool *) = [](bool *ready) {
    if (scanout) return false;
    *ready = scanout = panelReady;
    return true;
};
void (*tb710fu_cdc_sleep_suspend)(), (*tb710fu_cdc_sleep_resume)();
void (*tb710fu_a750_sleep_prepare)(), (*tb710fu_a750_sleep_resume)();
void (*tb710fu_audio_sleep_suspend)(), (*tb710fu_audio_sleep_resume)();
void (*tb710fu_cpu_sleep_prepare)(), (*tb710fu_cpu_sleep_resume)(), (*tb710fu_lpm_before_sleep)();
void (*tb710fu_lpm_after_wake)() = [] { ++timerReleases; };
unsigned (*tb710fu_cdc_usb_session)();
void kbd_set_sleeping(bool) {}
void torchPark(bool) {}
void torchResume() {}
void tb710fu_pen_pairing_set(int) {}
void tb710fu_pen_dock_suspend(int) {}
struct Tb710fuPenSleep { enum End { Waking, Cancelled }; };
void beginPenSleep() {}
void endPenSleep(Tb710fuPenSleep::End) {}
void sleepDrainBegin() { gSleepDrain.pending = 1; }
void reportStandbyResume(bool, bool) { ++reports; gSleepDrain.pending = 0; }
#define TB710FU_LOG(...) ((void)0)
"""
        source += part("Tb710fuBacklightPm.cpp", "static uint64_t gBlDarkStart",
                       'extern "C" int tb710fu_backlight_snapshot(')
        source += part("Tb710fuBacklightPm.cpp", "static bool changeBacklightPower(",
                       'extern "C" int tb710fu_backlight_set_level(')
        source += part("Tb710fuInputProbe.cpp", "static volatile uint64_t gTouchLastMach = 0;",
                       "// The touch worker is the only writer")
        source += part("Tb710fuInputProbe.cpp", "void restoreStandby()\n{", "volatile int32_t gCdcKeepInSleep")
        source += part("Tb710fuInputProbe.cpp", "static void resumeTouchAfterPanel(", "int32_t gStandbyFail")
        source += r"""
int main() {
    auto *root = IOService::getPMRootDomain();
    auto send = [](unsigned m) { assert(standbyNotice(nullptr, nullptr, m, nullptr, nullptr, 0) == 0); };
    auto begin = [&] { send(kIOMessageSystemWillSleep); };
    auto abort = [&] { send(kIOMessageSystemWillNotSleep); };
    auto finish = [&] {
        send(kIOMessageSystemWillPowerOn);
        send(kIOMessageSystemHasPoweredOn);
    };
    uint64_t pwrSleepDeadlineNs = 1, sysSleepDeadlineNs = 1, pwrDownNs = 1, holdUntilNs = 1;
    uint64_t wakePromoteRetryNs = 1, now = 0;
    const char *wakePromoteReason = "HallCover";
    bool pwrSwallowed = false;
    uint32_t lastSleepNotice = 0, prevStable = 1;
    auto sample = [&](uint32_t rising, uint32_t falling) {
        now += 50000000u;
"""
        source += part("Tb710fuInputProbe.cpp", "const uint32_t notice = __atomic_load_n(&gStandbyWill",
                       "if (__atomic_exchange_n(&gKeyResume")
        source += part("Tb710fuInputProbe.cpp", "if (rising & TB710FU_KEY_SAMPLE_POWER)",
                       "uint8_t hidSample = cur;")
        source += r"""
        prevStable = rising;
    };
    begin();
    sample(0, 1); // release of the key that initiated sleep
    assert(!pwrSleepDeadlineNs && !sysSleepDeadlineNs && !holdUntilNs);
    assert(!wakePromoteRetryNs && !wakePromoteReason);
    restoreStandby();
    assert(drains == 1 && pogoKicks == 1); // masked restore must never wake workers
    assert(!touchWakes && gTouchResume.parked(gTouchResume.ticket()));
    gWakeByPower = 1;
    armcpu_sleep_stats.last_reason = ArmcpuWakeSource;
    finish();
    assert(pogoKicks == 2);
    assert(touchWakes == 1 && !gTouchCancelResume && gTouchResume.consume(gTouchResume.ticket()));
    assert(root->claims == 1 && root->active == 1 && reports == 1 && !tb710fu_backlight_is_off());
    assert(!strcmp(root->why, "TB710FU power key"));
    begin(); begin();
    assert(!gKeyResume && timerReleases == 1);
    assert(gWakeCycle.ownsOff && tb710fu_backlight_is_off());
    finish(); // stale PON and ArmCpu wake reason, no second board restore
    assert(touchWakes == 2 && gTouchCancelResume == 1 && gTouchResume.consume(gTouchResume.ticket()));
    assert(!tb710fu_backlight_is_off() && !gSleepDrain.pending);
    assert(root->claims == 1 && root->active == 1 && reports == 1);
    assert(tb710fu_backlight_power(false));
    finish(); // duplicate message
    assert(tb710fu_backlight_is_off() && touchWakes == 2);
    const unsigned beforeAbort = pogoKicks;
    begin(); abort();
    assert(pogoKicks == beforeAbort + 2);
    assert(tb710fu_backlight_is_off()); // already off on entry
    assert(touchWakes == 3 && gTouchCancelResume == 2);
    begin();
    sample(1, 0);
    assert(pwrSwallowed && tb710fu_backlight_is_off());
    begin();
    abort();
    assert(!tb710fu_backlight_is_off() && !gEntryKey.press());
    sample(0, 1);
    assert(!pwrSleepDeadlineNs);
    begin();
    scanout = true;
    assert(tb710fu_backlight_power(true) && tb710fu_backlight_power(false));
    abort();
    assert(tb710fu_backlight_is_off()); // a newer owner blanked the panel
    assert(tb710fu_backlight_power(true));
    begin();
    closed = true;
    abort();
    assert(tb710fu_backlight_is_off());
    closed = false;
    assert(tb710fu_backlight_power(true));
    const auto failedDark = panelDarkNotifications;
    const auto failedLit = panelLitNotifications;
    const auto failedStarts = interactionStarts;
    fail = true;
    begin();
    assert(!gWakeCycle.ownsOff && !tb710fu_backlight_is_off());
    abort();
    assert(panelDarkNotifications == failedDark && panelLitNotifications == failedLit &&
           interactionStarts == failedStarts);
    fail = false;
    begin();
    abort();
    assert(!tb710fu_backlight_is_off());
    begin();
    panelReady = false;
    finish();
    const auto beforeRetry = touchWakes;
    assert(tb710fu_backlight_is_off() && !locked && !gWakeCycle.pending);
    sample(1, 0);
    sample(0, 1);
    assert(tb710fu_backlight_is_off() && !pwrSleepDeadlineNs);
    assert(touchWakes == beforeRetry && gTouchResume.parked(gTouchResume.ticket()));
    panelReady = true;
    sample(1, 0);
    sample(0, 1);
    assert(!tb710fu_backlight_is_off() && !pwrSleepDeadlineNs);
    assert(touchWakes == beforeRetry + 1 && gTouchResume.consume(gTouchResume.ticket()));
    sample(1, 0);
    sample(0, 1);
    assert(pwrSleepDeadlineNs > now); // ordinary short press after a successful retry
    assert(touchWakes == beforeRetry + 1);
    const auto timersBeforeCancel = timerReleases;
    assert(!gKeyResume);
    nowTicks = 1000;
    note_hid_interaction();
    assert(tb710fu_touch_last_mach() == 1000);
    auto startsBefore = interactionStarts;
    auto litBefore = panelLitNotifications;
    auto darkBefore = panelDarkNotifications;
    // Sleep cancel preserves a fresh edge recorded after the drain.
    nowTicks = 1001;
    begin();
    assert(!tb710fu_touch_last_mach());
    assert(panelDarkNotifications == darkBefore + 1 && panelLitNotifications == litBefore);
    // A delayed writer must not refill an invalidated slot with an old hint.
    (void)record_touch_last_mach(1000);
    assert(!tb710fu_touch_last_mach());
    nowTicks = 1002;
    note_hid_interaction();
    assert(interactionStarts == startsBefore + 1 && lastInteractionTick == 1002);
    abort();
    // Relighting the panel sends a policy notification without duplicating the HID wake.
    assert(interactionStarts == startsBefore + 1 && lastInteractionTick == 1002);
    assert(panelLitNotifications == litBefore + 1 && panelDarkNotifications == darkBefore + 1);
    assert(lastPanelNotifyTick == 1002);
    startsBefore = interactionStarts;
    assert(tb710fu_touch_last_mach() == 1002);
    nowTicks = 1102; // 50 ms later (< 120 ms debounce window)
    note_hid_interaction();
    assert(tb710fu_touch_last_mach() == 1102);
    assert(interactionStarts == startsBefore);
    // Older writer or stale revoke cannot replace/erase a strictly newer hint.
    assert(record_touch_last_mach(1000) == 1102 && tb710fu_touch_last_mach() == 1102);
    (void)record_touch_last_mach(1005, true);
    assert(tb710fu_touch_last_mach() == 1102);
    // Fresh wake edge during suspend (before scanout finishes) survives finish().
    nowTicks = 1400;
    hidDuringSuspend = true;
    begin();
    assert(tb710fu_touch_last_mach() == 1402);
    assert(interactionStarts == startsBefore + 1 && lastInteractionTick == 1402);
    finish();
    assert(tb710fu_touch_last_mach() == 1402);
    // Same-tick wake edge (0 advance in sleep) still triggers after revoke.
    startsBefore = interactionStarts;
    nowTicks = 1800;
    begin();
    assert(!tb710fu_touch_last_mach());
    note_hid_interaction();
    assert(tb710fu_touch_last_mach() == 1800);
    assert(interactionStarts == startsBefore + 1 && lastInteractionTick == 1800);
    abort();
    assert(tb710fu_touch_last_mach() == 1800);
    assert(timerReleases == timersBeforeCancel);
    // Real board restore: first wake edge (+2 ticks = 1 ms) triggers, second within 120 ms debounces.
    nowTicks = 2200;
    begin();
    assert(!tb710fu_touch_last_mach());
    restoreStandby();
    assert(!tb710fu_touch_last_mach());
    startsBefore = interactionStarts;
    nowTicks = 2202;
    note_hid_interaction();
    assert(tb710fu_touch_last_mach() == 2202);
    assert(interactionStarts == startsBefore + 1 && lastInteractionTick == 2202);
    nowTicks = 2302; // 50 ms later (< 120 ms)
    note_hid_interaction();
    assert(tb710fu_touch_last_mach() == 2302);
    assert(interactionStarts == startsBefore + 1);
    // Fresh wake edge before PM completion survives finish().
    finish();
    assert(tb710fu_touch_last_mach() == 2302);
    assert(timerReleases == timersBeforeCancel);
    // Failed relight sends neither a HID interaction nor a panel notification.
    startsBefore = interactionStarts;
    litBefore = panelLitNotifications;
    darkBefore = panelDarkNotifications;
    nowTicks = 2303;
    begin();
    assert(tb710fu_backlight_is_off());
    assert(panelDarkNotifications == darkBefore + 1 && panelLitNotifications == litBefore);
    fail = true;
    abort();
    assert(tb710fu_backlight_is_off());
    assert(interactionStarts == startsBefore);
    assert(panelLitNotifications == litBefore && panelDarkNotifications == darkBefore + 1);
    fail = false;
    assert(tb710fu_backlight_power(true));
    assert(interactionStarts == startsBefore);
    assert(panelLitNotifications == litBefore + 1 && panelDarkNotifications == darkBefore + 1);
    assert(lastPanelNotifyTick == 2303);
    // restoreStandby propagates key into gWakeByPower only on confirmed return 1,
    // preserving already-set power and weak-import fallback.
    static int lpmExitReason = 0;
    static unsigned lpmExitCalls = 0;
    auto mockExit = []() -> int { ++lpmExitCalls; return lpmExitReason; };
    auto checkRestore = [&](int (*fn)(), uint32_t initialPower, uint32_t expectedPower) {
        tb710fu_lpm_exit_masked = fn;
        gWakeByPower = initialPower;
        restoreStandby();
        assert(gWakeByPower == expectedPower);
    };
    checkRestore(nullptr, 0u, 0u);
    checkRestore(nullptr, 1u, 1u);
    for (int why = 0; why <= 2; ++why) {
        lpmExitReason = why;
        checkRestore(mockExit, 0u, why == 1 ? 1u : 0u);
        checkRestore(mockExit, 1u, 1u);
    }
    assert(lpmExitCalls == 6u);
    // Reset-vector powerdown wake without checkStandbyPower: restoreStandby recovers
    // power wake so WillPowerOn claims power key and HasPoweredOn lights the panel.
    begin();
    gWakeByPower = 0u;
    armcpu_sleep_stats.last_reason = 0u;
    lpmExitReason = 1;
    tb710fu_lpm_exit_masked = mockExit;
    const auto claimsBefore = root->claims;
    const auto activeBefore = root->active;
    restoreStandby();
    assert(gWakeByPower == 1u);
    finish();
    assert(root->claims == claimsBefore + 1u && !strcmp(root->why, "TB710FU power key"));
    assert(root->active == activeBefore + 1u && !tb710fu_backlight_is_off());
    // Alarm restore (return 2) leaves gWakeByPower=0 and does not claim power key.
    begin();
    gWakeByPower = 0u;
    armcpu_sleep_stats.last_reason = 0u;
    lpmExitReason = 2;
    restoreStandby();
    assert(gWakeByPower == 0u);
    finish();
    assert(root->claims == claimsBefore + 2u && !strcmp(root->why, "TB710FU standby wake"));
    assert(root->active == activeBefore + 1u);
}
"""
        self.compile_and_run(source)

    def test_touch_check_reuses_resume_and_rejects_a_stale_settle(self):
        source = r"""
#include <cassert>
#include <cstring>
#include "Tb710fuStandby.h"
#include "Tb710fuNvt.h"
Tb710fuTouchResume gTouchResume{};
bool gStop, dark, darkAtSettle, parkAtRead, parkAtPrefix;
struct Chip { unsigned event_buf; } gChip{TB710FU_NVT_EVENT_BUF};
unsigned reads, reloads, goodBuffer, stops, handledStops;
bool fwBlocked, gTouchFwLock = true, gTouchFw, gTouchFwBytes;
struct TouchBusGuard { TouchBusGuard() {} ~TouchBusGuard() {} };
struct { unsigned stops, info, prefix; } gTouchWake;
uint32_t (*tb710fu_gop_scanout_stops)() = [] { return stops; };
bool tb710fu_backlight_is_off() { return dark; }
void IOSleep(unsigned ms) { assert(ms == 35); dark = darkAtSettle; }
int tb710fu_nvt_read_fw_info(Chip *, unsigned buf, tb710fu_nvt_fw_info *) {
    ++reads;
    if (parkAtRead) gTouchResume.park(false);
    return goodBuffer == buf ? TB710FU_NVT_OK : -1;
}
int tb710fu_nvt_read(Chip *, unsigned, uint8_t *, size_t) {
    if (parkAtPrefix) gTouchResume.park(false);
    return TB710FU_NVT_OK;
}
tb710fu_nvt_prefix tb710fu_nvt_prefix_kind(const uint8_t *, size_t) { return TB710FU_NVT_ZERO; }
"""
        source += part("Tb710fuInputProbe.cpp", "enum class TouchRepair", "// Only the touch worker issues SPI")
        source += r"""
TouchRepair lastCause;
bool recoverTouchController(uint32_t ticket, TouchRepair cause) {
    if (!touchCycleLit(ticket) || !gTouchResume.consume(ticket)) return false;
    ++reloads;
    lastCause = cause;
    return true;
}
bool run() {
    const auto touchTicket = gTouchResume.ticket();
    do {
        if (gTouchResume.phase(touchTicket) == Tb710fuTouchResume::Pending) {
"""
        source += part("Tb710fuInputProbe.cpp", "// Allow NT36532 TDDI clocks", "        if (fwBlocked) {\n            // Partial SRAM")
        source += r"""
        return true;
    } while (false);
    return false;
}
int main() {
    gTouchResume.park(false);
    assert(gTouchResume.ready(gTouchResume.ticket()));
    darkAtSettle = true;
    assert(!run() && !reads);
    darkAtSettle = false;
    goodBuffer = TB710FU_NVT_EVENT_BUF_E;
    assert(run() && reads == 2 && !reloads && gChip.event_buf == goodBuffer);
    assert(run() && reads == 2);
    gTouchResume.park(true);
    assert(gTouchResume.ready(gTouchResume.ticket()));
    goodBuffer = 0;
    parkAtRead = true;
    assert(!run() && reads == 3 && !reloads && gTouchResume.parked(gTouchResume.ticket()));
    parkAtRead = false;
    assert(gTouchResume.ready(gTouchResume.ticket()));
    assert(!run() && reloads == 1 && lastCause == TouchRepair::MissingInfo);
    assert(run() && reloads == 1);
    goodBuffer = gChip.event_buf;
    gTouchFw = gTouchFwBytes = true;
    gTouchResume.park(true);
    assert(gTouchResume.ready(gTouchResume.ticket()));
    ++stops;
    parkAtPrefix = true;
    assert(!run() && reloads == 1 && !handledStops);
    parkAtPrefix = false;
    assert(gTouchResume.ready(gTouchResume.ticket()));
    assert(!run() && reloads == 2 && lastCause == TouchRepair::AfterScanout);
    assert(gTouchWake.stops == 1 && gTouchWake.info == 1 && gTouchWake.prefix == TB710FU_NVT_ZERO);
    assert(run() && reloads == 2);
    gTouchResume.park(false);
    assert(gTouchResume.ready(gTouchResume.ticket()));
    assert(run() && reloads == 2); // no further stop
    gTouchFw = gTouchFwBytes = false;
    ++stops;
    gTouchResume.park(true);
    assert(gTouchResume.ready(gTouchResume.ticket()));
    assert(run() && reloads == 2); // healthy controller without an image
}
"""
        self.compile_and_run(source)

    def compile_and_run(self, source):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "standby.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-I", str(BOARD), str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
