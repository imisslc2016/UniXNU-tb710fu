// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_PEN_SLEEP_PORT_H
#define TB710FU_PEN_SLEEP_PORT_H

// Only the serialized work item touches these references. The private client
// is a unique open token. It never joins the HID service plane, subscribes to
// reports or shares an open with the keyboard/pointer/pen drivers.
struct Tb710fuPenSleepPort {
    IOService *client, *device, *interface, *event;
    IOWorkLoop *loop;
    uint64_t closedNs;
    bool exclusive;
    static constexpr IOOptionBits seize = 1u; // kIOHIDOptionsTypeSeizeDevice

    static uint64_t now() { return now_ns(); }

    static bool stringIs(IOService *s, const char *key, const char *value) {
        OSObject *o = s->copyProperty(key);
        auto *v = OSDynamicCast(OSString, o);
        const bool match = v && v->isEqualTo(value);
        if (o) o->release();
        return match;
    }
    static uint32_t number(IOService *s, const char *key) {
        OSObject *o = s->copyProperty(key);
        auto *v = OSDynamicCast(OSNumber, o);
        uint64_t n = v ? v->unsigned64BitValue() : 0;
        if (o) o->release();
        return n <= UINT32_MAX ? (uint32_t)n : 0;
    }
    static bool matches(IOService *s) {
        if (s->isInactive() || !stringIs(s, "Product", "Lenovo Tab Pen Pro")) return false;
        const Tb710fuPenEndpoint e{true, stringIs(s, "Transport", "Bluetooth Low Energy"),
                                   number(s, "VendorID"), number(s, "ProductID"),
                                   number(s, "PrimaryUsagePage"), number(s, "PrimaryUsage")};
        return e.matches();
    }

    // pl560 on 26C5035r: mouse, its physical pointer and Consumer Control.
    // PrimaryUsage alone says nothing about other top-level collections.
    static bool usagePairs(IOService *s) {
        OSObject *o = s->copyProperty("DeviceUsagePairs");
        auto *pairs = OSDynamicCast(OSArray, o);
        unsigned seen = 0;
        if (pairs && pairs->getCount() == 3) {
            for (unsigned i = 0; i < 3; ++i) {
                auto *d = OSDynamicCast(OSDictionary, pairs->getObject(i));
                if (!d) break;
                auto *p = OSDynamicCast(OSNumber, d->getObject("DeviceUsagePage"));
                auto *u = OSDynamicCast(OSNumber, d->getObject("DeviceUsage"));
                if (!p || !u) break;
                const auto page = p->unsigned64BitValue(), usage = u->unsigned64BitValue();
                if (page == 1 && usage == 2) seen |= 1;
                else if (page == 1 && usage == 1) seen |= 2;
                else if (page == 12 && usage == 1) seen |= 4;
            }
        }
        if (o) o->release();
        return seen == 7;
    }

    // The event service must be the sole HID event path of the sole HID
    // interface. A separate mouse, composite keyboard or shared provider is
    // never an acceptable fallback. User clients are not HID interfaces.
    static bool onlyChild(IOService *parent, IOService *required, const char *kind) {
        OSIterator *it = parent->getClientIterator();
        if (!it) return false;
        bool found = false, other = false;
        while (auto *o = it->getNextObject()) {
            if (o == required) found = true;
            else if (o->metaCast(kind)) other = true;
        }
        const bool ok = found && !other && it->isValid();
        it->release();
        return ok;
    }

    static IOService *provider(IOService *s, const char *kind) {
        IORegistryEntry *p = s->copyParentEntry(gIOServicePlane);
        auto *v = OSDynamicCast(IOService, p);
        if (v && !v->isInactive() && v->metaCast(kind)) return v;
        if (p) p->release();
        return nullptr;
    }

    uint64_t find(Tb710fuPenSleep::Result &result) {
        using S = Tb710fuPenSleep;
        OSDictionary *m = IOService::serviceMatching("AppleUserHIDEventService");
        OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
        if (m) m->release();
        if (!it) { result = S::Unavailable; return 0; }
        bool duplicate = false;
        while (auto *o = it->getNextObject()) {
            auto *s = OSDynamicCast(IOService, o);
            if (!s || !s->metaCast("AppleUserHIDEventService") || !matches(s)) continue;
            if (event) { duplicate = true; break; }
            event = s;
            event->retain();
        }
        const bool valid = it->isValid();
        it->release();
        if (!valid || duplicate || !event) {
            result = !valid ? S::Unavailable : (duplicate ? S::Ambiguous : S::Absent);
            return 0;
        }

        interface = provider(event, "IOHIDInterface");
        device = interface ? provider(interface, "IOHIDDevice") : nullptr;
        const uint64_t id = eligible() ? device->getRegistryEntryID() : 0;
        if (!id) result = S::BadChain;
        else {
            loop = device->getWorkLoop();
            if (!loop) { result = S::Unavailable; return 0; }
            loop->retain();
        }
        return id;
    }

    bool eligible() const {
        return device && device->metaCast("IOHIDUserDevice") && matches(device) &&
            matches(interface) && matches(event) && usagePairs(device) &&
            usagePairs(interface) && usagePairs(event) &&
            onlyChild(device, interface, "IOHIDInterface") &&
            onlyChild(interface, event, "IOHIDEventService");
    }

    struct Request { Tb710fuPenSleep &window; uint64_t token, id; };
    static IOReturn gated(OSObject *, void *ctx, void *arg, void *, void *) {
        auto &p = *static_cast<Tb710fuPenSleepPort *>(ctx);
        auto *r = static_cast<Request *>(arg);
        if (!r) {
            p.device->close(p.client, seize);
            p.closedNs = now();
            p.exclusive = false;
        } else if (p.eligible() && p.device->getWorkLoop() == p.loop &&
                   r->token == r->window.token() && now() < r->token) {
            p.exclusive = p.device->open(p.client, seize);
            if (p.exclusive) r->window.acquiredDevice(r->token, r->id, now());
            // A failed IOHIDDevice open can still add this client. Close
            // only our token and do not announce another owner's release.
            else p.device->close(p.client, 0u);
        }
        return kIOReturnSuccess;
    }

    bool open(Tb710fuPenSleep &window, uint64_t token, uint64_t id) {
        if (!client || !loop) return false;
        // Take the HID work-loop gate before device arbitration, matching
        // IOHIDLibUserClient. Reports and service close cannot see half a lease.
        Request r{window, token, id};
        (void)loop->runAction(gated, client, this, &r);
        return exclusive;
    }
    void reset() {
        if (exclusive) (void)loop->runAction(gated, client, this, nullptr);
        if (loop) loop->release();
        if (device) device->release();
        if (interface) interface->release();
        if (event) event->release();
        loop = nullptr;
        event = interface = device = nullptr;
    }
};

#endif
