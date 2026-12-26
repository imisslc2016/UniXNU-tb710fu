// SPDX-License-Identifier: BSD-2-Clause-Patent
// Frame-boundary ownership and HID transitions shared by the NT36532
// worker and the host suite. No locks, callbacks or device I/O during routing.
#pragma once
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
extern "C" {
#include "Tb710fuHid.h"
#include "Tb710fuTracker.h"
}

namespace tb_touch {
constexpr unsigned slots = TB710FU_HID_TOUCH_MAX_CONTACTS;
static_assert(slots == TB710FU_TRACK_SLOTS && slots == opd2515_kbd::kMaxTouchSlots &&
              slots == opd2515_touch::kSensorIdSlots && slots < 32, "NT36532 slot layout");

inline uint32_t bit(unsigned id) {
    return (id && id <= slots) ? (1u << (id - 1u)) : 0u;
}

// NT36532 sends stable 1..10 contact IDs in the same frame as the pen.
// A hand resting on the panel may outlive the pen's proximity timeout.
// Never synthesize a fresh finger-down for that hand, even over a key.
struct PenPalmGuard {
    uint64_t lastSampleNs;
    uint32_t ignored;
    bool blocking, pendingHandoff;

    bool update(uint64_t nowNs, bool active) {
        const bool wasBlocking = blocking;
        blocking = active || (lastSampleNs && nowNs - lastSampleNs < 150000000ull);
        if (!blocking) {
            lastSampleNs = 0;
            pendingHandoff = false;
        }
        return blocking && !wasBlocking;
    }

    // The first physical sample can already contain a tip down. Finish
    // accepted finger reports before allowing the pen to own button 1.
    template <typename Release>
    bool acquire(uint64_t sampleNs, Release release) {
        lastSampleNs = sampleNs;
        const bool entering = update(sampleNs, true);
        if (entering || pendingHandoff) {
            pendingHandoff = !release(entering);
            // One bounded retry preserves a single-frame tap on a transient
            // refusal. Never replay a past tip on a later hover or release.
            if (pendingHandoff) pendingHandoff = !release(false);
        }
        return !pendingHandoff;
    }

    template <typename Point>
    unsigned filter(Point *points, unsigned count) {
        if (!blocking && !ignored) return count;
        uint32_t present = 0;
        unsigned written = 0;
        for (unsigned n = 0; n < count; ++n) {
            const uint32_t id = bit(points[n].id);
            present |= id;
            if (!blocking && !(ignored & id)) {
                if (written != n) points[written] = points[n];
                ++written;
            }
        }
        ignored = blocking ? present : (ignored & present);
        return written;
    }
};

inline uint16_t normalized(int32_t value, uint32_t maxValue) {
    if (value <= 0) return 0;
    if (uint32_t(value) >= maxValue) return TB710FU_HID_TOUCH_NORM_MAX;
    return uint16_t((uint32_t(value) * TB710FU_HID_TOUCH_NORM_MAX) / maxValue);
}

// Report 6 reads the most recently requested settings. The polling thread
// takes a consistent copy under the same lock, then applies it outside it.
struct Control {
    opd2515_touch::GestureConfig cfg;
    uint32_t mode, modeSeq;

    bool request(const uint8_t *packet) {
        using namespace opd2515_touch;
        TouchControlDecoded decoded = {};
        if (!decodeTouchControlReport(packet, cfg, decoded)) return false;
        if (decoded.applyMask & (kCtrlApplyConfig | kCtrlApplyRotation)) cfg = decoded.cfg;
        if ((decoded.applyMask & kCtrlApplyMode) && mode != decoded.mode) {
            mode = decoded.mode;
            ++modeSeq;
        }
        return true;
    }

    bool toggle(uint32_t seen) {
        if (seen != modeSeq) return false; // a newer explicit request wins
        mode = mode == opd2515_touch::kModeTrackpad ? opd2515_touch::kModeTouch
                                                   : opd2515_touch::kModeTrackpad;
        ++modeSeq;
        return true;
    }
};

inline bool needsPointer(uint32_t mode) {
    return mode == opd2515_touch::kModeMouse || mode == opd2515_touch::kModeBoth;
}

struct Cursor {
    uint16_t x, y;
    uint8_t id;
    bool chord;
};

enum PointerAction { Hover, Press, Drag, Lift };

// The touch thread is the sole owner. Rejected releases must precede
// the next click, even if the controller immediately recycles an ID.
struct Absolute {
    Cursor held;
    bool wait, pending;

    template <typename Send>
    bool release(bool untilLift, Send send) {
        wait = untilLift;
        if (held.id && !send(Lift, held.x, held.y)) {
            pending = true;
            return false;
        }
        held = {};
        pending = false;
        return true;
    }

    template <typename Send>
    void update(Cursor p, Send send) {
        if (pending && !release(wait, send)) return;
        if (p.chord || !p.id || (held.id && held.id != p.id)) {
            release(p.chord || p.id, send);
            return;
        }
        if (wait) return;
        if (!held.id) {
            if (send(Hover, p.x, p.y) && send(Press, p.x, p.y)) held = p;
        } else if ((held.x != p.x || held.y != p.y) && send(Drag, p.x, p.y)) {
            held = p;
        }
    }
};

struct Frame {
    Cursor cursor;
    tb710fu_hid_contact contacts[slots];
    unsigned count;
    uint32_t mask, keys, deferUp, releaseFirst;
    bool cancelOutside, cancelAll;
    opd2515_touch::GestureOutput gesture;

    void append(const tb710fu_track_point &p, bool keyboard) {
        const uint32_t id = bit(p.id);
        if (!id || (mask & id) || count >= slots) return;
        mask |= id;
        if (keyboard) keys |= id;
        contacts[count++] = {p.id, 1, normalized(p.x, TB710FU_HID_TOUCH_LOGICAL_X),
                                     normalized(p.y, TB710FU_HID_TOUCH_LOGICAL_Y)};
    }
};

struct Routing {
    opd2515_kbd::KbdTouchSplitState split;
    uint32_t held, blocked, lastOutside, delayed;
    bool overflow, claimed;

    void reset(bool waitForLift) {
        opd2515_kbd::resetKbdTouchSplitContacts(split);
        blocked = waitForLift ? blocked | held : 0;
        held = lastOutside = delayed = 0;
        overflow = claimed = false;
    }

    Frame route(opd2515_touch::TouchGestureEngine &engine, uint32_t mode, uint32_t now,
                const tb710fu_track_point *points, unsigned count,
                opd2515_kbd::KbdDirectRect primary, opd2515_kbd::KbdDirectRect secondary) {
        Frame frame = {};
        int32_t xs[slots], ys[slots], ids[slots], ws[slots];
        unsigned n = 0;
        held = 0;
        for (unsigned i = 0; i < count && i < slots; ++i) {
            const auto &p = points[i];
            const uint32_t id = bit(p.id);
            if (!id || (held & id)) continue;
            held |= id;
            if (blocked & id) continue;
            xs[n] = p.x;
            ys[n] = p.y;
            ids[n] = p.id;
            ws[n++] = p.pressure;
        }
        blocked &= held;
        const auto r = opd2515_kbd::splitTrackpadTouchesForDirectRects(
            split, primary, secondary, n, xs, ys, ids, ws);
        const bool trackpad = mode == opd2515_touch::kModeTrackpad;
        const bool direct = mode == opd2515_touch::kModeTouch || mode == opd2515_touch::kModeBoth;
        // A key can reuse an ID while a staggered gesture is pending.
        // Separate its down from the previous incarnation's tip-up.
        frame.releaseFirst = delayed & held;
        uint32_t outside = 0;
        for (unsigned i = 0; i < r.tpCount; ++i) outside |= bit(r.tpIds[i]);
        if (engine.fourActive && (frame.releaseFirst ||
            ((outside & ~lastOutside) && (delayed || (lastOutside & ~outside)))))
            engine.fourTapInvalid = true;
        if (r.tpCount > opd2515_touch::kMaxContacts || overflow) {
            // Never reinterpret six fingers as a five-finger tap. Preserve
            // native contacts, and restart recognition after a full lift.
            if (!overflow) {
                frame.gesture.emitTrackpad = trackpad;
                opd2515_touch::resetGestureSession(engine);
            }
            frame.gesture.suppressDirectTouch = claimed;
            overflow = r.tpCount != 0u;
        } else if (r.emitTrackpadFrame) {
            frame.gesture = opd2515_touch::processGestureFrame(
                engine, mode, r.tpCount, r.tpXs, r.tpYs, r.tpIds, now);
        }
        frame.cancelOutside = frame.gesture.cancelDirectTouch || frame.gesture.suppressDirectTouch;
        if (direct && !frame.cancelOutside && opd2515_touch::canClaimTap(engine, mode, now))
            frame.deferUp = (delayed | lastOutside) & ~held;
        delayed = frame.deferUp;
        lastOutside = outside;
        claimed = r.tpCount != 0 && frame.cancelOutside;
        if (needsPointer(mode) && frame.cancelOutside && outside) frame.cursor.chord = true;
        // Keep hardware order even when a keyboard and a native contact
        // are active at the same time. Only the latter can be claimed.
        for (unsigned i = 0; i < count && i < slots; ++i) {
            const auto &p = points[i];
            if (!bit(p.id) || (blocked & bit(p.id))) continue;
            unsigned slot = p.id % slots;
            const bool key = split.owner[slot] == opd2515_kbd::kSlotOwnerDirectTouch;
            if (key) {
                frame.append(p, true);
                continue;
            }
            if (frame.cancelOutside || (frame.gesture.edgeDropMask & (1u << slot))) continue;
            if (direct) frame.append(p, false);
            if (needsPointer(mode)) {
                if (frame.cursor.id) {
                    frame.cursor.chord = true;
                    continue;
                }
                int32_t x, y, mx, my;
                opd2515_touch::logicalBoundsForRotation(engine.cfg.displayRotation, mx, my);
                opd2515_touch::physToLogicalPx(p.x, p.y, engine.cfg.displayRotation, x, y);
                frame.cursor = {normalized(x, mx), normalized(y, my), p.id, false};
            }
        }
        return frame;
    }
};

// Relative motion is never replayed. Remember rejected button releases
// separately so that a later tap on the same button starts a fresh click.
struct Buttons {
    uint8_t held, release;

    template <typename Send>
    bool flush(Send send) {
        if (!release) return true;
        const uint8_t next = uint8_t(held & ~release);
        if (!send(next, false)) return false;
        held = next;
        release = 0;
        return true;
    }

    template <typename Send>
    bool submit(uint8_t next, Send send) {
        next &= 7u;
        if ((release & next) && !flush(send)) {
            release |= uint8_t(held & ~next);
            return false;
        }
        if (!send(next, true)) {
            release |= uint8_t(held & ~next);
            return false;
        }
        held = next;
        release = 0;
        return true;
    }
};

// Only IDs that reached IOHID can be lifted. A rejected release keeps its
// original meaning, even if the next physical touch reuses the same ID.
struct History {
    tb710fu_hid_contact accepted[slots];
    unsigned count;
    uint32_t mask, keys, pendingUp, pendingCancel;

    template <typename Emit>
    bool publish(const Frame &frame, Emit emit) {
        // Defer only already-published native points. Keyboard releases
        // must reach the UI immediately, even during a candidate gesture.
        const uint32_t hold = frame.deferUp & mask & ~keys & ~frame.mask & ~pendingUp;
        const uint32_t leaving = mask & (~(frame.mask | hold) | frame.releaseFirst) & ~pendingUp;
        pendingUp |= leaving;
        if (frame.cancelAll) pendingCancel |= leaving;
        else if (frame.cancelOutside) pendingCancel |= leaving & ~keys;
        for (unsigned pass = 0; pass < 2; ++pass) {
            const uint32_t reuse = frame.mask & pendingUp;
            const uint32_t next = (frame.mask | hold) & ~reuse;
            tb710fu_hid_contact list[slots];
            unsigned down = 0;
            for (unsigned i = 0; i < frame.count; ++i) {
                const auto &p = frame.contacts[i];
                if (bit(p.id) & next) list[down++] = p;
            }
            for (unsigned i = 0; i < count; ++i)
                if (bit(accepted[i].id) & hold) list[down++] = accepted[i];
            unsigned n = down;
            for (unsigned i = 0; i < count; ++i) {
                const auto &p = accepted[i];
                if (!(pendingUp & bit(p.id))) continue;
                if (n >= slots) return false;
                list[n] = p;
                list[n++].active = (pendingCancel & bit(p.id)) ? TB710FU_TOUCH_CANCELLED : 0;
            }
            if (!emit(list, n, down, next != mask)) return false;
            if (down) memcpy(accepted, list, sizeof(list[0]) * down);
            count = down;
            mask = next;
            keys = frame.keys & next;
            pendingUp = pendingCancel = 0;
            if (!reuse) return true;
        }
        return false;
    }
};
} // namespace tb_touch
