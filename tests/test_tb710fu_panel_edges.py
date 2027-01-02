"""Exercise physical backlight edges, dark gestures and SSC wakeups."""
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
        bl = (PACKAGE / "Tb710fuInput/Tb710fuBacklightPm.cpp").read_text(encoding="utf-8")
        touch = (PACKAGE / "Tb710fuInput/Tb710fuInputProbe.cpp").read_text(encoding="utf-8")
        ssc = (PACKAGE / "Tb710fuSensors/Tb710fuSensors.cpp").read_text(encoding="utf-8")
        parts = [r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
unsigned sensorWakes, touchWakes, policyDarkWakes, policyLitWakes, interactionWakes;
unsigned actualDarkEdges, actualLitEdges, cleared, blocked, deadline;
int32_t gDtwEnabled;
bool closed, rejectWait;
int tb710fu_cover_is_closed() { return closed; }
void (*onArm)(), (*onBlock)();
IOLock *ensure_bl_lock() { return &lockWord; }
void IOLockLock(IOLock *) { assert(!held); held = true; }
bool IOLockTryLock(IOLock *) { if (held) return false; held = true; return true; }
void IOLockUnlock(IOLock *) { assert(held); held = false; }
void unlockDisplayTransition(IOLock *lock) { IOLockUnlock(lock); }
bool allowIdleBlankLocked(bool, uint64_t, int) { assert(false); return false; }
void startIdleBlankLocked(uint64_t, int) { assert(false); }
void endIdleBlank() { assert(held); }
struct { bool transferable; } gIdleBlank;
bool adoptIdleBlankLocked(uint32_t *) { assert(held); return false; }
int darkenIdlePanelLocked() { assert(false); return -1; }
unsigned run_backlight_op(int op, unsigned level) {
    assert(held);
    if (fail) return fail;
    const bool wasOff = (gBlPanelOff != 0);
    if ((op == kOpPowerOff || (op == kOpSetLevel && level == 0)) && !wasOff) ++actualDarkEdges;
    else if ((op == kOpPowerOn || (op == kOpSetLevel && level != 0)) && wasOff) ++actualLitEdges;
    return 0;
}
void PE_parse_boot_argn(const char *, int *, unsigned) { assert(false); }
#define BL_LOG(...) ((void)0)
uint64_t awakeMs = 5000000000ull;
uint64_t mach_absolute_time() { return awakeMs * 1000000ull; }
void absolutetime_to_nanoseconds(uint64_t v, uint64_t *out) { *out = v; }
void tb710fu_interaction_started(uint64_t) { assert(!held); ++interactionWakes; }
uint64_t tb710fu_pen_sleep_token() { assert(held); return 1; }
void tb710fu_pen_sleep_relit(uint64_t token) { assert(!held && token == 1); }
extern "C" bool tb710fu_backlight_is_off();
void tb710fu_governor_policy_changed() {
    assert(!held);
    if (tb710fu_backlight_is_off()) ++policyDarkWakes;
    else ++policyLitWakes;
}
int current_thread() { return 1; }
void thread_wakeup(event_t);
int assert_wait_timeout(event_t, int, unsigned ms, int) {
    deadline = ms;
    if (onArm) { auto hook = onArm; onArm = nullptr; hook(); }
    return rejectWait ? 0 : THREAD_WAITING;
}
void clear_wait(int, int) { ++cleared; }
void thread_block(int) {
    ++blocked;
    if (onBlock) { auto hook = onBlock; onBlock = nullptr; hook(); }
}
void IOSleep(unsigned ms) { deadline = ms; thread_block(THREAD_CONTINUE_NULL); }
uint32_t gTouchIrqAttached, gTouchIrqCount, gTouchIrqWakeGen, gTouchIrqEvent;
""", extract(touch, "uint32_t gDarkTouchEvent =", "void touch_setup_pins_geni("),
            extract(touch, 'extern "C" void tb710fu_touch_panel_changed(',
                    'extern "C" int tb710fu_no_sleep_get('),
            extract(ssc, "static void wakeVar(", "// Convert IEEE-754"),
            extract(ssc, 'extern "C" void tb710fu_sensors_panel_changed(',
                    'extern "C" void tb710fu_sensors_start('), r"""
void thread_wakeup(event_t event) {
    assert(!held);
    if (event == &gSens.qrtrEvents) ++sensorWakes;
    else { assert(event == &gDarkTouchEvent); ++touchWakes; }
}
auto *optionalSensors = tb710fu_sensors_panel_changed;
#define tb710fu_sensors_panel_changed optionalSensors
""", extract(bl, "static void notifyPanelChange(", "namespace {\nstatic void idleBlankTimeout("),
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
bool readTouchPacket(uint32_t, uint8_t *p, unsigned n) {
    return tb710fu_nvt_read(&gChip, gChip.event_buf, p, n) == TB710FU_NVT_OK;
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
    struct { unsigned ticket() const { return 0; } } gTouchResume;
    const auto touchTicket = gTouchResume.ticket();
    const bool fwBlocked = false;
    (void)touchTicket;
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
""", extract(touch, "        const uint32_t panelTicket =", "        if (penDetectNs && !tb710fu_pen_get())"),
            extract(touch, "            if (fwBlocked || !touch_dark_gesture_valid(darkTicket))",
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
    assert(tb710fu_backlight_power(true));
    assert(!tb710fu_backlight_set_level(20));
    fail = true;
    assert(!tb710fu_backlight_power(false) && tb710fu_backlight_set_level(0));
    assert(!sensorWakes && !touchWakes && !policyDarkWakes && !policyLitWakes && !interactionWakes);
    fail = false;
    assert(tb710fu_backlight_power(false) && !tb710fu_backlight_set_level(0));
    awakeMs += 300;
    assert(sensorWakes == 1 && touchWakes == 1 && policyDarkWakes == 1 && !policyLitWakes &&
           !interactionWakes);
    // A QRTR arrival cannot swallow a panel edge or vice versa.
    wakeVar(&gSens.qrtrEvents, 1);
    assert(waitVar(&gSens.qrtrEvents, 1000) == 5 && !blocked);
    auto ticket = gDarkTouchEvent;
    onArm = [] { assert(!tb710fu_backlight_set_level(30)); };
    touch_wait_dark(500, ticket);
    assert(cleared == 1 && !blocked && policyDarkWakes == 1 && policyLitWakes == 1 && touchWakes == 2);
    assert(waitVar(&gSens.qrtrEvents, 1000) == 4);
    onArm = [] { assert(tb710fu_backlight_power(false)); };
    assert(waitVar(&gSens.qrtrEvents, 250) == 4 && cleared == 2 && !blocked);
    assert(policyDarkWakes == 2 && policyLitWakes == 1);
    // Off -> on -> off during registration leaves the final state dark,
    // yet both workers must re-evaluate their state once.
    onArm = [] { assert(tb710fu_backlight_power(true) && tb710fu_backlight_power(false)); };
    touch_wait_dark(20, gDarkTouchEvent);
    assert(cleared == 3 && !blocked && deadline == 20 && policyDarkWakes == 3 && policyLitWakes == 2);
    assert(waitVar(&gSens.qrtrEvents, 1000) == 4);
    ticket = gDarkTouchEvent;
    tb710fu_double_tap_wake_set(1);
    tb710fu_double_tap_wake_set(1);
    assert(gDarkTouchEvent == ticket + 1);
    touch_wait_dark(500, ticket);
    assert(cleared == 4 && !blocked);
    onBlock = [] { assert(tb710fu_backlight_power(true)); };
    touch_wait_dark(45, gDarkTouchEvent);
    assert(blocked == 1 && policyDarkWakes == 3 && policyLitWakes == 3 && !tb710fu_backlight_is_off());
    assert(waitVar(&gSens.qrtrEvents, 1000) == 4);
    onBlock = [] { assert(!tb710fu_backlight_set_level(0)); };
    assert(waitVar(&gSens.qrtrEvents, 250) == 4 && blocked == 2);
    assert(policyDarkWakes == 4 && policyLitWakes == 3);
    optionalSensors = nullptr;
    assert(tb710fu_backlight_power(true) && policyDarkWakes == 4 && policyLitWakes == 4 && !gSens.qrtrEvents);
    assert(gBlPowerGen == 8 && touchWakes == 9 && sensorWakes == 8);
    assert(actualDarkEdges == 4 && actualLitEdges == 4 && !interactionWakes);
    for (unsigned i = 0; i <= 6; ++i) taps(i);
    blankAfterLitFrame(false);
    blankAfterLitFrame(true);
    // Same-state writes cannot create another edge.
    const unsigned edges = gBlPowerGen;
    awakeMs += 630;
    assert(!tb710fu_backlight_set_level(0));
    awakeMs += 1200;
    assert(!tb710fu_backlight_set_level(0));
    awakeMs += 1000;
    assert(tb710fu_backlight_power(true));
    awakeMs += 70;
    assert(gBlPowerGen == edges + 2);
    taps(7);
    fail = true;
    assert(!tb710fu_backlight_power(true) && tb710fu_backlight_set_level(30));
    fail = false;
    assert(tb710fu_backlight_is_off());
    assert(policyDarkWakes == actualDarkEdges && policyLitWakes == actualLitEdges);
    assert(policyDarkWakes + policyLitWakes == gBlPowerGen && !interactionWakes);
    // A failed enqueue must never block the caller or clear an unrelated wait.
    unsigned savedBlocks = blocked, savedClears = cleared;
    rejectWait = true;
    touch_wait_dark(20, gDarkTouchEvent);
    assert(!waitVar(&gSens.qrtrEvents, 250));
    assert(savedBlocks == blocked && savedClears == cleared);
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
