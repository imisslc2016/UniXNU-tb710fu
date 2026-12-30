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
                       'extern "C" bool tb710fu_backlight_power(bool on)')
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
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "standby.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(source, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
