// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuInput/Tb710fuPenSleep.h"
#include <cassert>
#include <cstdio>
#include <vector>

// Run the real selector and client lifecycle against a retained registry
// model. A failed open can own a reference even though someone else seized.
static uint64_t ns = 1000000;
static uint64_t now_ns() { return ns; }
static unsigned live;
struct OSObject {
    unsigned refs = 1;
    OSObject() { ++live; }
    virtual ~OSObject() { --live; }
    void retain() { ++refs; }
    void release() { assert(refs); if (!--refs) delete this; }
    virtual bool metaCast(const char *) { return false; }
};
#define OSDynamicCast(T, o) dynamic_cast<T *>(o)
using IOOptionBits = unsigned;
using IORegistryEntry = OSObject;
constexpr int gIOServicePlane = 1;
struct OSNumber : OSObject {
    uint64_t value;
    explicit OSNumber(uint64_t n) : value(n) {}
    uint64_t unsigned64BitValue() { return value; }
};
struct OSDictionary : OSObject {
    OSNumber page, usage;
    OSDictionary(uint64_t p = 0, uint64_t u = 0) : page(p), usage(u) {}
    OSObject *getObject(const char *k) {
        return !strcmp(k,"DeviceUsagePage") ? &page : !strcmp(k,"DeviceUsage") ? &usage : nullptr;
    }
};
struct OSArray : OSObject {
    OSDictionary d[4]{{1,2},{1,1},{12,1},{1,6}};
    unsigned n = 3;
    unsigned getCount() { return n; }
    OSObject *getObject(unsigned i) { return i < n ? &d[i] : nullptr; }
};
using IOReturn = int;
constexpr int kIOReturnSuccess = 0;
static bool gated;
struct IOWorkLoop : OSObject {
    using Action = int (*)(OSObject *, void *, void *, void *, void *);
    void (*before)(void *) = nullptr;
    void *context = nullptr;
    int runAction(Action fn, OSObject *target, void *arg, void *request) {
        if (before) before(context);
        assert(!gated);
        gated = true;
        const auto result = fn(target, arg, request, nullptr, nullptr);
        gated = false;
        return result;
    }
};
struct OSString : OSObject {
    const char *value;
    explicit OSString(const char *s) : value(s) {}
    bool isEqualTo(const char *text) { return strcmp(value, text) == 0; }
};
struct OSIterator : OSObject {
    std::vector<OSObject *> entries;
    bool valid;
    size_t pos = 0;
    OSIterator(const std::vector<OSObject *> &v, bool ok) : entries(v), valid(ok) {}
    OSObject *getNextObject() { return pos < entries.size() ? entries[pos++] : nullptr; }
    bool isValid() { return valid; }
};
static std::vector<OSObject *> events;
static bool valid = true;
struct IOService : OSObject {
    const char *kind;
    const char *product = "Lenovo Tab Pen Pro", *transport = "Bluetooth Low Energy";
    uint64_t page = 1, usage = 2, id = 99;
    uint64_t vendor = 6127, model = 24993;
    OSArray pairs;
    IOWorkLoop loop;
    bool noLoop = false;
    IOWorkLoop *getWorkLoop() { return noLoop ? nullptr : &loop; }
    IOService *parent = nullptr, *requester = nullptr;
    std::vector<OSObject *> children;
    bool inactive = false, accept = true;
    unsigned opens = 0, closes = 0;
    Tb710fuPenSleep *cancelDuringOpen = nullptr;
    explicit IOService(const char *name) : kind(name) {}
    bool metaCast(const char *type) override {
        return strcmp(type, kind) == 0 || (!strcmp(type, "IOHIDDevice") &&
               !strcmp(kind, "IOHIDUserDevice")) || (!strcmp(type, "IOHIDEventService") &&
               !strcmp(kind, "AppleUserHIDEventService"));
    }
    bool isInactive() { return inactive; }
    uint64_t getRegistryEntryID() { return id; }
    OSObject *copyProperty(const char *key) {
        if (!strcmp(key, "Product") && product) return new OSString(product);
        if (!strcmp(key, "Transport") && transport) return new OSString(transport);
        if (!strcmp(key, "PrimaryUsagePage")) return new OSNumber(page);
        if (!strcmp(key, "PrimaryUsage")) return new OSNumber(usage);
        if (!strcmp(key, "VendorID")) return new OSNumber(vendor);
        if (!strcmp(key, "ProductID")) return new OSNumber(model);
        if (!strcmp(key, "DeviceUsagePairs")) { pairs.retain(); return &pairs; }
        return nullptr;
    }
    IORegistryEntry *copyParentEntry(int) {
        if (parent) parent->retain();
        return parent;
    }
    OSIterator *getClientIterator() { return new OSIterator(children, true); }
    static OSDictionary *serviceMatching(const char *name) {
        assert(!strcmp(name, "AppleUserHIDEventService"));
        return new OSDictionary;
    }
    static OSIterator *getMatchingServices(OSDictionary *) { return new OSIterator(events, valid); }
    bool open(IOService *client, IOOptionBits options) {
        assert(gated && !requester && client && options == 1 && !inactive);
        requester = client;
        ++opens;
        if (cancelDuringOpen) cancelDuringOpen->end();
        ns += 21000;
        return accept;
    }
    void close(IOService *client, IOOptionBits options) {
        if (!requester) return;
        assert(gated && client == requester && options == unsigned(accept));
        requester = nullptr;
        ++closes;
    }
};
#include "../package/Tb710fuInput/Tb710fuPenSleepPort.h"

struct Fixture {
    Tb710fuPenSleep w{};
    IOService client{"IOService"}, hid{"IOHIDUserDevice"}, interface{"IOHIDInterface"};
    IOService event{"AppleUserHIDEventService"}, other{"AppleUserHIDEventService"};
    Tb710fuPenSleepPort port{};
    Fixture() {
        port.client = &client;
        event.parent = &interface;
        interface.parent = &hid;
        hid.children = {&interface};
        interface.children = {&event};
        events = {&event};
        valid = true;
        ns += 100000;
        assert(w.begin(ns));
        assert(!w.begin(ns + 1));
    }
    ~Fixture() {
        w.end();
        w.apply(port);
        assert(!w.owner() && !hid.requester && !port.device && hid.opens == hid.closes);
        for (auto *o : {&client, &hid, &interface, &event, &other})
            assert(o->refs == 1 && o->loop.refs == 1 && o->pairs.refs == 1);
        events.clear();
    }
};

static void negativeCases()
{
    for (int n = 0; n < 25; ++n) {
        Fixture f;
        switch (n) {
        case 0: f.event.product = "Lenovo Tab Pen Plus"; break;
        case 1: f.event.transport = "SPI"; f.event.page = 13; break;
        case 2: f.event.usage = 6; break;
        case 3: f.event.page = 0x100000001ull; break;
        case 4: f.hid.product = nullptr; break;
        case 5: f.hid.transport = "USB"; break;
        case 6: f.event.parent = nullptr; break;
        case 7: f.hid.id = 0; break;
        case 8: f.interface.inactive = true; break;
        case 9: events.push_back(&f.other); break;
        case 10: f.other.kind = "IOHIDInterface"; f.hid.children.push_back(&f.other); break;
        case 11: f.interface.children.push_back(&f.other); break;
        case 12: f.hid.inactive = true; break;
        case 13: valid = false; break;
        case 14: f.event.kind = "IOHIDEventService"; break;
        case 15: f.interface.children.clear(); break;
        case 16: f.hid.usage = 6; break;
        case 17: f.hid.pairs.n = 4; break; // additional keyboard on same interface
        case 18: f.interface.pairs.d[2].page.value = 13; break;
        case 19: f.event.pairs.d[1].usage.value = 6; break;
        case 20: f.hid.vendor = 1; break;
        case 21: ++f.event.model; break;
        case 22: f.hid.noLoop = true; break;
        case 23: f.hid.kind = "IOHIDDevice"; break;
        case 24: f.interface.pairs.n = 0; break;
        }
        f.w.apply(f.port);
        assert(f.hid.opens == 0 && !f.w.owner());
        assert(f.w.rejected + f.w.missing == 1);
        if (n == 9) assert(f.w.last == Tb710fuPenSleep::Ambiguous);
    }
}

static void normalAndRaces()
{
    const char *tickle = "kIOHIDSystemActivityTickle nxEvent: 0x5230000";
    for (bool cancel : {false, true}) {
        Fixture f;
        auto &loop = f.hid.loop;
        loop.context = &f;
        if (cancel) loop.before = [](void *p) { static_cast<Fixture *>(p)->w.end(); };
        else loop.before = [](void *p) { static_cast<Fixture *>(p)->interface.pairs.n = 4; };
        f.w.apply(f.port);
        assert(f.hid.opens == 0 && !f.w.owner());
    }
    {
        Fixture f;
        f.other.product = "Mouse";
        events.push_back(&f.other);
        f.w.apply(f.port);
        f.w.apply(f.port);
        assert(f.w.latencyUs == 21 && f.hid.opens == 1 && f.w.owner() == f.hid.id);
        const uint64_t opened = ns;
        assert(f.w.displayTickle(99, tickle, ns));
        assert(!f.w.displayTickle(0, tickle, ns));
        assert(!f.w.displayTickle(100, tickle, ns));
        assert(!f.w.displayTickle(99, nullptr, ns));
        assert(!f.w.displayTickle(99, "kIOHIDSystemActivityTickle NX_HARDWARE_TICKLE", ns));
        assert(!f.w.displayTickle(99, "PowerButton", ns));
        assert(!f.w.timeout(f.w.token() - 1));
        assert(f.w.end(Tb710fuPenSleep::Waking) && !f.w.end(Tb710fuPenSleep::Relit));
        ns += 9000000;
        assert(!f.w.displayTickle(99, tickle, ns));
        assert(f.w.begin(++ns)); // cancel and re-entry coalesce before close
        assert(!f.w.displayTickle(99, tickle, ns));
        f.w.apply(f.port);
        assert(f.hid.opens == 2 && f.hid.closes == 1);
        assert(f.w.lastHeldUs == 9000 && f.w.openedNs == opened + 9000000 + 1 + 21000);
        assert(f.w.ended[Tb710fuPenSleep::Waking] == 1 && !f.w.ended[Tb710fuPenSleep::Relit]);
        ns = f.w.token();
        assert(!f.w.displayTickle(99, tickle, ns));
        assert(f.w.timeout(ns) && !f.w.timeout(ns));
        f.w.apply(f.port);
        assert(!f.w.owner() && f.w.released == 2 && f.w.expired == 1 && f.w.tickles == 1);
        assert(f.w.lastHeldUs == 4000000 - 21);
    }
    {
        Fixture f;
        f.hid.accept = false;
        f.w.apply(f.port);
        assert(f.w.busy == 1 && f.hid.closes == 1 && !f.w.owner());
        assert(f.w.timeout(f.w.token()) && !f.w.released && !f.w.lastHeldUs);
    }
    {
        Fixture f;
        f.hid.cancelDuringOpen = &f.w;
        f.w.apply(f.port);
        assert(f.w.acquired == 1 && f.w.released == 1 && !f.w.owner());
        assert(f.w.ended[Tb710fuPenSleep::Cancelled] == 1);
    }
    {
        Fixture f;
        ns = f.w.token();
        f.w.apply(f.port);
        assert(f.w.last == Tb710fuPenSleep::Late && !f.hid.opens);
    }
    {
        Fixture f;
        f.w.end();
        f.w.apply(f.port);
        assert(!f.hid.opens);
    }
    {
        Fixture f;
        f.w.apply(f.port);
        f.hid.inactive = true;
        f.w.end();
        f.w.apply(f.port);
        assert(f.w.released == 1);
    }
}

static void endReasons()
{
    using S = Tb710fuPenSleep;
    for (auto reason : {S::Cancelled, S::Refused, S::Waking, S::Relit, S::Disabled, S::PenOff, S::Stopped}) {
        Fixture f;
        const uint64_t deadline = f.w.token();
        f.w.apply(f.port);
        assert(!f.w.begin(ns) && f.w.coalesced == 2 && f.w.token() == deadline);
        assert(f.w.end(reason) && !f.w.end(S::Waking) && !f.w.timeout(deadline));
        ns += 500000;
        f.w.apply(f.port);
        assert(f.hid.opens == 1 && f.hid.closes == 1 && f.w.lastHeldUs == 500);
        assert(!f.w.tickles && !f.w.expired && f.w.released == 1);
        for (unsigned i = 0; i < S::EndCount; ++i) assert(f.w.ended[i] == (i == reason));
    }
}

int main()
{
    negativeCases();
    normalAndRaces();
    endReasons();
    assert(live == 0);
    std::puts("PASS BLE Pro identity, single path, exclusive ownership, fallback tickle and bounded release");
}
