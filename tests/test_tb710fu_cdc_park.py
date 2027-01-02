"""Replay the CDC worker/PM/OTG rendezvous at the XNU wait boundaries."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


CDC = Path(__file__).resolve().parents[1] / "package/Tb710fuUsbCdc/CdcXnu.c"


class CdcParkTests(unittest.TestCase):
    def test_worker_and_borrowers(self):
        source = CDC.read_text(encoding="utf-8")

        def part(start, end):
            i = source.index(start)
            return source[i:source.index(end, i)]

        code = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include "CdcDwc3.h"
#include "CdcUsbPower.h"
typedef void *event_t;
enum { THREAD_UNINT, THREAD_WAITING, THREAD_AWAKENED, THREAD_CONTINUE_NULL, NSEC_PER_MSEC };
static uint64_t now, limit;
static unsigned waits, blocks, clears, notifications, poll_wakes;
static unsigned gSmmuSettled = 1, enabled = 1;
struct fixture { struct { void *dma; } controller; };
static struct fixture gCdc;
static int cdc_prepare(struct fixture *x);
static int tb710fu_cdc_owns_display(void) { return enabled; }
static void (*during_wait)(void), (*on_block)(void);
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned ms, int scale, uint64_t *out) {
    assert(scale == NSEC_PER_MSEC); *out = now + ms;
}
static int current_thread(void) { return 1; }
static void clear_wait(int id, int result) { assert(id == 1 && result == THREAD_AWAKENED); ++clears; }
static void thread_wakeup(event_t e);
static int assert_wait(event_t e, int how);
static int assert_wait_deadline(event_t e, int how, uint64_t dl);
static void thread_block(int cont);
""" + part("enum { kCdcHost =", "static void cdc_worker(") + part(
            "int tb710fu_cdc_yield_to_host(void)", "int tb710fu_cdc_usb3_supply("
        ) + part("void tb710fu_cdc_reclaim_from_host(void)", "int tb710fu_cdc_smmu_settled(") + r"""
static void thread_wakeup(event_t e) {
    if (e == &gCdcPollChannel) ++poll_wakes;
    else { assert(e == &gCdcPark); ++notifications; }
}
static void invoke(void (**hook)(void)) {
    if (*hook) { void (*f)(void) = *hook; *hook = 0; f(); }
}
static int assert_wait(event_t e, int how) {
    assert(e == &gCdcPark && how == THREAD_UNINT && ++waits < 32);
    limit = 0; invoke(&during_wait); return THREAD_WAITING;
}
static int assert_wait_deadline(event_t e, int how, uint64_t dl) {
    assert((e == &gCdcPark || e == &gCdcPollChannel) && how == THREAD_UNINT && ++waits < 32);
    limit = dl; invoke(&during_wait); return THREAD_WAITING;
}
static void thread_block(int cont) {
    assert(cont == THREAD_CONTINUE_NULL && ++blocks < 32);
    if (on_block) invoke(&on_block);
    else { assert(limit > now); now = limit; }
}
static void request_host(void) { gCdcPark |= kCdcHost; }
static void parked(void) { gCdcPark |= kCdcParked; }
static void stop(void) { gCdcWorkerStopped = 1; }
static int cdc_prepare(struct fixture *x) {
    assert(!gSmmuSettled && gCdcNeedsPark && !tb710fu_cdc_yield_to_host());
    // A concurrent sleep may exhaust its bounded wait during initial setup.
    tb710fu_cdc_sleep_suspend();
    assert(gCdcPark == kCdcSleep);
    return x->controller.dma != NULL;
}
static void borrow_again(void) {
    assert(limit == 0 && cdc_park_status(kCdcHost) == 1);
    tb710fu_cdc_reclaim_from_host();
    assert(cdc_park_status(kCdcHost) < 0);
    assert(tb710fu_cdc_yield_to_host() && cdc_park_status(kCdcHost) == 1);
    on_block = tb710fu_cdc_reclaim_from_host;
}
static void replace_sleep_with_host(void) {
    assert(limit == 0 && cdc_park_status(kCdcSleep) == 1);
    assert(tb710fu_cdc_yield_to_host());
    tb710fu_cdc_sleep_resume();
    assert(cdc_park_status(kCdcHost) == 1 && !tb710fu_cdc_usb_session());
    on_block = borrow_again;
}
static void retain_sleep(void) {
    assert(limit == 0 && cdc_park_status(kCdcHost) == 1);
    tb710fu_cdc_sleep_suspend();
    tb710fu_cdc_reclaim_from_host();
    assert(cdc_park_status(kCdcSleep) == 1);
    during_wait = tb710fu_cdc_sleep_resume;
}
static void revoke_hint(void) { tb710fu_cdc_detached_hint(0); }
static void cable_bounce(void) { revoke_hint(); tb710fu_cdc_detached_hint(1); }
int main(void) {
    assert(tb710fu_cdc_poll_status() == kCdcPollStarting);
    cdc_poll_phase(kCdcPollNeedProof);
    assert(tb710fu_cdc_poll_status() == kCdcPollNeedProof);
    gCdcPark = kCdcHost | kCdcSleep;
    assert(tb710fu_cdc_poll_status() == kCdcPollHost);
    gCdcPark = kCdcSleep | kCdcParked;
    assert(tb710fu_cdc_poll_status() == kCdcPollSleep);
    gCdcWorkerStopped = 1;
    assert(tb710fu_cdc_poll_status() == kCdcPollStopped);
    gCdcPark = gCdcWorkerStopped = 0;
    gUsbSession = 41;
    // No running worker, startup in progress, or CDC disabled.
    gSmmuSettled = 0;
    assert(!tb710fu_cdc_yield_to_host() && !gCdcPark);
    enabled = 0;
    assert(tb710fu_cdc_yield_to_host() && !waits);
    tb710fu_cdc_reclaim_from_host();
    enabled = gSmmuSettled = gCdcNeedsPark = 1;
    cdc_wait_poll(20, 0);
    assert(now == 20);
    during_wait = request_host;
    cdc_wait_poll(20, 0);
    assert(now == 20 && clears == 1 && !tb710fu_cdc_usb_session());
    // Cancel before and during wait registration. The parked worker
    // must never block after its last owner has already gone.
    tb710fu_cdc_reclaim_from_host();
    cdc_wait_for_reclaim();
    assert(!gCdcPark && blocks == 1);
    request_host();
    during_wait = tb710fu_cdc_reclaim_from_host;
    cdc_wait_for_reclaim();
    assert(!gCdcPark && clears == 2 && blocks == 1);
    // Both ownership orders, an immediate reborrow and a late release.
    gCdcPark = kCdcSleep;
    on_block = replace_sleep_with_host;
    cdc_wait_for_reclaim();
    assert(!gCdcPark && blocks == 4 && tb710fu_cdc_usb_session() == 41);
    request_host();
    on_block = retain_sleep;
    cdc_wait_for_reclaim();
    assert(!gCdcPark && clears == 3 && now == 20);
    // A new borrower waits for a fresh ACK, even during DMA reinitialization.
    during_wait = parked;
    assert(tb710fu_cdc_yield_to_host() && clears == 4);
    tb710fu_cdc_reclaim_from_host();
    assert(cdc_park_state() == kCdcParked);
    cdc_wait_for_reclaim();
    // Timeout remains bounded, a failed yield never grants host access.
    assert(!tb710fu_cdc_yield_to_host() && now == 1020);
    tb710fu_cdc_reclaim_from_host();
    tb710fu_cdc_sleep_suspend();
    assert(now == 1220 && gCdcPark == kCdcSleep);
    tb710fu_cdc_sleep_resume();
    on_block = stop;
    assert(!tb710fu_cdc_yield_to_host() && now == 1220);
    tb710fu_cdc_reclaim_from_host();
    assert(!gCdcPark && notifications && poll_wakes);
    for (unsigned ready = 0; ready <= 1; ++ready) {
        gSmmuSettled = gCdcWorkerStopped = gCdcNeedsPark = 0;
        gCdc.controller.dma = ready ? &gCdc : NULL;
        const unsigned before = notifications;
        assert(cdc_prepare_worker() == (int)ready);
        assert(gSmmuSettled && gCdcWorkerStopped == !ready && gCdcNeedsPark == ready);
        if (ready) {
            during_wait = tb710fu_cdc_sleep_resume;
            cdc_wait_for_reclaim();
        } else {
            assert(notifications == before + 1);
            tb710fu_cdc_sleep_resume();
        }
        assert(!gCdcPark);
    }
    tb710fu_cdc_detached_hint(1);
    const unsigned cable = gCdcCableEpoch, prev = clears, old = poll_wakes;
    tb710fu_cdc_detached_hint(1);
    assert((cable & 1u) && cable == gCdcCableEpoch);
    cdc_wait_poll(40, cable);
    assert(tb710fu_cdc_dark_waits() == 1);
    revoke_hint();
    cdc_wait_poll(40, cable);
    assert(clears == prev + 1 && poll_wakes == old + 1);
    tb710fu_cdc_detached_hint(1);
    during_wait = cable_bounce;
    cdc_wait_poll(40, gCdcCableEpoch);
    assert(clears == prev + 2 && poll_wakes == old + 2 && (gCdcCableEpoch & 1u));
    assert(tb710fu_cdc_dark_waits() == 1);
    on_block = revoke_hint;
    cdc_wait_poll(40, gCdcCableEpoch);
    assert(poll_wakes == old + 3 && tb710fu_cdc_dark_waits() == 2);
    tb710fu_cdc_detached_hint(1);
    const unsigned lit_cable = gCdcCableEpoch;
    const uint64_t before_lit = now;
    cdc_wait_poll(TB710FU_CDC_LIT_DETACHED_MS, lit_cable);
    assert(now == before_lit + 32 && tb710fu_cdc_dark_waits() == 2);
    revoke_hint();
    cdc_wait_poll(TB710FU_CDC_LIT_DETACHED_MS, lit_cable);
    assert(clears == prev + 3 && poll_wakes == old + 4 && tb710fu_cdc_dark_waits() == 2);
    tb710fu_cdc_detached_hint(1);
    during_wait = cable_bounce;
    cdc_wait_poll(TB710FU_CDC_LIT_DETACHED_MS, gCdcCableEpoch);
    assert(clears == prev + 4 && poll_wakes == old + 5 && (gCdcCableEpoch & 1u));
    assert(tb710fu_cdc_dark_waits() == 2);
    on_block = revoke_hint;
    cdc_wait_poll(TB710FU_CDC_LIT_DETACHED_MS, gCdcCableEpoch);
    assert(poll_wakes == old + 6 && tb710fu_cdc_dark_waits() == 2);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "park.c"
            src.write_text(code, encoding="utf-8")
            exe = src.with_suffix(".exe")
            compiler = shlex.split(os.environ.get("CC", "cc"))
            flags = shlex.split(os.environ.get("CFLAGS", ""))
            subprocess.run([*compiler, *flags, "-std=c11", "-UNDEBUG", "-Wall", "-Wextra",
                            "-Werror", "-I", str(CDC.parent), str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
