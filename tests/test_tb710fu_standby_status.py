"""Exercise the driver's actual clock accounting and read-only standby formatter."""
from pathlib import Path
import os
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
                       'extern "C" uint32_t tb710fu_pen_activity(void)')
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

    def test_cancel_and_retry(self):
        source = r"""
#include <cassert>
#include <cstdint>
#include "Tb710fuStandby.h"
using IOLock = int;
IOLock lockWord;
bool held, gBlProbed = true, gBlEnabled = true, gAutoJumpNext, fail, closed;
unsigned gBlLastResult, gBlPowerGen, gBlPanelOff, native_legacy_panel_off, gBlSleeps, gBlWakes;
unsigned gBlNativeOwnsOff, gBlNativeSuppressedLogged, gBlNativeZero;
enum { kOpPowerOn, kOpPowerOff, kOpProbe };
IOLock *ensure_bl_lock() { return &lockWord; }
void IOLockLock(IOLock *) { assert(!held); held = true; }
void IOLockUnlock(IOLock *) { assert(held); held = false; }
unsigned run_backlight_op(int, unsigned) { assert(held); return fail; }
void PE_parse_boot_argn(const char *, int *, unsigned) { assert(false); }
#define BL_LOG(...) ((void)0)
uint64_t mach_absolute_time() { return 5; }
void tb710fu_interaction_started(uint64_t) { assert(!held); }
void tb710fu_pen_sleep_relit() { assert(!held); }
Tb710fuWakeCycle gWakeCycle{};
Tb710fuEntryKey gEntryKey{};
bool gRelightOnCancel;
uint32_t gStandbyOffGeneration;
bool standbyCoverClosed() { return closed; }
"""
        source += part("Tb710fuBacklightPm.cpp", "static uint64_t gBlDarkStart",
                       'extern "C" int tb710fu_backlight_snapshot(')
        source += part("Tb710fuBacklightPm.cpp", "static bool changeBacklightPower(",
                       'extern "C" uint32_t tb710fu_backlight_power_gen(')
        source += part("Tb710fuInputProbe.cpp", "static void finishStandbyNotice(",
                       "IOReturn standbyNotice(")
        source += r"""
int main() {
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
