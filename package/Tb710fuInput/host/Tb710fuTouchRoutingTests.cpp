// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuTouchRouting.h"
#include "Tb710fuNvt.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace opd2515_touch;
using namespace tb_touch;

struct Panel {
    TouchGestureEngine engine;
    Routing routing{};
    tb710fu_track_point p[slots]{};
    opd2515_kbd::KbdDirectRect main{}, mini{};
    uint32_t mode = kModeTouch;

    Panel() {
        initGestureEngine(engine);
        for (unsigned i = 0; i < slots; ++i)
            p[i] = {uint8_t(i + 1), 450 + int(i) * 160, 850, 1};
    }
    Frame at(unsigned ms, unsigned n) {
        return routing.route(engine, mode, ms, p, n, main, mini);
    }
};

static void nativeFive() {
    Panel t;
    t.p[4] = {5, 2540, 1490, 1}; // adding a distant point is not a swipe or spread
    for (unsigned n = 1; n <= 5; ++n) {
        const auto frame = t.at(100 + n * 10, n);
        assert(frame.count == n && frame.gesture.keyAction == kGestKeyNone);
        assert(!frame.cancelOutside);
    }
    assert(t.at(640, 5).count == 5);
    for (int n = 4; n >= 0; --n) {
        const auto frame = t.at(800 - 10 * n, n);
        assert(frame.count == unsigned(n) && !frame.cancelOutside);
        assert(frame.gesture.keyAction == kGestKeyNone);
    }
    assert(t.at(900, 6).count == 6 && t.routing.overflow);
    assert(t.at(920, 5).count == 5);
    assert(t.at(940, 0).gesture.keyAction == kGestKeyNone && !t.routing.overflow);
    assert(t.at(960, 5).count == 5);
    auto tap = t.at(1000, 0);
    assert(tap.gesture.keyAction == kGestKeyToggleKeyboard && tap.cancelOutside);
    t.p[0].id = 10;
    t.p[1].id = 0;
    t.p[2].id = 10;
    t.p[3].id = 11;
    assert(t.at(1050, 4).mask == bit(10));
}

static void mixed(uint32_t mode) {
    Panel t;
    t.mode = mode;
    t.main = {200, 1300, 2200, 1990};
    t.mini = {2250, 1100, 3100, 1470};
    for (unsigned i = 0; i < 5; ++i) t.p[i].y = 1700;
    t.p[5] = {6, 2300, 1150, 1};
    const unsigned n = (mode == kModeTouch || mode == kModeBoth) ? 10u : 6u;
    auto first = t.at(50, 10);
    assert(first.keys == 0x3fu && first.count == n);
    t.p[1].y = 300;
    t.p[5].x = 810;
    t.main = {200, 700, 2200, 1990}; // panel grows over active non-keyboard fingers
    auto slide = t.at(60, 10);
    assert(slide.keys == first.keys && slide.count == n);
    t.main = {};
    t.mini = {};
    assert(t.at(80, 6).keys == first.keys);
    assert(t.at(120, 10).keys == first.keys);
    auto second = t.at(160, 6);
    assert(second.count == 6 && second.keys == first.keys);
    assert(second.gesture.keyAction == kGestKeyToggleMode);
    if (mode == kModeTouch) assert(second.cancelOutside);
    assert(!t.at(180, 0).count);
    assert(t.at(200, 1).keys == 0);
}

static void pointer() {
    for (unsigned r = 0; r < 4; ++r) {
        Panel t;
        t.mode = kModeMouse;
        t.engine.cfg.displayRotation = uint8_t(r);
        t.engine.cfg.enableEdgeFilter = false;
        t.main = {100, 1400, 1700, 1999};
        t.p[0] = {10, 700, 1500, 1};
        t.p[1] = {8, 0, 0, 1};
        auto f = t.at(50, 2);
        assert(f.mask == bit(10) && f.keys == bit(10) && !f.cursor.chord && f.cursor.id == 8);
        assert(f.cursor.x == (r == 1 || r == 2 ? 32767 : 0));
        assert(f.cursor.y == (r == 2 || r == 3 ? 32767 : 0));
        t.p[1].x = 500; t.p[1].y = 1500; // owner cannot change during a drag
        f = t.at(58, 2);
        assert(f.cursor.id == 8 && f.keys == bit(10) && f.count == 1);
        t.routing.reset(true);
        assert(!t.at(66, 2).cursor.id);
        assert(!t.at(74, 0).cursor.id);
        t.mode = kModeBoth;
        f = t.at(82, 2);
        assert(!f.cursor.id && f.count == 2 && f.keys == (bit(8) | bit(10)));
        t.at(90, 0);
        t.p[1].y = 500;
        f = t.at(98, 2);
        assert(f.cursor.id == 8 && f.keys == bit(10) && f.count == 2);
    }
    Panel t;
    t.mode = kModeMouse;
    Absolute a{};
    unsigned actions[32] = {}, n = 0;
    bool reject = false;
    auto send = [&](PointerAction action, uint16_t, uint16_t) {
        actions[n++] = unsigned(action);
        return !reject;
    };
    a.update(t.at(10, 1).cursor, send);
    assert(n == 2 && actions[0] == Hover && actions[1] == Press && a.held.id == 1);
    a.update(t.at(12, 1).cursor, send);
    assert(n == 2); // stationary
    t.p[0].x += 28;
    reject = true;
    a.update(t.at(14, 1).cursor, send);
    reject = false;
    a.update(t.at(16, 1).cursor, send);
    assert(n == 4 && actions[2] == Drag && actions[3] == Drag);
    reject = true;
    a.update(t.at(18, 0).cursor, send);
    assert(a.pending && actions[4] == Lift);
    a.update(t.at(20, 1).cursor, send);
    assert(n == 6 && actions[5] == Lift);
    reject = false;
    a.update(t.at(22, 1).cursor, send);
    assert(n == 9 && actions[6] == Lift && actions[7] == Hover && actions[8] == Press);
    a.update(t.at(24, 4).cursor, send);
    a.update(t.at(26, 1).cursor, send);
    assert(n == 10 && actions[9] == Lift && a.wait && !a.held.id);
    a.update(t.at(28, 0).cursor, send);
    a.update(t.at(30, 1).cursor, send);
    assert(n == 12 && a.held.id == 1);
    t.p[0].id = 9;
    a.update(t.at(32, 1).cursor, send);
    assert(!a.held.id && a.wait && actions[12] == Lift);
    a.update(t.at(34, 0).cursor, send);
    a.update(t.at(36, 1).cursor, send);
    assert(a.held.id == 9);
    assert(a.release(false, send) && !a.held.id && actions[15] == Lift);
    Control c{defaultGestureConfig(), kModeMouse, 8};
    assert(c.toggle(8) && c.mode == kModeTrackpad && c.toggle(9) && c.mode == kModeTouch);
}

static void takeover() {
    Panel t;
    t.mode = kModeTrackpad;
    t.engine.cfg.enableThreeFingerDrag = true;
    t.at(40, 3);
    for (unsigned j = 1; j <= 6; ++j) {
        for (unsigned i = 0; i < 3; ++i) t.p[i].x += 20;
        t.at(40 + j * 8, 3);
    }
    assert(t.engine.threeDragging && (t.engine.heldButtons & 1u));
    auto fourth = t.at(100, 4).gesture;
    assert(fourth.emitTrackpad && !fourth.buttons && fourth.keyAction == kGestKeyNone);
    assert(!t.engine.threeDragging && !t.engine.heldButtons);
    assert(t.at(110, 3).gesture.keyAction == kGestKeyNone);
    assert(t.at(125, 0).gesture.keyAction == kGestKeyNone);
    assert(!t.engine.lastFourTapUpMs && !t.engine.heldButtons);
}

static void penPalmContinuation() {
    Panel t;
    t.mode = kModeTrackpad;
    t.main = {200, 1300, 2200, 1990};
    t.p[0] = {10, 610, 1510, 1};
    t.p[1] = {1, 800, 850, 1};
    t.p[2] = {6, 920, 1700, 1};
    PenPalmGuard guard{};
    assert(!guard.update(90, false));
    assert(guard.filter(t.p, 2) == 2);
    t.engine.lastTapUpMs = t.engine.lastTwoTapUpMs = t.engine.lastFourTapUpMs = 99;
    guard.lastSampleNs = 100;
    assert(guard.update(100, false)); // valid pen, first HID submission rejected
    resetGestureSession(t.engine);
    assert(!t.engine.lastTapUpMs && !t.engine.lastTwoTapUpMs && !t.engine.lastFourTapUpMs);
    assert(guard.filter(t.p, 2) == 0);
    assert(!guard.update(120, true));
    assert(!guard.update(150000099, false));
    assert(guard.filter(t.p, 2) == 0 && guard.blocking);
    assert(!guard.update(150000100, false) && !guard.blocking);
    // Both the old key and old pointer stay hidden. A new key works immediately.
    const unsigned n = guard.filter(t.p, 3);
    assert(n == 1 && t.p[0].id == 6 && t.at(151, n).keys == bit(6));
    t.p[1] = {10, 610, 1510, 1};
    assert(guard.filter(t.p, 2) == 1 && guard.ignored == bit(10));
    t.p[2] = {1, 800, 850, 1};
    assert(guard.filter(t.p, 3) == 2 && t.p[1].id == 1);
    assert(!guard.filter(t.p, 0) && !guard.ignored);
    t.p[0].id = 10;
    assert(guard.filter(t.p, 1) == 1); // ID 10 is reusable only after lift
    guard.lastSampleNs = 180000000;
    assert(guard.update(180000000, true));
    assert(!guard.filter(t.p, 1));
    guard = {}; // display-off or controller reload starts a new ID epoch
    assert(guard.filter(t.p, 1) == 1);
}

static void penHandoff() {
    // No prior hover. Let the old button lift fail either transiently
    // or until a later sample. Gestures are cleared once on entry.
    for (unsigned reject : {0u, 1u, 2u, 3u}) {
        PenPalmGuard palm{};
        Buttons pad{1, 0};
        unsigned calls = 0, resets = 0;
        auto release = [&](bool entering) {
            if (entering) ++resets;
            return pad.submit(0, [&](uint8_t buttons, bool) {
                assert(!buttons && pad.held == 1);
                return ++calls > reject;
            });
        };
        const bool ready = palm.acquire(50, release);
        assert(ready == (reject < 2) && palm.blocking && !!pad.held == !ready);
        assert(palm.pendingHandoff == !ready);
        assert(palm.acquire(100, release) && !pad.held && !pad.release && !palm.pendingHandoff);
        assert(palm.acquire(120, release) && calls == reject + 1 && resets == 1);
        assert(!palm.update(150000120, false) && !palm.blocking);
    }
    PenPalmGuard blocked{};
    assert(!blocked.acquire(80, [](bool) { return false; }));
    assert(blocked.pendingHandoff && blocked.blocking);
    assert(!blocked.update(150000080, false) && !blocked.pendingHandoff && !blocked.blocking);
}

static void replacementAndPinch() {
    for (auto mode : {kModeTouch, kModeBoth}) {
        for (bool staggered : {false, true}) {
            Panel t;
            t.mode = mode;
            t.at(100, 3);
            if (staggered) t.at(108, 2);
            else t.p[2].id = 10;
            t.p[2].x = 2100;
            const Frame replaced = t.at(116, 3);
            assert(replaced.count == 3 && replaced.gesture.keyAction == kGestKeyNone);
            // Reordered slots still belong to the new set. A real spread
            // is one Paste, and cannot also become a four-finger tap.
            const auto tmp = t.p[0];
            t.p[0] = t.p[1];
            t.p[1] = tmp;
            t.p[1].x -= 180;
            t.p[2].x += 180;
            assert(t.at(125, 3).gesture.keyAction == kGestKeyPaste);
            assert(t.at(135, 4).cancelOutside);
            assert(t.at(150, 0).gesture.keyAction == kGestKeyNone);
            assert(!t.engine.lastFourTapUpMs && t.engine.stats.directEditGestures == 1);
        }
    }
    for (bool drag : {false, true}) {
        Panel t;
        t.mode = kModeTrackpad;
        t.engine.cfg.enableThreeFingerDrag = drag;
        t.at(100, 3);
        t.p[2] = {10, 2250, 850, 1};
        for (unsigned ms : {110u, 120u, 140u}) {
            const auto f = t.at(ms, 3);
            assert(!f.gesture.emitTrackpad && f.gesture.keyAction == kGestKeyNone);
        }
        assert(t.at(160, 0).gesture.keyAction == kGestKeyNone);
        assert(!t.engine.heldButtons && !t.engine.stats.lookups);
    }
    Panel t;
    t.mode = kModeTrackpad;
    t.at(100, 2);
    t.p[1] = {10, 2100, 850, 1};
    t.at(110, 2);
    assert(t.at(120, 2).gesture.keyAction == kGestKeyNone);
    assert(!t.at(130, 0).gesture.buttons && !t.engine.lastTwoTapUpMs);
    t.at(150, 2);
    t.p[0].x -= 80;
    t.p[1].x += 80;
    assert(t.at(170, 2).gesture.keyAction == kGestKeyZoomIn);
    t.at(180, 1);
    assert(!t.at(190, 0).gesture.buttons && !t.engine.lastTwoTapUpMs);
    // Alternate which hand lifts last, with one stationary residual frame.
    t.at(250, 2);
    t.at(260, 1);
    t.at(270, 1);
    assert(t.at(280, 0).gesture.buttons == 2);
    t.at(370, 2);
    t.p[0] = t.p[1];
    t.at(380, 1);
    t.at(390, 1);
    assert(t.at(400, 0).gesture.keyAction == kGestKeySmartZoom);
    t.p[1] = {1, 1320, 850, 1};
    t.at(460, 2);
    t.at(470, 1);
    t.p[0].x -= 200;
    t.at(480, 1);
    assert(!t.at(490, 0).gesture.buttons && !t.engine.lastTwoTapUpMs);
}

static void rejectedRelease() {
    Panel t;
    t.p[0].id = 10;
    t.main = {400, 700, 550, 1100};
    History h{};
    const auto initial = t.at(100, 3);
    auto accept = [](const auto *, unsigned, unsigned, bool) { return true; };
    assert(h.publish(initial, accept));
    assert(h.keys == bit(10));
    const auto oldX = h.accepted[1].x;
    Frame empty{};
    empty.cancelOutside = true;
    auto check = [&](const auto *p, unsigned n, unsigned down, bool change) {
        assert(change && n == 3u && !down && p[0].id == 10 && !p[0].active);
        assert(p[1].id == 2 && p[1].active == TB710FU_TOUCH_CANCELLED && p[1].x == oldX);
        assert(p[2].active == TB710FU_TOUCH_CANCELLED);
        return false;
    };
    assert(!h.publish(empty, check));
    assert(h.count == 3 && h.pendingUp == initial.mask && h.pendingCancel == (bit(2) | bit(3)));
    empty.cancelAll = true;
    assert(!h.publish(empty, check)); // a late cancel cannot turn a valid up into a cancel
    const auto next = t.at(200, 2);
    unsigned calls = 0;
    assert(h.publish(next, [&](const auto *p, unsigned n, unsigned down, bool change) {
        if (!calls++) return !check(p, n, down, change);
        assert(n == 2 && down == n && p[0].active == 1 && p[1].active == 1 && change);
        return true;
    }));
    assert(calls == 2 && h.count == 2 && !h.pendingUp);
    auto reject = [](const auto *, unsigned, unsigned, bool) { return false; };
    const auto before = h.accepted[0].x;
    t.p[0].x += 100;
    assert(!h.publish(t.at(220, 2), reject));
    assert(before == h.accepted[0].x);
    assert(h.publish(empty, accept) && !h.count);
    assert(!h.publish(initial, reject) && !h.count); // no phantom up for rejected downs
}

static void tapTravel() {
    for (auto mode : {kModeTouch, kModeTrackpad}) for (unsigned rot = 0; rot < 4; ++rot)
        for (unsigned peak : {4u, 5u}) for (bool tail : {false, true}) for (int extra : {0, 1}) {
            Panel t;
            t.mode = mode;
            t.engine.cfg.displayRotation = uint8_t(rot);
            t.p[0].id = 10;
            if (peak == 4) {
                t.at(50, 4);
                assert(t.at(80, 0).gesture.keyAction == kGestKeyNone);
            }
            t.at(120, 4);
            t.p[4].x = 2000;
            t.at(130, peak);
            // Reordering the sensor array alone cannot change finger travel.
            const auto tmp = t.p[0]; t.p[0] = t.p[1]; t.p[1] = tmp;
            const int distance = (peak == 4 ? 60 : 55) + extra;
            t.p[0].y += distance;
            t.p[1].y -= distance;
            const auto frame = t.at(145, tail ? 1u : peak);
            if (extra) assert(!frame.deferUp);
            // Coming back must not erase a previous excursion.
            t.p[0].y -= distance;
            t.p[1].y += distance;
            t.at(160, tail ? 1u : peak);
            const auto last = t.at(180, 0);
            assert(last.gesture.keyAction == (extra ? kGestKeyNone :
                   (peak == 4 ? kGestKeyToggleMode : kGestKeyToggleKeyboard)));
            if (extra) assert(!last.cancelOutside && !t.engine.lastFourTapUpMs);
        }
}

static void staggered() {
    auto accept = [](const auto *, unsigned, unsigned, bool) { return true; };
    for (unsigned peak : {4u, 5u}) {
        Panel t;
        History h{};
        if (peak == 4) {
            assert(h.publish(t.at(50, 4), accept));
            assert(h.publish(t.at(70, 1), accept) && h.count == 1);
            assert(h.publish(t.at(90, 0), accept) && !h.count);
        }
        assert(h.publish(t.at(110, peak), accept) && h.count == peak);
        assert(h.publish(t.at(130, peak-1), accept) && h.count == peak);
        assert(h.publish(t.at(140, 1), accept) && h.count == peak);
        const auto last = t.at(155, 0);
        assert(last.gesture.keyAction == (peak == 4 ? kGestKeyToggleMode : kGestKeyToggleKeyboard));
        assert(h.publish(last, [&](const auto *p, unsigned n, unsigned down, bool changed) {
            assert(changed && !down && n == peak);
            for (unsigned i = 0; i < peak; ++i) assert(p[i].active == TB710FU_TOUCH_CANCELLED);
            return true;
        }));
    }

    Panel t;
    History h{};
    assert(h.publish(t.at(10, 5), accept) && h.count == 5);
    assert(h.publish(t.at(80, 3), accept) && h.count == 5);
    assert(h.publish(t.at(331, 3), [](const auto *p, unsigned n, unsigned down, bool) {
        return n == 5 && down == 3 && p[3].active == 0 && p[4].active == 0;
    })); // tap timed out, deliver ordinary ups
    assert(h.publish(t.at(350, 0), accept) && !h.count);

    assert(h.publish(t.at(400, 5), accept));
    assert(h.publish(t.at(420, 4), accept) && h.count == 5);
    t.main = {1000, 800, 1150, 950}; // the fifth ID is now a key
    const auto reuse = t.at(435, 5);
    assert(reuse.releaseFirst == bit(5) && reuse.keys == bit(5));
    unsigned calls = 0;
    assert(h.publish(reuse, [&](const auto *p, unsigned n, unsigned down, bool) {
        assert(n == 5 && p[4].id == 5);
        return !calls++ ? (down == 4 && p[4].active == 0) : (down == 5 && p[4].active == 1);
    }));
    assert(calls == 2 && t.at(450, 0).gesture.keyAction == kGestKeyNone);
}

static void edgeDuringDrag() {
    Panel t;
    t.mode = kModeTrackpad;
    t.engine.cfg.enableDragLock = false;
    t.engine.cfg.enableEdgeFilter = true;
    t.engine.cfg.edgeMarginPx = 38;
    t.p[1] = {2, 1, 600, 1};
    t.at(100, 1);
    assert(t.at(135, 0).gesture.buttons == 1);
    t.at(170, 1);
    assert(t.engine.tapDragging);
    t.at(180, 2);
    t.p[0] = t.p[1];
    auto lift = t.at(190, 1);
    assert(lift.gesture.emitTrackpad && !lift.gesture.buttons);
    assert(!t.engine.tapDragging && !t.engine.heldButtons);
    t.at(200, 0);
    assert(!t.engine.pulseButton && !t.engine.heldButtons);
    // A pulse expiring while the only physical contact is a grip still
    // has to reach IOHID, even if there was no trackpad movement.
    t.engine.pulseButton = 2u;
    t.engine.pulseReleaseMs = 205;
    auto expired = t.at(210, 1).gesture;
    assert(expired.emitTrackpad && !expired.buttons);
}

static void retryButtons() {
    tb_touch::Buttons b{};
    unsigned n = 0;
    bool accepted = true;
    auto send = [&](uint8_t state, bool motion) {
        if (!motion) assert(state == 0 || state == 2);
        n++;
        return accepted;
    };
    assert(b.submit(1, send));
    accepted = false;
    assert(!b.submit(0, send) && b.held == 1 && b.release == 1);
    assert(!b.submit(1, send) && n == 3); // retry release, refuse overlapping click
    accepted = true;
    assert(b.submit(1, send) && n == 5 && !b.release);
    assert(b.submit(3, send));
    accepted = false;
    assert(!b.submit(2, send) && b.release == 1);
    accepted = true;
    assert(b.flush(send) && b.held == 2 && n == 8);
    assert(b.flush(send) && n == 8);
    assert(b.submit(0, send) && !b.held);
}

static void config() {
    Panel t;
    t.at(20, 3);
    t.routing.reset(true);
    t.routing.reset(true);
    assert(t.at(25, 4).mask == bit(4));
    assert(t.at(30, 2).count == 0);
    assert(!t.at(40, 0).count);
    assert(t.at(50, 1).count == 1);
    Control c{defaultGestureConfig(), kModeTouch, 1};
    auto cfg = c.cfg;
    cfg.displayRotation = 3;
    cfg.enableTapToClick = !cfg.enableTapToClick;
    uint8_t pkt[kTouchCtrlReportLen];
    encodeTouchControlReport(kModeTrackpad, 80, cfg, kCtrlApplyMode | kCtrlApplyRotation, pkt);
    assert(c.request(pkt) && c.modeSeq == 2 && c.cfg.displayRotation == 3);
    assert(c.cfg.enableTapToClick != cfg.enableTapToClick);
    assert(c.request(pkt) && c.modeSeq == 2 && !c.toggle(1));
    assert(c.mode == kModeTrackpad && c.toggle(2) && c.mode == kModeTouch);
    pkt[3] ^= 0x80;
    assert(!c.request(pkt) && c.modeSeq == 3 && c.cfg.displayRotation == 3);
    cfg.displayRotation = 0;
    encodeTouchControlReport(0, 0, cfg, kCtrlApplyConfig, pkt);
    assert(c.request(pkt) && c.cfg.displayRotation == 3 && c.cfg.enableTapToClick == cfg.enableTapToClick);
}

static void wakeHealth() {
    using W = Tb710fuNvtWakeHealth;
    W w{};
    assert(!w.due(1000000000, false));
    assert(W::classify(false, 0, 0, 0) == W::Unknown);
    assert(W::classify(true, 0, 0, 0) == W::Invalid);
    assert(W::classify(true, 0xff, 0xff, 0xff) == W::Invalid);
    assert(W::classify(true, 0xa1, 0, 0) == W::Inconclusive);
    assert(W::classify(true, 0xa1, 0x45, 0xba) == W::Ready);
    w.arm(0, 7);
    assert(!w.due(219999999, false) && w.due(220000000, false));
    assert(!w.observe(220000000, W::Ready) && !w.due(500000000, false));
    w.arm(0, 7);
    assert(!w.due(1000, true) && !w.due(220000000, false));
    w.arm(0, 7);
    assert(!w.observe(220000000, W::Invalid));
    assert(!w.observe(300000000, W::Unknown));
    assert(!w.observe(380000000, W::Invalid));
    assert(!w.observe(460000000, W::Invalid) && !w.remaining);
    w.arm(0, 7);
    assert(w.progress(W::Ready, false, 7, true, true, false, 0) == W::Ready);
    assert(w.progress(W::Ready, true, 8, true, true, false, 0) == W::Ready);
    assert(w.progress(W::Ready, true, 7, false, true, false, 0) == W::Inconclusive);
    assert(w.progress(W::Ready, true, 7, true, false, false, 0) == W::Inconclusive);
    assert(w.progress(W::Ready, true, 7, true, false, true, 12) == W::Stalled);
    assert(w.progress(W::Ready, true, 7, true, false, true, 13) == W::Ready);
    for (auto reason : {W::Invalid, W::Stalled}) {
        w.arm(0, 7);
        for (unsigned i = 0; i != 4; ++i) {
            auto status = reason == W::Stalled ?
                w.progress(W::Ready, true, 7, true, true, false, 0) : reason;
            assert(w.observe(220000000 + i * 80000000, status) == (i == 2));
        }
    }
}

int main() {
    wakeHealth();
    nativeFive();
    mixed(kModeTouch);
    mixed(kModeTrackpad);
    mixed(kModeMouse);
    mixed(kModeBoth);
    pointer();
    takeover();
    penPalmContinuation();
    penHandoff();
    replacementAndPinch();
    rejectedRelease();
    tapTravel();
    staggered();
    edgeDuringDrag();
    retryButtons();
    config();
    puts("PASS NT36532 routing: native 5, absolute/dual, 6+4 mixed, takeover, slot reuse, rejection and mode transitions");
}
