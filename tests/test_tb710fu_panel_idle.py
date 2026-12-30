"""Exercise physical panel edges, pen release and the three worker waits."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


PACKAGE = Path(__file__).resolve().parents[1] / "package"


def extract(source, start, end):
    index = source.index(start)
    return source[index:source.index(end, index)]


class PanelEdges(unittest.TestCase):
    def test_edges_before_during_and_after_registration(self):
        bl = (PACKAGE / "Tb710fuInput/Tb710fuBacklightPm.cpp").read_text()
        touch = (PACKAGE / "Tb710fuInput/Tb710fuInputProbe.cpp").read_text()
        ssc = (PACKAGE / "Tb710fuSensors/Tb710fuSensors.cpp").read_text()
        parts = [r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "Tb710fuPenSleep.h"
#include "Tb710fuStandby.h"
using event_t = void *;
using IOLock = int;
enum { kOpPowerOn, kOpPowerOff, kOpProbe, kOpSetLevel, THREAD_WAITING, THREAD_UNINT,
       NSEC_PER_MSEC, THREAD_AWAKENED, THREAD_CONTINUE_NULL, kMillisecondScale };
struct { volatile uint32_t qrtrEvents; } gSens;
constexpr uint32_t kEvPanel = 4;
IOLock lockWord;
bool held, gBlProbed = true, gBlEnabled = true, gAutoJumpNext, fail;
unsigned gBlLastResult, gBlPowerGen, gBlPanelOff, native_legacy_panel_off, gBlSleeps, gBlWakes;
unsigned gBlSets, gBlNativeOwnsOff, gBlNativeSuppressedLogged, gBlNativeZero;
unsigned sensorWakes, touchWakes, govWakes, policyWakes, cleared, blocked, deadline;
int32_t gDtwEnabled;
bool closed;
int tb710fu_cover_is_closed() { return closed; }
void (*onArm)(), (*onBlock)();
IOLock *ensure_bl_lock() { return &lockWord; }
void IOLockLock(IOLock *) { assert(!held); held = true; }
bool IOLockTryLock(IOLock *) { if (held) return false; held = true; return true; }
void IOLockUnlock(IOLock *) { assert(held); held = false; }
unsigned run_backlight_op(int, unsigned) { assert(held); return fail; }
void PE_parse_boot_argn(const char *, int *, unsigned) { assert(false); }
#define BL_LOG(...) ((void)0)
uint64_t awakeMs = 5000000000ull;
uint64_t mach_absolute_time() { return awakeMs * 1000000ull; }
void absolutetime_to_nanoseconds(uint64_t v, uint64_t *out) { *out = v; }
void tb710fu_interaction_started(uint64_t) { assert(!held); ++govWakes; }
void tb710fu_governor_policy_changed() { assert(!held); ++policyWakes; }
extern "C" bool tb710fu_backlight_is_off();
int current_thread() { return 1; }
void thread_wakeup(event_t);
int assert_wait_timeout(event_t, int, unsigned ms, int) {
    deadline = ms;
    if (onArm) { auto hook = onArm; onArm = nullptr; hook(); }
    return THREAD_WAITING;
}
void clear_wait(int, int) { ++cleared; }
void thread_block(int) {
    ++blocked;
    if (onBlock) { auto hook = onBlock; onBlock = nullptr; hook(); }
}
void IOSleep(unsigned ms) { deadline = ms; thread_block(THREAD_CONTINUE_NULL); }
uint32_t gTouchIrqAttached, gTouchIrqCount, gTouchIrqWakeGen, gTouchIrqEvent;
Tb710fuPenSleep gPenSleep{};
void endPenSleep() { gPenSleep.end(); }
unsigned gPogoPadEpoch, gKeysReady = 1, gPogoEnabled = 1, gStop, pogoWakes, pinReads;
int pin;
struct { bool releasePending; } gKeyboardState;
int tb710fu_pogo_attached_get() { ++pinReads; return pin; }
""", extract(touch, "uint32_t gDarkTouchEvent =", "void touch_setup_pins_geni("),
            extract(touch, "uint32_t gPogoIdleWaiting,", "// TB710FU Ubuntu DT: PMK8550 PON"),
            extract(touch, 'extern "C" void tb710fu_touch_panel_changed(',
                    'extern "C" int tb710fu_no_sleep_get('),
            extract(ssc, "static void wakeVar(", "// Convert IEEE-754"),
            extract(ssc, 'extern "C" void tb710fu_sensors_panel_changed(',
                    'extern "C" void tb710fu_sensors_start('), r"""
void thread_wakeup(event_t event) {
    assert(!held);
    if (event == &gSens.qrtrEvents) ++sensorWakes;
    else if (event == &gPogoIdleWaiting) ++pogoWakes;
    else { assert(event == &gDarkTouchEvent); ++touchWakes; }
}
auto *optionalSensors = tb710fu_sensors_panel_changed;
#define tb710fu_sensors_panel_changed optionalSensors
auto *optionalGovernor = tb710fu_governor_policy_changed;
#define tb710fu_governor_policy_changed optionalGovernor
""", extract(bl, "static void notifyPanelChange(", 'extern "C" int tb710fu_backlight_panel_get('),
            r"""
int gNoSleepEnabled, gStandbyFail;
Tb710fuWakeCycle gWakeCycle{};
Tb710fuEntryKey gEntryKey{};
bool gRelightOnCancel;
uint32_t gStandbyOffGeneration;
bool standbyCoverClosed() { return closed; }
unsigned tb710fu_wake_ready = 1;
struct { unsigned entries, phase, last_reason; } armcpu_sleep_stats;
""", extract(touch, "uint32_t gStandbyRequests,", '#include "Tb710fuPenSleepPort.h"'),
            extract(touch, "static void finishStandbyNotice(", "IOReturn standbyNotice("),
            extract(touch, 'extern "C" int tb710fu_no_sleep_get(', 'extern "C" uint32_t tb710fu_pen_activity('),
            r"""
struct tb710fu_nvt_point { uint16_t x, y; };
struct { int event_buf; } gChip;
struct { bool wait; } gAbsolute;
enum { TB710FU_NVT_MAX_CONTACTS = 10, TB710FU_NVT_OK = 0, TB710FU_PANEL_WIDTH = 3200,
       TB710FU_PANEL_HEIGHT = 2000 };
bool gUseGpioSpi = false, gPenReleasePending = false;
unsigned gDtwWakes, requested, kind, frame;
int gGeni, gKeysDevice;
int tb710fu_geni_recover(int *) { assert(false); return 1; }
int tb710fu_nvt_read(void *, int, uint8_t *, unsigned) {
    if (frame == 3 && kind == 1) { closed = true; tb710fu_touch_panel_changed(); }
    if (frame == 3 && kind == 2) tb710fu_double_tap_wake_set(0);
    if (frame == 3 && kind == 3) assert(tb710fu_backlight_power(true));
    if (frame == 3 && kind == 7) fail = true;
    return 0;
}
bool tb710fu_nvt_pen_notification(const uint8_t *, unsigned) { return false; }
int tb710fu_nvt_decode_points(uint8_t *, unsigned, int, int, tb710fu_nvt_point *p, int) {
    p[0] = {80, 100};
    if (frame == 3 && kind == 4) { closed = true; tb710fu_touch_panel_changed(); }
    return (frame & 1u) ? 0 : 1;
}
uint64_t now_ns() { return (frame + 1) * 40000000ull; }
struct IOPMrootDomain { void requestUserActive(int, const char *) { ++requested; } } root;
struct IOService { static IOPMrootDomain *getPMRootDomain() { return &root; } };
#define TB710FU_LOG(fmt, x, y, n) ((void)(n))
void taps(unsigned scenario) {
    kind = scenario;
    closed = false;
    requested = gDtwWakes = 0;
    assert(tb710fu_backlight_power(false));
    tb710fu_double_tap_wake_set(1);
    uint32_t darkTicket = 0;
    uint8_t reportBuf[32]{};
    auto pollSleep = [](int) {};
""", extract(touch, "    bool dtwDown = false;", "    nanoseconds_to_absolutetime(250000000ull"),
            r"""
    for (frame = 0; frame < 4; ++frame) {
        if (frame == 2 && kind == 5) {
            tb710fu_double_tap_wake_set(0);
            tb710fu_double_tap_wake_set(1);
        }
        if (frame == 2 && kind == 6) {
            assert(tb710fu_backlight_power(true) && tb710fu_backlight_power(false));
        }
""", extract(touch, "        const uint32_t panelTicket =", "        service_pen_pairing();"),
            extract(touch, "            if (!touch_dark_gesture_valid(darkTicket))",
                    "        if (displayOff) __atomic_store_n(&gPenDirty"), r"""
    assert(requested == (kind == 0 || kind == 7) && gDtwWakes == (kind == 0));
    if (kind == 7) { assert(tb710fu_backlight_is_off()); fail = false; }
}
namespace opd2515_touch { bool gestureNeedsTick(int) { return false; } }
void blankAfterLitFrame(bool irq) {
    // Light goes out after the last lit check. No touch interrupt
    // arrives when the user relights before the next frame.
    assert(tb710fu_backlight_power(true) && !tb710fu_backlight_is_off());
    gTouchIrqAttached = gTouchIrqCount = irq ? 1 : 0;
    const uint32_t seen = gTouchIrqWakeGen;
    assert(tb710fu_backlight_power(false));
    onBlock = [] { assert(tb710fu_backlight_power(true)); };
    struct { bool pendingHandoff; } palm{};
    struct { int gesture; } *gBuf = nullptr;
    bool gPenActive = false;
    uint64_t lastContact = 0, now = 100, warmPollTicks = 60;
    int count = 0;
""", extract(touch, "        unsigned waitMs;\n        if (count > 0 || gPenActive",
                    "        if (penDetectNs && now_ns()"), r"""
    touch_wait_next_frame(waitMs, seen);
    assert(!onBlock && !tb710fu_backlight_is_off() && deadline <= 16);
}
int main() {
    char stats[448]{};
    assert(tb710fu_standby_status(stats, sizeof(stats)) &&
           strstr(stats, "v=1 off=0 edges=0 awake_ms=5000000000 dark_ms=0 failures=0"));
    assert(!tb710fu_standby_status(stats, 5));
    IOLockLock(&lockWord);
    assert(!tb710fu_standby_status(stats, sizeof(stats)));
    IOLockUnlock(&lockWord);
    assert(tb710fu_backlight_power(true));
    assert(!tb710fu_backlight_set_level(20));
    fail = true;
    assert(!tb710fu_backlight_power(false) && tb710fu_backlight_set_level(0));
    assert(!tb710fu_standby_status(stats, sizeof(stats)));
    assert(!sensorWakes && !touchWakes && !govWakes && !policyWakes);
    fail = false;
    assert(tb710fu_backlight_power(false) && !tb710fu_backlight_set_level(0));
    awakeMs += 300;
    tb710fu_no_sleep_set(1); tb710fu_no_sleep_set(1);
    assert(tb710fu_standby_status(stats, sizeof(stats)) &&
           strstr(stats, "off=1 edges=1 awake_ms=5000000300 dark_ms=300 failures=2 keep=1 keep_changes=1"));
    assert(sensorWakes == 1 && touchWakes == 1 && !govWakes && policyWakes == 1);
    // A QRTR arrival cannot swallow a panel edge or vice versa.
    wakeVar(&gSens.qrtrEvents, 1);
    assert(waitVar(&gSens.qrtrEvents, 5000) == 5 && !blocked);
    auto ticket = gDarkTouchEvent;
    onArm = [] { assert(!tb710fu_backlight_set_level(30)); };
    touch_wait_dark(500, ticket);
    assert(cleared == 1 && !blocked && govWakes == 1 && touchWakes == 2);
    assert(waitVar(&gSens.qrtrEvents, 5000) == 4);
    onArm = [] { assert(tb710fu_backlight_power(false)); };
    assert(waitVar(&gSens.qrtrEvents, 250) == 4 && cleared == 2 && !blocked);
    // Off -> on -> off during registration leaves the final state dark,
    // yet both workers must re-evaluate their state once.
    onArm = [] { assert(tb710fu_backlight_power(true) && tb710fu_backlight_power(false)); };
    touch_wait_dark(20, gDarkTouchEvent);
    assert(cleared == 3 && !blocked && deadline == 20 && govWakes == 2);
    assert(waitVar(&gSens.qrtrEvents, 5000) == 4);
    ticket = gDarkTouchEvent;
    tb710fu_double_tap_wake_set(1);
    tb710fu_double_tap_wake_set(1);
    assert(gDarkTouchEvent == ticket + 1);
    touch_wait_dark(500, ticket);
    assert(cleared == 4 && !blocked);
    onBlock = [] { assert(tb710fu_backlight_power(true)); };
    touch_wait_dark(45, gDarkTouchEvent);
    assert(blocked == 1 && govWakes == 3 && !tb710fu_backlight_is_off());
    assert(waitVar(&gSens.qrtrEvents, 5000) == 4);
    onBlock = [] { assert(!tb710fu_backlight_set_level(0)); };
    assert(waitVar(&gSens.qrtrEvents, 250) == 4 && blocked == 2);
    optionalSensors = nullptr;
    assert(tb710fu_backlight_power(true) && govWakes == 4 && !gSens.qrtrEvents);
    assert(gBlPowerGen == 8 && touchWakes == 9 && sensorWakes == 8 && policyWakes == 4);
    for (unsigned i = 0; i <= 6; ++i) taps(i);
    blankAfterLitFrame(false);
    blankAfterLitFrame(true);
    // Multiple level changes in the same state must not reset the dark clock.
    const unsigned edges = gBlPowerGen;
    awakeMs += 630;
    assert(!tb710fu_backlight_set_level(0));
    awakeMs += 1200;
    assert(!tb710fu_backlight_set_level(0));
    awakeMs += 1000;
    assert(tb710fu_backlight_power(true));
    awakeMs += 70;
    tb710fu_no_sleep_set(0);
    assert(tb710fu_standby_status(stats, sizeof(stats)) && gBlPowerGen == edges + 2 &&
           strstr(stats, "awake_ms=5000003200 dark_ms=2500 failures=2 keep=0 keep_changes=2"));
    taps(7);
    assert(tb710fu_backlight_is_off() && gPenSleep.begin(1));
    uint64_t next = 0;
    pollPogoIdle(1, next);
    assert(!pinReads && !pogoWakes);
    // First detached sample, no keys worker, disabled or pending releases.
    waitPogoIdle(0, false); assert(deadline == 50);
    gKeysReady = 0; waitPogoIdle(0, true); assert(deadline == 50); gKeysReady = 1;
    gPogoEnabled = 0; waitPogoIdle(0, true); assert(deadline == 50); gPogoEnabled = 1;
    gKeyboardState.releasePending = true; waitPogoIdle(0, true); assert(deadline == 50);
    gKeyboardState.releasePending = false;
    gStop = 1; waitPogoIdle(0, true); assert(deadline == 50); gStop = 0;
    assert(!gPogoDarkWaits && !gPogoIdleWaiting);
    const unsigned before = cleared;
    onArm = [] { ++gPogoPadEpoch; };
    waitPogoIdle(0, true);
    assert(cleared == before + 1 && !pogoWakes && !gPogoIdleWaiting);
    onArm = [] { uint64_t t = 0; pin = 1; pollPogoIdle(1, t); pin = 0; };
    waitPogoIdle(1, true);
    assert(cleared == before + 2 && pogoWakes == 1 && !gPogoDarkWaits);
    onBlock = [] {
        uint64_t t = 0;
        pollPogoIdle(0, t);
        pin = 1;
        pollPogoIdle(20000000, t); assert(gPogoIdleWaiting && pinReads == 2);
        pollPogoIdle(40000000, t); assert(!gPogoIdleWaiting && pinReads == 3);
        pin = 0;
    };
    waitPogoIdle(1, true);
    assert(pogoWakes == 2 && deadline == 200 && gPogoDarkWaits == 1);
    onBlock = [] {
        gKeyboardState.releasePending = true;
        uint64_t t = 999999;
        pollPogoIdle(1, t);
        gKeyboardState.releasePending = false;
    };
    waitPogoIdle(1, true);
    assert(pogoWakes == 3 && pinReads == 3);
    waitPogoIdle(1, true); // fallback timeout
    assert(!gPogoIdleWaiting && gPogoDarkWaits == 3 && gPenSleep.token());
    onArm = [] { assert(tb710fu_backlight_power(true)); };
    waitPogoIdle(1, true);
    assert(!gPenSleep.token() && pogoWakes == 4 && cleared == before + 3);
    waitPogoIdle(1, true); assert(deadline == 50 && gPogoDarkWaits == 3);
    assert(tb710fu_standby_status(stats, sizeof(stats)) && strstr(stats, "pogo_dark_waits=3"));
    auto prepare = [] {
        gWakeCycle.begin(4);
        gEntryKey.begin();
        if (tb710fu_backlight_park(&gStandbyOffGeneration)) gRelightOnCancel = true;
    };
    // WillSleep -> WillPowerOn -> HasPoweredOn without platform restore.
    closed = false;
    prepare();
    assert(gRelightOnCancel && tb710fu_backlight_is_off());
    prepare(); // duplicate notice cannot drop our ticket
    finishStandbyNotice(false);
    assert(!tb710fu_backlight_is_off() && !gEntryKey.press());
    assert(tb710fu_backlight_power(false));
    finishStandbyNotice(false);
    assert(tb710fu_backlight_is_off()); // duplicate after independent blank
    prepare();
    assert(!gRelightOnCancel);
    finishStandbyNotice(false);
    assert(tb710fu_backlight_is_off()); // already dark on entry
    prepare();
    assert(gEntryKey.press() && gEntryKey.requested());
    gEntryKey.begin();
    assert(gEntryKey.requested());
    finishStandbyNotice(false);
    assert(!tb710fu_backlight_is_off() && !gEntryKey.requested());
    prepare();
    assert(tb710fu_backlight_power(true) && tb710fu_backlight_power(false));
    finishStandbyNotice(false);
    assert(tb710fu_backlight_is_off()); // another owner took this edge
    assert(tb710fu_backlight_power(true));
    prepare();
    closed = true;
    finishStandbyNotice(false);
    assert(tb710fu_backlight_is_off());
    closed = false;
    assert(tb710fu_backlight_power(true));
    prepare();
    finishStandbyNotice(true);
    assert(tb710fu_backlight_is_off()); // RTC wake is not a cancellation
    assert(tb710fu_backlight_power(true));
    fail = true;
    prepare();
    assert(!gRelightOnCancel && !tb710fu_backlight_is_off());
    finishStandbyNotice(false);
}
"""]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "panel.cpp"
            path.write_text("\n".join(parts))
            exe = path.with_suffix(".exe")
            compiler = shlex.split(os.environ.get("CXX", "c++"))
            flags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*compiler, *flags, "-UNDEBUG", "-std=c++17",
                            "-I", str(PACKAGE / "Tb710fuInput"), str(path),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
