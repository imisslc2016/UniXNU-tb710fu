"""Exercise the production LED transaction and deadlines with simulated dual I2C."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


class LockDisplay(unittest.TestCase):
    def test_display_handoff(self):
        root = Path(__file__).resolve().parents[1] / "package/Tb710fuInput"
        bl = (root / "Tb710fuBacklightPm.cpp").read_text(encoding="utf8")
        def part(a, b):
            start = bl.index(a)
            return bl[start:bl.index(b, start)]

        src = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#define BL_LOG(...) ((void)0)
using IOLock = int;
using thread_call_param_t = void *;
using thread_call_t = void (*)(void *, void *);
enum { kMillisecondScale, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE,
       kIOClientPrivilegeConsoleUser, kIOReturnSuccess };
enum BlOp { kOpProbe, kOpPowerOff, kOpPowerOn, kOpSetLevel, kOpPanelLevel };
IOLock lockWord, *gBlLock = &lockWord;
bool off, locked, console = true, alloc = true, supported = true, gBlPanelLevelUncertain;
int gBlLastResult, failOn, failOff;
unsigned gBlSets, writes;
struct Engine { unsigned savedLevel, curLevel; } gEngines[2] = {{1200,1200},{1200,1200}};
uint64_t now, due;
thread_call_t callback;
uint64_t mach_absolute_time() { return now; }
void clock_interval_to_deadline(unsigned ms, int, uint64_t *when) { *when = now + ms; }
thread_call_t thread_call_allocate_with_options(thread_call_t f, void *, int, int) {
    return alloc ? f : nullptr;
}
void thread_call_enter1_delayed(thread_call_t f, void *p, uint64_t d) {
    assert(f && locked && d > now && uintptr_t(p) == d);
    due = d;
    callback = f;
}
void fire(uint64_t deadline) { assert(deadline <= now); callback(nullptr, (void *)deadline); }
IOLock *ensure_bl_lock() { return gBlLock; }
void IOLockLock(IOLock *) { assert(!locked); locked = true; }
void IOLockUnlock(IOLock *) { assert(locked); locked = false; }
struct Task { bool active=true, halting=false; int refs=0; } app, replacement;
using task_t = Task *;
task_t caller = &app;
task_t current_task() { return caller; }
void task_reference(task_t task) { assert(!locked); task->refs++; }
void task_deallocate(task_t task) { assert(!locked && task->refs>0); task->refs--; }
bool task_is_active(task_t task) { assert(locked && task->refs); return task->active; }
bool task_is_halting(task_t task) { assert(locked && task->refs); return task->halting; }
uint32_t edges;
uint32_t tb710fu_backlight_power_gen() { return edges; }
bool nativeZero, lidClosed;
bool tb710fu_backlight_native_is_zero() { return nativeZero; }
int tb710fu_cover_is_closed() { return lidClosed; }
void thread_call_cancel(thread_call_t f) { assert(locked && f); }
struct IOUserClient { static int clientHasPrivilege(task_t, int) {
    assert(!locked); return console ? kIOReturnSuccess : -1;
} };
bool panel_level_supported() { return supported; }
bool tb710fu_backlight_is_off() { return off; }
constexpr unsigned TB710FU_SY7758_MAX_LEVEL = 4080;
unsigned tb710fu_backlight_clamp(unsigned v) { return v < 4080 ? v : 4080; }
int physical_backlight_op(BlOp op, unsigned level, bool strict=false) {
    assert(locked);
    ++writes;
    int *fail = op == kOpPowerOn ? &failOn : op == kOpPowerOff ? &failOff : nullptr;
    for (auto &e : gEngines) {
        if (level) e.savedLevel = level;
        e.curLevel = op == kOpPowerOff ? 0 : e.savedLevel;
        if (fail && *fail > 0) { --*fail; assert(strict); return -5; }
    }
    return 0;
}
"""
        src += part("enum LockDisplayStage", "static constexpr uint32_t kNativeLevelOff")
        src += part('extern "C" int tb710fu_lock_display_state(', 'extern "C" int tb710fu_lock_display_request(')
        a = bl.index('extern "C" int tb710fu_lock_display_request(')
        src += bl[a:bl.index("\n}", a)+2]
        src += r"""
bool gBlProbed=true, gBlEnabled=true, gAutoJumpNext;
unsigned native_legacy_panel_off, gBlNativeOwnsOff, gBlNativeSuppressedLogged, gBlNativeZero;
unsigned gBlWakes, gBlSleeps, gBlFailures;
#define gBlPanelOff off
#define gBlPowerGen edges
void PE_parse_boot_argn(const char *, int *, unsigned) { assert(false); }
void accountPanelEdge(bool on) { assert(locked && off==on); ++edges; }
uint64_t tb710fu_pen_sleep_token() { return 0; }
void tb710fu_pen_sleep_relit(uint64_t) { assert(false); }
void notifyPanelChange() { assert(!locked); }
"""
        src += part("static bool changeBacklightPower(", 'extern "C" bool tb710fu_backlight_is_off(')
        src += part("static void idleBlankTimeout(thread_call_param_t, thread_call_param_t deadline)",
                    "\n}\n\nextern \"C\" int tb710fu_idle_blank(")
        src += part('extern "C" int tb710fu_idle_blank(', 'extern "C" int tb710fu_backlight_panel_get(')
        src += r"""
void power(bool lit, unsigned level=0) {
    IOLockLock(gBlLock);
    assert(off == lit && !run_backlight_op(level ? kOpSetLevel : lit ? kOpPowerOn : kOpPowerOff, level));
    off = !lit;
    ++edges;
    unlockDisplayTransition(gBlLock);
}
void levels(unsigned actual, unsigned saved) {
    for (auto e : gEngines) assert(e.curLevel == actual && e.savedLevel == saved);
}
int main() {
    auto status = tb710fu_lock_display_state;
    auto request = [](int cmd, int id=1, int pid=400) {
        return tb710fu_lock_display_request(id*4+cmd, pid);
    };
    power(false); power(true); levels(1200,1200);
    assert(status()==0 && writes==2 && !callback);
    assert(request(3)==EINVAL && request(2,0)==EINVAL);
    console=false;
    assert(request(2)==EPERM);
    console=true; supported=false;
    assert(request(1)==ENXIO);
    supported=true; alloc=false;
    assert(request(2)==ENOMEM && status()==0 && writes==2);
    alloc=true;
    assert(!request(1) && status()==1 && !callback);
    now+=14100;
    power(false); levels(0,1200);
    assert(!request(1) && status()==1 && !callback);
    power(true); levels(0,1200);
    assert(status()==2 && !off && writes==3);
    auto old=due;
    now+=900;
    assert(!request(2) && due==old && request(1)==EBUSY);
    IOLockLock(gBlLock);
    assert(!set_panel_level_locked(1420)); levels(0,1420);
    assert(!run_backlight_op(kOpSetLevel,2000)); levels(0,2000);
    assert(!run_backlight_op(kOpPowerOn,0) && due==old && writes==3);
    IOLockUnlock(gBlLock);
    console=false;
    assert(request(0,1,401)==EBUSY && request(0,2)==EBUSY);
    now+=2300;
    assert(!request(0) && status()==0); levels(2000,2000);
    console=true;
    assert(!request(2,2) && due==now+4500 && !off);
    now=old; fire(old); levels(0,2000);
    assert(status()==2 && request(0,1)==EBUSY);
    now=due; fire(due); levels(2000,2000);
    assert(status()==0 && request(2)==EBUSY);
    now+=5000;
    assert(!request(2));
    power(false); now=due; fire(due); levels(0,2000);
    assert(status()==0 && off);
    assert(!request(1)); // willSleep arrived after parking
    power(true); levels(0,2000);
    assert(!request(0)); levels(2000,2000);
    assert(!request(1)); now+=45000; power(false); power(true);
    assert(status()==0); levels(2000,2000);
    assert(!request(1) && !request(0)); power(false); power(true); levels(2000,2000);
    auto park = [](uint32_t edge, unsigned ticket=1) {
        return tb710fu_lock_display_park((uint64_t(edge)<<32)|ticket,400);
    };
    assert(park(edges)==ESTALE && park(edges,0)==EINVAL && park(edges,1u<<29)==EINVAL);
    power(false);
    unsigned w=writes;
    old=due;
    console=false;
    assert(park(edges)==EPERM);
    console=true;
    assert(park(edges-2)==ESTALE && !app.refs && status()==0);
    assert(!park(edges) && status()==1 && app.refs==1 && writes==w);
    assert(park(edges)==EBUSY && request(1)==EBUSY && request(2)==EBUSY);
    assert(request(0,2)==EBUSY && request(0,1,401)==EBUSY);
    caller=&replacement;
    assert(request(0)==EBUSY && park(edges)==EBUSY && !replacement.refs);
    caller=&app;
    now+=7200000;
    assert(status()==1 && app.refs==1 && due==old && writes==w);
    power(true); levels(0,2000);
    assert(status()==2 && due==now+4500 && writes==w && !app.refs);
    assert(!request(0) && status()==0 && writes==w+1); levels(2000,2000);
    power(false); uint32_t prior=edges;
    assert(!park(edges) && !request(0) && !app.refs);
    power(true); levels(2000,2000); power(false);
    assert(park(prior)==ESTALE && !park(edges));
    app.active=false; power(true); levels(2000,2000);
    assert(!app.refs && status()==0);
    app.active=true; power(false); assert(!park(edges));
    app.halting=true; caller=&replacement;
    assert(!park(edges) && !app.refs && replacement.refs==1);
    power(true,2000); levels(0,2000);
    assert(status()==2 && !replacement.refs);
    now=due; fire(due); levels(2000,2000);
    app.halting=false; caller=&app;
    power(false); assert(park(edges)==EBUSY && !app.refs);
    now+=5000; assert(!park(edges)); ++edges;
    assert(status()==0 && !app.refs);
    assert(!request(1) && park(edges)==EBUSY && !app.refs && !request(0));
    assert(!park(edges)); power(true); power(false); now=due; fire(due); levels(0,2000);
    assert(status()==0 && !app.refs);
    power(true); levels(2000,2000);
    puts("PASS idle display: one OFF, 2 hours without renewal, cancellation, exit, replacement, stale and watchdog");
    uint64_t blank=(uint64_t(edges)<<32)|11;
    IOLockLock(gBlLock);
    assert(!allowIdleBlankLocked(false,blank- (1ull<<32),400));
    assert(allowIdleBlankLocked(false,blank,400));
    IOLockUnlock(gBlLock);
    power(false);
    IOLockLock(gBlLock);
    startIdleBlankLocked(blank,400);
    uint64_t cancel=(uint64_t(edges)<<32)|10;
    uint64_t fallback=due;
    assert(!allowIdleBlankLocked(true,cancel,401) && !allowIdleBlankLocked(true,cancel+2,400));
    now+=4999;
    assert(allowIdleBlankLocked(true,cancel,400) && !allowIdleBlankLocked(true,fallback,0));
    lidClosed=true; assert(!allowIdleBlankLocked(true,cancel,400));
    lidClosed=false; nativeZero=true; assert(!allowIdleBlankLocked(true,cancel,400));
    nativeZero=false; now=fallback;
    assert(allowIdleBlankLocked(true,fallback,0) && !allowIdleBlankLocked(true,cancel,400));
    IOLockUnlock(gBlLock);
    assert(!park(edges) && !gIdleBlank.until);
    IOLockLock(gBlLock);
    assert(!allowIdleBlankLocked(true,fallback,0));
    IOLockUnlock(gBlLock);
    assert(!request(0)); power(true);
    puts("PASS early blank: five second return, owner, native sleep, lid, stale expiry and handoff");
    auto early = [] { return tb710fu_idle_blank((uint64_t(edges)<<32)|11,400); };
    auto claim = [] { return tb710fu_lock_display_park((uint64_t(edges)<<32)|0x80000005u,400); };
    uint32_t generation = 0;
    failOff=1; assert(early()==EBUSY && !off); levels(2000,2000);
    assert(!early() && off); fallback=due;
    assert(changeBacklightPower(false,&generation) && generation==edges);
    assert(!changeBacklightPower(false,&generation) && claim()==ESTALE);
    now=fallback; fire(fallback); assert(off);
    assert(changeBacklightPower(true,&generation) && !off);
    assert(!early()); now=due; fire(due); assert(!off && !gIdleBlank.until);
    assert(!early()); fallback=due; now+=5010;
    assert(!claim() && app.refs==1 && due>fallback);
    auto rejected=due; now=fallback; fire(fallback); assert(off);
    now=rejected; fire(rejected); assert(!off && status()==0 && !app.refs);
    assert(!early()); now+=5060;
    assert(!claim()); console=false;
    assert(request(3,1)==EBUSY && !request(3,5) && !app.refs);
    console=true;
    now=due; fire(due); assert(off && status()==0);
    assert(changeBacklightPower(false,&generation) && changeBacklightPower(true,&generation));
    assert(!early()); fallback=due; assert(changeBacklightPower(true,nullptr));
    assert(claim()==ESTALE); now=fallback; fire(fallback); assert(!off);
    assert(!early()); lidClosed=true; assert(claim()==ESTALE);
    assert(changeBacklightPower(false,nullptr)); lidClosed=false;
    assert(claim()==ESTALE); assert(changeBacklightPower(true,nullptr));
    puts("PASS idle integration: native OFF adoption, PM rollback, real deadline, cancel, lid and FUS failure");
    failOff=1;
    assert(request(2)==EIO && status()==0); levels(2000,2000);
    failOn=2;
    assert(!request(2) && request(0)==EIO && status()==3);
    now=due; fire(due); assert(status()==3);
    now=due; fire(due); assert(status()==0); levels(2000,2000);
    failOn=1;
    assert(!request(2) && request(0)==EIO); power(false);
    now=due; fire(due); assert(status()==0 && off); levels(0,2000);
    power(true);
    failOn=4;
    assert(!request(2) && request(0)==EIO);
    for(int i=0;i<3;i++) { now=due; fire(due); }
    assert(status()==0 && gBlPanelLevelUncertain && request(2)==ENXIO);
    power(false); power(true); levels(2000,2000);
    assert(!locked);
    puts("PASS lock display wake, menu, timeout, ownership, power and I2C recovery");
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "handoff.cpp"
            exe = path.with_suffix(".exe" if os.name == "nt" else ".out")
            path.write_text(src, encoding="utf8")
            cmd = shlex.split(os.getenv("CXX", "c++")) + shlex.split(os.getenv("CXXFLAGS", ""))
            subprocess.run([*cmd, "-std=c++17", "-UNDEBUG", str(path), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
