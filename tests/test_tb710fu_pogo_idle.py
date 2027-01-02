# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise Pogo detach timing, shared key polling and the attached LED path."""
import os, shlex, subprocess, tempfile, unittest
from pathlib import Path

PROBE = Path(__file__).resolve().parents[1] / "package/Tb710fuInput/Tb710fuInputProbe.cpp"
POGO_LED_DIR = PROBE.parent

LED_HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <string.h>

struct IOLock {};
static IOLock gLedLockObj;
static uint64_t gNowNs;
static uint32_t gLockAllocs, gLockCalls, gUnlockCalls;
constexpr uint8_t TB710FU_HID_KEYBOARD_LED_CAPS = 0x02u;

extern "C" {
#include "Tb710fuPogoLed.h"
#include "Tb710fuPogoLed.c"
}

static IOLock *IOLockAlloc() { ++gLockAllocs; return &gLedLockObj; }
static void IOLockFree(IOLock *) {}
static void (*beforeLock)();
static void IOLockLock(IOLock *lock) {
    assert(lock == &gLedLockObj);
    if (beforeLock) {
        auto hook = beforeLock;
        beforeLock = nullptr;
        hook();
    }
    ++gLockCalls;
}
static void IOLockUnlock(IOLock *lock) { assert(lock == &gLedLockObj); ++gUnlockCalls; }

@HELPER@

uint64_t now_ns(void) { return gNowNs; }

int main() {
    uint8_t want = 0u;
    struct tb710fu_pogo_led_status snap;
    tb710fu_pogo_led_init(&gPogoLed);
    gNowNs = 2000000000ull;

    // Initial state takes no lock.
    assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gLockAllocs == 0u);

    // Link refresh arms send; once synced, polling skips the lock.
    pogo_led_note_link_refresh();
    assert(pogo_led_wants_send(&want) && want == 0u);
    pogo_led_note_send(want, 1);
    gLockCalls = gUnlockCalls = 0u;
    for (unsigned i = 0; i < 60000; ++i)
        assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gUnlockCalls == 0u);

    // Racing host change during UART send must not be lost.
    pogo_led_note_link_refresh();
    assert(pogo_led_wants_send(&want) && want == 0u);
    pogo_led_note_host(TB710FU_HID_KEYBOARD_LED_CAPS);
    pogo_led_note_send(want, 1);
    assert(pogo_led_wants_send(&want) && want == 1u);
    pogo_led_note_send(want, 1);
    gLockCalls = gUnlockCalls = 0u;
    assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gUnlockCalls == 0u);

    // Failure keeps the hint armed until a retry succeeds.
    pogo_led_note_host(0u);
    assert(pogo_led_wants_send(&want) && want == 0u);
    pogo_led_note_send(want, 0);
    gLockCalls = gUnlockCalls = 0u;
    assert(pogo_led_wants_send(&want) && want == 0u);
    assert(gLockCalls == 1u && gUnlockCalls == 1u);
    pogo_led_note_send(want, 1);
    gLockCalls = gUnlockCalls = 0u;
    assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gUnlockCalls == 0u);

    // A local toggle can acquire the lock first even when the echo
    // entered note_host earlier. Decide suppression with the lock held.
    beforeLock = pogo_led_note_local_toggle;
    pogo_led_note_host(0u);
    assert(pogo_led_wants_send(&want) && want == 1u);
    pogo_led_note_send(want, 1);
    gLockCalls = gUnlockCalls = 0u;
    assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gUnlockCalls == 0u);

    // Detach/relink reactivates send preserving desired state.
    pogo_led_note_link_lost();
    pogo_led_note_link_refresh();
    assert(pogo_led_wants_send(&want) && want == 1u);
    pogo_led_note_send(want, 1);
    gLockCalls = gUnlockCalls = 0u;
    assert(!pogo_led_wants_send(&want));
    assert(gLockCalls == 0u && gUnlockCalls == 0u);

    // Host update after local toggle window reactivates send.
    gNowNs += TB710FU_POGO_LED_LOCAL_WINDOW_NS;
    pogo_led_note_host(0u);
    assert(pogo_led_wants_send(&want) && want == 0u);
    pogo_led_note_send(want, 1);
    tb710fu_pogo_led_snapshot(&gPogoLed, &snap);
    assert(snap.desired_caps == 0u && snap.applied_caps == 0u);
    assert(snap.link_epoch == 3u && snap.applied_epoch == 3u);
    assert(snap.send_attempts == 8u && snap.send_successes == 7u && snap.send_failures == 1u);
    assert(snap.link_losses == 1u && snap.resends == 2u && snap.system_updates == 4u);
    assert(gLockAllocs == 1u);
}
"""

HARNESS = r"""
#include <cassert>
#include <cstdint>

using event_t = void *;
using kern_return_t = int;
using wait_result_t = int;
using wait_interrupt_t = int;
struct FakeThread {};
using thread_t = FakeThread *;
using thread_continue_t = void (*)(void *, wait_result_t);

constexpr wait_interrupt_t THREAD_UNINT = 0;
constexpr wait_result_t THREAD_WAITING = -1, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1;
constexpr uint32_t NSEC_PER_MSEC = 1000000u;
constexpr thread_continue_t THREAD_CONTINUE_NULL = nullptr;
constexpr uint64_t kMs = 1000000ull;

struct Region { uintptr_t va; };
static struct { Region plugPin; } gPogoState = {{0x1000u}};
static struct { bool releasePending; } gKeyboardState = {};
static uint32_t gKeysReady, gPogoPadEpoch, gPogoLedResyncPending;
static int32_t gPogoEnabled;
static int gStop;
static FakeThread gSelf;
static uint64_t gNow, gNextKey, gAttachAt;
static unsigned gCadence;
static uint32_t gGpio, gMmioReads, gWakes, gSleeps, gLastSleep, gWaits, gLastWait, gClears, gBlocks;
static wait_result_t gWaitRet;
static void (*gOnWait)();
static wait_result_t (*gOnBlock)();

static thread_t current_thread() { return &gSelf; }
static uint32_t rd32(const Region &r, uint32_t off) {
    assert(r.va == gPogoState.plugPin.va && off == 0x0004u); ++gMmioReads; return gGpio;
}
static void IOSleep(unsigned ms) { ++gSleeps; gLastSleep = ms; gNow += ms * kMs; }
static kern_return_t thread_wakeup(event_t event);
static wait_result_t assert_wait_timeout(event_t, wait_interrupt_t, uint32_t, uint32_t);
static kern_return_t clear_wait(thread_t t, wait_result_t res) {
    assert(t == &gSelf && res == THREAD_AWAKENED); ++gClears; return 0;
}
static wait_result_t thread_block(thread_continue_t cont) {
    assert(cont == THREAD_CONTINUE_NULL); ++gBlocks;
    return gOnBlock ? gOnBlock() : THREAD_TIMED_OUT;
}

@HELPER@

static kern_return_t thread_wakeup(event_t event) {
    assert(event == event_t(&gPogoWatching)); ++gWakes; return 0;
}
static wait_result_t assert_wait_timeout(event_t e, wait_interrupt_t intr, uint32_t ms, uint32_t scale) {
    assert(e == event_t(&gPogoWatching) && intr == THREAD_UNINT && scale == NSEC_PER_MSEC);
    ++gWaits; gLastWait = ms; if (gOnWait) gOnWait(); return gWaitRet;
}
static void reset(uint64_t now = 100u * kMs) {
    gStop = 0; gPogoEnabled = 1; gPogoPadEpoch = 7u; gPogoLedResyncPending = 0u;
    gKeysReady = 1u; gKeyboardState.releasePending = 0u;
    gPogoWatching = 0u; gPogoSampleNs = 0u; gNow = now; gGpio = 1u;
    gMmioReads = gWakes = gSleeps = gLastSleep = gWaits = gLastWait = gClears = gBlocks = 0u;
    gWaitRet = THREAD_WAITING; gOnWait = nullptr; gOnBlock = nullptr;
}
static wait_result_t step_keys(bool attach) {
    const uint64_t deadline = gNow + gLastWait * kMs;
    while (gNextKey <= deadline) {
        gNow = gNextKey;
        const bool active = gCadence == 1u || (gCadence == 2u && gNow / kMs % 30u == 0u);
        gNextKey += (active ? 10u : 20u) * kMs;
        if (attach) gGpio = gNow >= gAttachAt ? 0u : 1u;
        pogo_idle_poll(gNow);
        if (!gPogoWatching) return THREAD_AWAKENED;
    }
    gNow = deadline; return THREAD_TIMED_OUT;
}

int main() {
    reset(); pogo_idle_poll(gNow); pogo_idle_wake();
    assert(!gMmioReads && !gWakes && !gPogoSampleNs);
    gPogoWatching = 1u; pogo_idle_poll(gNow);
    assert(gMmioReads == 1u && gPogoSampleNs == gNow && !gWakes && gPogoWatching);
    pogo_idle_poll(gNow + 30u * kMs - 1u);
    assert(gMmioReads == 1u && gPogoSampleNs == gNow);
    gGpio = 0u; pogo_idle_poll(gNow + 30u * kMs);
    assert(gMmioReads == 2u && gPogoSampleNs == gNow + 30u * kMs && gWakes == 1u && !gPogoWatching);
    pogo_idle_poll(gNow + 100u * kMs); pogo_idle_wake();
    assert(gMmioReads == 2u && gWakes == 1u);

    reset(); gKeyboardState.releasePending = 1u; pogo_idle_wait(7u, gNow);
    assert(gSleeps == 1u && gLastSleep == 25u && !gWaits && !gClears && !gBlocks && !gPogoWatching);

    reset(); gPogoSampleNs = gNow; gKeysReady = 0u; pogo_idle_wait(7u, gNow);
    assert(gLastWait == 50u && gBlocks == 1u && !gClears && !gPogoWatching);
    reset(); pogo_idle_wait(7u, gNow); assert(gLastWait == 50u && gBlocks == 1u);
    reset(200u * kMs); gPogoSampleNs = gNow - 60u * kMs - 1u; pogo_idle_wait(7u, gNow);
    assert(gLastWait == 50u && gBlocks == 1u);
    reset(200u * kMs); gPogoSampleNs = gNow + 1u; pogo_idle_wait(7u, gNow);
    assert(gLastWait == 50u && gBlocks == 1u);
    reset(200u * kMs); gPogoSampleNs = gNow - 60u * kMs; pogo_idle_wait(7u, gNow);
    assert(gLastWait == 250u && gBlocks == 1u && !gClears && !gPogoWatching);

    reset(); gWaitRet = THREAD_AWAKENED; gPogoSampleNs = gNow - 30u * kMs;
    gOnWait = []() { gGpio = 0u; pogo_idle_poll(gNow); }; pogo_idle_wait(7u, gNow);
    assert(gWakes == 1u && !gClears && !gBlocks && !gPogoWatching);

    void (*races[])() = {
        []() { gGpio = 0u; pogo_idle_poll(gNow); }, []() { gStop = 1; },
        []() { gPogoEnabled = 0; }, []() { gPogoPadEpoch = 8u; },
        []() { gPogoLedResyncPending = 1u; }, []() { gKeyboardState.releasePending = 1u; },
    };
    for (unsigned i = 0u; i < sizeof(races) / sizeof(races[0]); ++i) {
        reset(); gPogoSampleNs = gNow - 30u * kMs; gOnWait = races[i]; pogo_idle_wait(7u, gNow);
        assert(gWaits == 1u && gClears == 1u && !gBlocks && !gPogoWatching);
        if (i == 0u) assert(gWakes == 1u);
    }

    // 60s detached idle simulation with 20ms key ticks: 50ms fallback once, then 250ms waits.
    reset(1000u * kMs); const uint64_t end = gNow + 60000u * kMs;
    gNextKey = gNow + 20u * kMs; gOnBlock = []() { return step_keys(false); };
    while (gNow < end) pogo_idle_wait(7u, gNow);
    assert(gWaits == 241u && gWaits == gBlocks && !gWakes && !gClears && !gPogoWatching && gPogoSampleNs);

    // If key sampling stalls during a long wait, its next timeout recovers
    // the old detached cadence. An attach during that stall is bounded by it.
    gOnBlock = []() { gNow += gLastWait * kMs; return THREAD_TIMED_OUT; };
    pogo_idle_wait(7u, gNow);
    assert(gLastWait == 250u);
    pogo_idle_wait(7u, gNow);
    assert(gLastWait == 50u);

    for (gCadence = 0; gCadence < 3; ++gCadence)
    for (uint64_t phase = 0u; phase < 250u; ++phase) {
        reset(1000u * kMs); gPogoSampleNs = gNow; gNextKey = gNow + 20u * kMs;
        gAttachAt = gNow + phase * kMs; gOnBlock = []() { return step_keys(true); };
        pogo_idle_wait(7u, gNow);
        assert(gLastWait == 250u && gBlocks == 1u && !gPogoWatching);
        assert(gNow >= gAttachAt && gNow - gAttachAt <= 50u * kMs);
        assert(gWakes == 1u || gNow == 1250u * kMs);
    }
}
"""

class PogoIdleTest(unittest.TestCase):
    def test_pogo_idle_wait_and_poll(self):
        src = PROBE.read_text(encoding="utf-8")
        start = src.index("static uint32_t gPogoWatching;")
        end = src.index("bool keyboard_submit(", start)
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "pogo_idle.cpp"
            source.write_text(HARNESS.replace("@HELPER@", src[start:end]), encoding="utf-8")
            exe = Path(tmp) / ("pogo_idle.exe" if os.name == "nt" else "pogo_idle")
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            cxxflags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*cxx, *cxxflags, "-std=c++17", "-UNDEBUG", "-Wall", "-Wextra",
                            "-Werror", str(source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_pogo_led_fast_path(self):
        src = PROBE.read_text(encoding="utf-8")
        start = src.index("struct tb710fu_pogo_led_state gPogoLed;")
        end = src.index("uint32_t gPogoPadEpoch;", start)
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "pogo_led_fast_path.cpp"
            source.write_text(LED_HARNESS.replace("@HELPER@", src[start:end]), encoding="utf-8")
            exe = Path(tmp) / ("pogo_led_fast_path.exe" if os.name == "nt" else "pogo_led_fast_path")
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            cxxflags = shlex.split(os.environ.get("CXXFLAGS", ""))
            subprocess.run([*cxx, *cxxflags, "-std=c++17", "-UNDEBUG", "-Wall", "-Wextra",
                            "-Werror", "-I", str(POGO_LED_DIR), str(source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    unittest.main()
