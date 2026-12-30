// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_PEN_SLEEP_H
#define TB710FU_PEN_SLEEP_H

#include <stdint.h>
#include <string.h>

// Identify the BLE companion, never the independent 0x0d/0x02 SPI digitizer.
// Require agreement at both ends of a single-service HID chain.
struct Tb710fuPenEndpoint {
    bool product, transport;
    uint32_t vendor, model, page, usage;
    bool matches() const {
        return product && transport && vendor == 0x17ef && model == 0x61a1 && page == 1 && usage == 2;
    }
};

struct Tb710fuPenSleep {
    static constexpr uint64_t limitNs = 4000000000ull;
    enum Result : uint32_t { Idle, Absent, Ambiguous, BadChain, Busy, Held, Late, Unavailable };
    enum End : uint32_t { Cancelled, Refused, Waking, Relit, Disabled, PenOff, Stopped, EndCount };
    // Writers are PM notifications, the board's sleep request and the key poller.
    // One non-reentrant thread call owns all registry objects and open/close.
    uint64_t untilNs, sender;
    uint32_t starts, attempts, rejected, missing, busy, acquired, released, expired, tickles;
    uint32_t last, latencyUs;
    uint64_t tried, holding; // only the worker can change ownership
    // The first writer to retire a token records its cause, even when no
    // device was acquired. Only an actual exclusive close updates hold time.
    uint32_t ended[EndCount], coalesced;
    uint64_t openedNs, lastHeldUs;

    static void count(uint32_t &v) { __atomic_add_fetch(&v, 1u, __ATOMIC_RELAXED); }
    static uint32_t read(const uint32_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
    uint64_t token() const { return __atomic_load_n(&untilNs, __ATOMIC_ACQUIRE); }
    uint64_t owner() const { return __atomic_load_n(&sender, __ATOMIC_ACQUIRE); }

    bool begin(uint64_t now) {
        uint64_t empty = 0;
        if (!__atomic_compare_exchange_n(&untilNs, &empty, now + limitNs, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            // A board request followed by WillSleep shares the same deadline.
            count(coalesced);
            return false;
        }
        count(starts);
        return true;
    }

    bool end(End cause = Cancelled) {
        if (!__atomic_exchange_n(&untilNs, 0ull, __ATOMIC_ACQ_REL)) return false;
        count(ended[cause]);
        return true;
    }

    bool timeout(uint64_t now) {
        uint64_t t = token();
        if (!t || now < t ||
            !__atomic_compare_exchange_n(&untilNs, &t, 0ull, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
        count(expired);
        return true;
    }

    // With kIOHIDOptionsTypeSeizeDevice the HID family can send a fallback
    // display tickle on behalf of the HID *device* instead of the event service.
    // Only the exact retained sender is eligible, and only during this lease.
    bool displayTickle(uint64_t id, const char *reason, uint64_t now) {
        const uint64_t t = token();
        // IOHIDSystem formats IOHID_DEBUG_CODE(NX_NULLEVENT) as %#x on 26C5035r.
        // (DBG_IOKIT << 24) | (DBG_IOHID << 16) | (0 << 2). A hardware wake,
        // different format, or a previous owner awaiting close must pass.
        if (!id || now >= t || __atomic_load_n(&holding, __ATOMIC_ACQUIRE) != t ||
            id != owner() || !reason ||
            strcmp(reason, "kIOHIDSystemActivityTickle nxEvent: 0x5230000")) return false;
        count(tickles);
        return true;
    }

    // Published before the HID work loop is released to another report.
    void acquiredDevice(uint64_t t, uint64_t id, uint64_t now) {
        openedNs = now;
        __atomic_store_n(&holding, t, __ATOMIC_RELEASE);
        __atomic_store_n(&sender, id, __ATOMIC_RELEASE);
        count(acquired);
    }

    template<class Port>
    void release(Port &port) {
        __atomic_store_n(&sender, 0ull, __ATOMIC_RELEASE);
        port.reset();
        const uint64_t elapsed = port.closedNs >= openedNs ? port.closedNs - openedNs : 0;
        __atomic_store_n(&lastHeldUs, elapsed / 1000u, __ATOMIC_RELEASE);
        __atomic_store_n(&holding, 0ull, __ATOMIC_RELEASE);
        count(released);
    }

    template<class Port>
    void apply(Port &port) {
        const uint64_t t = token();
        const uint64_t held = __atomic_load_n(&holding, __ATOMIC_RELAXED);
        if (held && (held != t || port.now() >= held)) release(port);
        if (!t || t == tried || t != token()) return;
        tried = t;
        count(attempts);
        Result result = Late;
        if (port.now() < t) {
            const uint64_t id = port.find(result);
            if (id && t == token() && port.now() < t) {
                if (port.open(*this, t, id)) {
                    result = Held;
                    // Wake/cancel/timeout may have won during matching or open.
                    if (token() != t || port.now() >= t) release(port);
                } else if (t == token() && port.now() < t) {
                    count(busy);
                    result = Busy;
                }
            } else if (!id) {
                if (result == Absent) count(missing);
                else count(rejected);
            }
            // A failed exclusive open can still add a client in IOHIDDevice.
            if (result != Held) port.reset();
        }
        const uint64_t usec = (port.now() - (t - limitNs)) / 1000u;
        __atomic_store_n(&latencyUs, (uint32_t)(usec < UINT32_MAX ? usec : UINT32_MAX), __ATOMIC_RELAXED);
        __atomic_store_n(&last, (uint32_t)result, __ATOMIC_RELAXED);
    }
};

#endif
