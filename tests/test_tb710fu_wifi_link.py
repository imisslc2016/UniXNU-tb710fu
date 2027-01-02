"""Exercise primary interface publication, link updates and worker notifications."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "drivers/Ath12kWifi"

IDLE_HARNESS = r"""
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <initializer_list>
#include "nw_abi.h"
#include "Tb710fuPowerPolicy.h"
#include "Tb710fuWifi/Tb710fuWifiAttach.h"
using event_t = void *;
using wait_result_t = int;
enum { THREAD_UNINT, THREAD_WAITING, THREAD_AWAKENED, THREAD_CONTINUE_NULL,
       kMillisecondScale };
uint64_t gWifiIdleEvent;
unsigned blocked, cleared, resumes, phase, parks;
bool wakeDuringRegistration, scanning, disconnecting, failWait, allowKeep80;
unsigned lastWait;
uint32_t gScanRetryArmed;
uint64_t gScanRetryAtMs;
uint32_t gWifiBurstWaits, gWifiQuietWaits, gWifiDarkWaits;
int nw_wifi_scan_pending() { return scanning; }
int nw_wifi_disconnect_pending() { return disconnecting; }
void wifiIdleWake();
void thread_wakeup(event_t e);
int current_thread() { return 1; }
int assert_wait_timeout(event_t e, int, unsigned ms, int) {
  assert(e == &gWifiIdleEvent && (ms == 2 || ms == 5 || ms == 8 || ms == 24 || ms == 40 ||
                                  ms == 100 || (allowKeep80 && ms == 80)));
  lastWait = ms;
  if (wakeDuringRegistration) wifiIdleWake();
  return failWait ? THREAD_AWAKENED : THREAD_WAITING;
}
void clear_wait(int, int) { ++cleared; }
void thread_block(int);
int assert_wait(event_t, int);
using IOReturn = int;
using natural_t = unsigned;
using vm_size_t = unsigned long;
struct IOService {};
enum { kIOReturnSuccess, kIOMessageSystemWillSleep, kIOMessageSystemWillPowerOn,
       kIOMessageSystemHasPoweredOn, kIOMessageSystemWillNotSleep };
bool allowAckWait;
uint64_t fakeClock, ackSleeps, ackWakes;
int (*ackAssertHook)(event_t, int, uint64_t);
uint64_t mach_absolute_time() { return fakeClock; }
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) {
  assert(scale == kMillisecondScale);
  *out = fakeClock + n;
}
int assert_wait_deadline(event_t e, int how, uint64_t deadline) {
  assert(allowAckWait && ackAssertHook);
  return ackAssertHook(e, how, deadline);
}
void IOSleep(unsigned ms) {
  assert(allowAckWait && ms == 1);
  ++ackSleeps;
  fakeClock += ms;
}
"""


class WifiLink(unittest.TestCase):
    def test_primary_station_properties_and_late_attach(self):
        net = (ROOT / "package/Tb710fuWifi/Tb710fuWifiNet.cpp").read_text()
        self.run_cpp([r"""
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <type_traits>
using IOOptionBits = unsigned;
using IOReturn = int;
using ifnet_t = void *;
constexpr int kIOReturnSuccess = 0, gIODTPlane = 9;
enum { TB710FU_WIFI_SET_SUBTYPE_VA, IFNET_SUBFAMILY_WIFI, kIfaceSlotAttachDLL,
       kIfaceSlotGetNamePrefix, kIfaceSlotGetUnitNumber, kIfaceSlotGetIfnet };
struct IORegistryEntry {
    unsigned writes = 0, releases = 0;
    uint8_t bytes[6]{};
    static IORegistryEntry *fromPath(const char *path, int plane);
    bool getProperty(const char *k) { assert(!strcmp(k, "mac-address-wifi0")); return writes; }
    void setProperty(const char *k, void *p, unsigned n) {
        assert(!getProperty(k) && n == 6); ++writes; memcpy(bytes, p, n);
    }
    void release() { ++releases; }
} chosen;
IORegistryEntry *IORegistryEntry::fromPath(const char *p, int plane) {
    assert(!strcmp(p, "/chosen") && plane == gIODTPlane); return &chosen;
}
struct IOService {
    bool builtin{}, primary{};
    void setProperty(const char *k, const char *) { assert(!strcmp(k, "IOInterfaceName")); }
    void setProperty(const char *k, bool v) {
        if (!strcmp(k, "IOBuiltin")) builtin = v;
        if (!strcmp(k, "IOPrimaryInterface")) primary = v;
    }
} iface;
struct Tb710fuWifiNetObj { void *iface; bool enabled; } controller{&iface, true};
auto *gActiveController = &controller;
uint8_t gRadioMac[6];
bool gHasRadioMac, gWifiLinkUp;
int starts, quality, status;
uint16_t unit;
void tb710fu_wifi_net_start() { ++starts; }
constexpr int IFF_RUNNING = 64;
bool held;
bool *gBsdLinkLock = &held;
void IOLockLock(bool *lock) { assert(!*lock); *lock = true; }
void IOLockUnlock(bool *lock) { assert(*lock); *lock = false; }
int ifnet_flags(ifnet_t) { return gWifiLinkUp ? IFF_RUNNING : 0; }
int ifnet_set_flags(ifnet_t, int, int) { assert(false); return 0; }
int ifnet_link_quality(ifnet_t) { assert(held); return quality; }
int ifnet_set_link_quality(ifnet_t p, int q) { assert(p == &iface); quality = q; return 0; }
template<class F> F familyFunc(int) { return [](void *, uint32_t) { return true; }; }
template<class F> F ifaceSlot(int s) {
    if constexpr (std::is_same_v<F, IOReturn (*)(void *, IOOptionBits, void *)>) {
        assert(s == kIfaceSlotAttachDLL);
        return [](void *, IOOptionBits, void *) { return status; };
    } else if constexpr (std::is_same_v<F, const char *(*)(const void *)>) {
        assert(s == kIfaceSlotGetNamePrefix);
        return [](const void *) { return "en"; };
    } else if constexpr (std::is_same_v<F, uint16_t (*)(const void *)>) {
        assert(s == kIfaceSlotGetUnitNumber);
        return [](const void *) { return unit; };
    } else {
        assert(s == kIfaceSlotGetIfnet);
        return [](const void *) -> ifnet_t { return &iface; };
    }
}
""", net[net.index("static void syncBsdLink("):net.index("void *wifi_createInterface(")],
            net[net.index('extern "C" void tb710fu_wifi_net_start_mac('):
                net.index('extern "C" void tb710fu_wifi_net_set_link(')], r"""
int main() {
    uint8_t station[6]{};
    tb710fu_wifi_net_start_mac(nullptr);
    tb710fu_wifi_net_start_mac(station);
    station[0] = 1;
    tb710fu_wifi_net_start_mac(station);
    assert(!chosen.writes);
    station[0] = 2; station[5] = 7;
    tb710fu_wifi_net_start_mac(station);
    assert(gHasRadioMac && !memcmp(station, chosen.bytes, 6));
    station[5] = 8;
    tb710fu_wifi_net_start_mac(station);
    assert(starts == 5 && chosen.writes == 1 && chosen.releases == 2 && chosen.bytes[5] == 7);
    status = -1;
    assert(iface_attachToDataLinkLayer(&iface, 0, nullptr) == -1 && !iface.primary);
    status = 0; unit = 1;
    assert(!iface_attachToDataLinkLayer(&iface, 0, nullptr) && !iface.primary && !quality);
    unit = 0; gWifiLinkUp = true;
    assert(!iface_attachToDataLinkLayer(&iface, 0, nullptr));
    assert(iface.builtin && iface.primary && quality == 100);
    gWifiLinkUp = false;
    assert(!iface_attachToDataLinkLayer(&iface, 0, nullptr) && quality == -2);
}
"""])

    def test_link_quality_on_disconnect_and_reenable(self):
        net = (ROOT / "package/Tb710fuWifi/Tb710fuWifiNet.cpp").read_text()
        self.run_cpp([
            r"""
#include <assert.h>
#include <stdint.h>
using ifnet_t = void *;
using IOReturn = int;
constexpr int kIOReturnSuccess = 0;
constexpr unsigned kSlotSetLinkStatus = 310, kIfaceSlotGetIfnet = 307;
constexpr uint32_t kIONetworkLinkValid = 1, kIONetworkLinkActive = 2;
struct Tb710fuWifiNetObj { void *iface; void *medium; bool enabled; };
static int iface, medium, network;
static Tb710fuWifiNetObj controller{&iface, &medium, false};
static auto *gActiveController = &controller;
static bool gLiveFamilyVtable = true, gLiveIfaceVtable = true, gWifiLinkUp;
static uint64_t gWifiLinkBaud;
static unsigned links, reports;
static uint32_t flags;
constexpr int IFF_RUNNING = 64;
static bool held, failQuality;
static bool *gBsdLinkLock = &held;
static int quality = -1, bsdFlags, flagWrites;
void IOLockLock(bool *lock) { assert(!*lock); *lock = true; }
void IOLockUnlock(bool *lock) { assert(*lock); *lock = false; }
int ifnet_flags(ifnet_t) { assert(held); return bsdFlags; }
int ifnet_set_flags(ifnet_t, int bits, int mask) {
    assert(held && mask == IFF_RUNNING);
    ++flagWrites; bsdFlags = (bsdFlags & ~mask) | bits; return 0;
}
int ifnet_link_quality(ifnet_t) { assert(held); return quality; }
static bool set_link(void *obj, uint32_t value, const void *, uint64_t, void *) {
    assert(obj == &controller);
    flags = value;
    ++links;
    return true;
}
static ifnet_t get_ifnet(const void *obj) {
    assert(obj == &iface);
    return &network;
}
template<class Fn> Fn familySlot(unsigned slot) {
    assert(slot == kSlotSetLinkStatus);
    return set_link;
}
template<class Fn> Fn ifaceSlot(unsigned slot) {
    assert(slot == kIfaceSlotGetIfnet);
    return get_ifnet;
}
static int ifnet_set_link_quality(ifnet_t ifp, int value) {
    assert(held && ifp == &network);
    if (failQuality) return 6; // ENXIO until BSD attachment completes.
    quality = value;
    ++reports;
    return 0;
}
""",
            net[net.index("static void syncBsdLink("):net.index("static void publishWifiAddress(")],
            net[net.index("void applyLink("):net.index("uint32_t wifi_outputPacket(")],
            net[net.index('extern "C" void tb710fu_wifi_net_set_link('):
                net.index('extern "C" void tb710fu_wifi_net_rx(')],
            net[net.index('extern "C" void sheng_ethernet_wifi_link('):
                net.index('extern "C" ifnet_t sheng_ethernet_ifnet(')],
            r"""
static void expect(unsigned count, bool active, unsigned qualityWrites = 0) {
    assert(links == count && reports == (qualityWrites ? qualityWrites : count));
    assert(!held && bool(bsdFlags & IFF_RUNNING) == active);
    assert(flags & kIONetworkLinkValid);
    assert(bool(flags & kIONetworkLinkActive) == active);
    // XNU's minimally viable through good range, without choosing an RSSI tier.
    assert(active ? (quality >= 20 && quality <= 100) : quality == -2);
}
int main() {
    wifi_enable(&controller, nullptr);
    expect(1, false);
    sheng_ethernet_wifi_link(true);
    expect(2, true);
    sheng_ethernet_wifi_link(false);
    expect(3, false);
    tb710fu_wifi_net_set_link(1, 0);
    expect(4, true);
    wifi_disable(&controller, nullptr);
    expect(5, false);
    wifi_enable(&controller, nullptr);
    expect(6, true);
    wifi_disable(&controller, nullptr);
    expect(7, false);
    sheng_ethernet_wifi_link(false);
    expect(7, false);
    wifi_enable(&controller, nullptr);
    expect(8, false, 7); // Re-enable while down, quality already OFF.
    sheng_ethernet_wifi_link(true);
    expect(9, true, 8);
    const int initialWrites = flagWrites;
    quality = -1; failQuality = true;
    tb710fu_wifi_sync_bsd_link(&network);
    assert(quality == -1 && reports == 8);
    failQuality = false;
    tb710fu_wifi_sync_bsd_link(&network);
    assert(quality == 100 && reports == 9 && flagWrites == initialWrites);
    bsdFlags = 1;
    tb710fu_wifi_sync_bsd_link(&network);
    tb710fu_wifi_sync_bsd_link(&network);
    assert(bsdFlags == (IFF_RUNNING | 1) && flagWrites == initialWrites + 1);
    assert(reports == 9 && links == 9 && !held);
}
""",
        ])

    def test_pending_query_crosses_driver_symbol_boundary(self):
        # The kernel side calls this name directly. The Ath12k build renames
        # every external definition that is absent from the keep set.
        api = "int nw_wifi_scan_pending(void)"
        self.assertIn(api + ";", (MODULE / "include/nw_abi.h").read_text())
        body = (MODULE / "src/nw_mainline.c").read_text().split(api + " {", 1)[1].split("\n}", 1)[0]
        self.assertLess(body.index("lx_shared_spin_lock"), body.index("scan_waiting || scan_ack_pending"))
        self.assertLess(body.index("scan_ack_pending"), body.index("lx_shared_spin_unlock"))
        keep = (ROOT / "scripts/build-tb710fu-wifi.py").read_text().split("keep = {", 1)[1].split("}", 1)[0]
        self.assertIn("'_nw_wifi_scan_pending'", keep)

    def test_wake_between_idle_poll_and_wait(self):
        board = (ROOT / "package/Tb710fuWifi/Tb710fuWifiDriver.cpp").read_text()
        helpers = board[board.index("void wifiIdleWake(void)\n{"):
                        board.index("void wifiScanBackoffReset(void)\n{")]
        worker = board[board.index("uint64_t nextReport = pNow() + 15000ull;"):]
        # Replay the worker's actual event snapshot and wait around a simulated
        # idle result. Inject TX before and during XNU wait registration.
        start = worker.index("for (;;) {") + len("for (;;) {")
        wait = worker.index("wifiIdleWait(waitMs")
        parking = board[board.index("static uint32_t gSleepGeneration;"):
                        board.index("int stageAth12k(")]
        self.run_cpp([
            IDLE_HARNESS, helpers, parking,
            "void iteration(bool tx) {",
            worker[start:worker.index("if (request & 1u)")],
            "assert(!(request & 1u)); unsigned waitMs = 5; if (tx) wifiIdleWake();",
            "struct { unsigned state; } idle{NW_STA_UP}; bool dark = false; unsigned stage = 4;",
            worker[wait:worker.index(";", wait) + 1],
            "}",
            r"""
void notice(unsigned message) {
  assert(wifiSleepNotice(nullptr, nullptr, message, nullptr, nullptr, 0) == kIOReturnSuccess);
}
void thread_wakeup(event_t e) {
  if (e == &gSleepGeneration) ++resumes;
  else if (e == &gSleepAck) ++ackWakes;
  else assert(e == &gWifiIdleEvent);
}
int assert_wait(event_t e, int how) {
  ++parks;
  assert(e == &gSleepGeneration && how == THREAD_UNINT && parks <= 2);
  const unsigned before = resumes;
  const uint64_t beforeAck = ackWakes;
  wifiIdleWake(); // Late TX/control activity cannot wake a parked worker.
  assert(resumes == before && ackWakes == beforeAck);
  if (phase == 1) notice(kIOMessageSystemWillNotSleep);
  if (phase == 2) {
    notice(kIOMessageSystemWillPowerOn);
    wifiSleepAck(gSleepGeneration + 1);
    notice(kIOMessageSystemWillSleep); // New sleep before the old wait returns.
  }
  return THREAD_WAITING;
}
void thread_block(int) {
  ++blocked;
  if (!phase) return;
  assert(phase >= 3 && blocked <= 2);
  if (phase == 4 && blocked == 1) return; // Spurious wake.
  notice(kIOMessageSystemHasPoweredOn);
}
int main() {
  WifiTraffic rx{};
  for (unsigned s = NW_STA_OFF; s <= NW_STA_UP; ++s) {
    for (bool dark : {false, true}) {
      assert(wifiPollMs(3, s, dark) == 1);
      assert(wifiPollMs(4, s, dark) == (s == NW_STA_OFF ? 100u :
             s >= NW_STA_AUTH ? (dark ? 40u : 5u) : (dark ? 100u : 10u)));
      assert(rx.poll(3, s, dark, 0, 0, 20, 1) == 1);
      assert(rx.poll(4, s, dark, 0, 0, 20, 1) == wifiPollMs(4, s, dark));
    }
  }
  for (int mode : {TbPower::Balanced, TbPower::Performance, TbPower::Saver}) {
    rx = {};
    auto wait = [&](uint64_t now, uint32_t frames, uint64_t ticket = 1) {
        return rx.poll(4, NW_STA_UP, false, mode, now, frames, ticket);
    };
    const unsigned quiet = mode == TbPower::Performance ? 5 : 8;
    const unsigned burst = mode == TbPower::Saver ? 5 : 2;
    assert(wait(0, 10) == 5 && wait(999, 10) == 5 && wait(1000, 10) == quiet);
    assert(wait(1100, 10, 2) == 5); // TX/control alone cannot start burst polling.
    assert(wait(2100, 10, 2) == quiet && wait(2105, 11, 2) == 5);
    assert(wait(2130, 12, 2) == 5 && wait(2154, 13, 2) == burst);
    assert(wait(2185, 13, 2) == burst && wait(2186, 13, 2) == 5);
    assert(wait(2300, 16) == burst && wait(10, 16) == 5); // Clock reset.
    assert(wait(1100, 16) == quiet);
    scanning = true;
    assert(wait(1200, 16) == 5 && wait(1300, 20) == 5);
    scanning = false;
    assert(rx.poll(4, NW_STA_UP, true, mode, 2200, 100, 2) == 40);
    assert(wait(2300, UINT32_MAX) == 5 && wait(2310, 0) == 5);
    assert(wait(2320, 1) == burst);
    assert(rx.poll(4, NW_STA_AUTH, false, mode, 2330, 5, 2) == 5);
    assert(wait(2600, 6) == 5 && wait(3600, 6) == quiet);
    // Slow down only a proven quiet, unassociated interface. A stale
    // timestamp, TX/control, RX, attach or scan can shorten the wait.
    uint64_t now = 4000, ticket = 1;
    uint32_t frames = 6;
    auto unjoined = [&] { return rx.poll(4, NW_STA_IDLE, false, mode, now, frames, ticket); };
    const unsigned slow = mode == TbPower::Performance ? 10 : 24;
    auto settle = [&] {
        for (unsigned i = 0; i < 100; ++i, now += 10) assert(unjoined() == 10);
        assert(unjoined() == slow);
    };
    settle();
    Tb710fuWifiAttach attach{};
    tb710fu_wifi_attach_begin(&attach, now);
    assert(tb710fu_wifi_attach_wait_ms(&attach, now, unjoined()) == (slow == 24 ? 20u : 10u));
    ++ticket; settle();
    ++frames; settle();
    scanning = true;
    assert(unjoined() == 10);
    scanning = false;
    settle();
    disconnecting = true;
    assert(unjoined() == 10);
    disconnecting = false;
    settle();
    gScanRetryArmed = 1;
    for (unsigned delta : {0u, 1u, 9u, 10u, 18u, 24u, 25u}) {
        gScanRetryAtMs = now + delta;
        const unsigned due = slow == 10 || !delta ? 10 : delta < slow ? delta : slow;
        assert(unjoined() == due);
    }
    gScanRetryArmed = 0;
    now += 101; settle();
    now -= 1; settle();
    assert(rx.poll(4, NW_STA_UP, false, mode, now, frames, ticket) == 5);
    settle();
    assert(rx.poll(4, NW_STA_IDLE, true, mode, now, frames, ticket) == 100);
    settle();
    assert(rx.poll(4, NW_STA_SCANNING, false, mode, now, frames, ticket) == 10);
    settle();
    assert(rx.poll(4, NW_STA_IDLE, false, TbPower::Performance, now, frames, ticket) == 10);
    settle();
  }
  wakeDuringRegistration = true;
  wifiIdleWait(24, wifiIdleTicket(), false, false);
  assert(!blocked && cleared == 1 && lastWait == 24);
  cleared = 0;
  for (unsigned delay : {2u, 8u}) wifiIdleWait(delay, wifiIdleTicket(), true, false);
  assert(!blocked && cleared == 2);
  wakeDuringRegistration = false;
  failWait = true;
  for (unsigned delay : {2u, 8u}) wifiIdleWait(delay, wifiIdleTicket(), true, false);
  wifiIdleWait(40, wifiIdleTicket(), true, true);
  assert(!blocked && !gWifiBurstWaits && !gWifiQuietWaits && !gWifiDarkWaits);
  failWait = false;
  iteration(true);
  assert(!blocked);
  wakeDuringRegistration = true;
  unsigned before = cleared;
  iteration(false);
  assert(!blocked && cleared == before + 1);
  wakeDuringRegistration = false;
  iteration(false);
  assert(blocked == 1);
  for (bool linked : {false, true})
    for (unsigned delay : {2u, 8u}) wifiIdleWait(delay, wifiIdleTicket(), linked, false);
  assert(blocked == 5 && gWifiBurstWaits == 1 && gWifiQuietWaits == 1);
  for (bool linked : {false, true}) for (bool dark : {false, true})
    wifiIdleWait(40, wifiIdleTicket(), linked, dark);
  assert(blocked == 9 && gWifiDarkWaits == 1);
  for (phase = 1; phase <= 4; ++phase) {
    resumes = parks = cleared = blocked = 0;
    gSleepGeneration = UINT32_MAX - 1;
    gSleepAck = UINT32_MAX;
    notice(kIOMessageSystemWillSleep);
    assert(gSleepGeneration == UINT32_MAX);
    wifiParkUntilResume(UINT32_MAX);
    assert(gSleepGeneration == (phase == 2 ? 1u : 0u));
    assert(resumes == 1 && parks == (phase == 4 ? 2u : 1u));
    assert(cleared == (phase <= 2) && blocked == (phase <= 2 ? 0u : parks));
    wifiParkUntilResume(UINT32_MAX); // Wake before registration.
    assert(parks == (phase == 4 ? 2u : 1u));
  }
}
""",
        ])

    def test_standby_park_across_unseen_wake_and_keep_assoc(self):
        board = (ROOT / "package/Tb710fuWifi/Tb710fuWifiDriver.cpp").read_text()
        helpers = board[board.index("void wifiIdleWake(void)\n{"):
                        board.index("void wifiScanBackoffReset(void)\n{")]
        parking = board[board.index("static uint32_t gSleepGeneration;"):
                        board.index("int stageAth12k(")]
        start = board.index("\n", board.index("uint64_t nextReport =")) + 1
        worker = board[start:board.index("const int busy = nw_wifi_step();")]
        self.run_cpp([IDLE_HARNESS, helpers, parking, r"""
static volatile int gWifiSleepMode;
static bool radioOff;
static unsigned powerOffs, powerOns, steps, scenario;
void sheng_wifi_system_power(bool awake) {
  assert(awake ? radioOff : !radioOff);
  radioOff = !awake;
  if (awake) ++powerOns; else ++powerOffs;
}
int nw_wifi_step() { assert(!radioOff); ++steps; return 0; }
void notice(unsigned m) {
  assert(wifiSleepNotice(nullptr, nullptr, m, nullptr, nullptr, 0) == kIOReturnSuccess);
}
void thread_wakeup(event_t e) {
  if (e == &gSleepGeneration) ++resumes;
  else if (e == &gSleepAck) ++ackWakes;
  else assert(e == &gWifiIdleEvent);
}
int assert_wait(event_t e, int how) {
  assert(e == &gSleepGeneration && how == THREAD_UNINT);
  ++parks;
  if (scenario == 2) { assert(gSleepAck == 1 && radioOff); notice(kIOMessageSystemWillNotSleep); }
  return THREAD_WAITING;
}
void thread_block(int) {
  ++blocked;
  assert(scenario != 2);
  if (scenario == 3) {
    assert(blocked == 1 && gSleepAck == 1 && !radioOff && lastWait == 80 && steps == 1);
    notice(kIOMessageSystemHasPoweredOn);
    return;
  }
  if (blocked == 1) {
    assert(gSleepAck == 1 && radioOff);
    notice(kIOMessageSystemWillPowerOn);
    if (scenario == 1) gWifiSleepMode = 1;
    // Next sleep published by PM while the worker is still blocked.
    gSleepGeneration = 3;
  } else {
    assert(blocked == 2 && gSleepAck == 3 && radioOff);
    notice(kIOMessageSystemHasPoweredOn);
  }
}
void runWorker() {
  WifiTraffic traffic = {};
""", worker, r"""
    (void)ticket;
    break; // Reached the normal awake worker path.
  }
}
int main() {
  for (scenario = 0; scenario <= 3; ++scenario) {
    blocked = cleared = resumes = parks = powerOffs = powerOns = steps = lastWait = 0;
    radioOff = false; allowKeep80 = scenario == 3;
    gWifiSleepMode = scenario == 3 ? 1 : 0;
    gSleepGeneration = 1; gSleepAck = 0;
    runWorker();
    assert(!radioOff);
    if (scenario <= 1)
      assert(powerOffs == 1 && powerOns == 1 && !steps && parks == 2 && blocked == 2 &&
             resumes == 2 && gSleepGeneration == 4 && gSleepAck == 3);
    else if (scenario == 2)
      assert(powerOffs == 1 && powerOns == 1 && !steps && parks == 1 && !blocked &&
             cleared == 1 && resumes == 1 && gSleepGeneration == 2 && gSleepAck == 1);
    else
      assert(!powerOffs && !powerOns && steps == 1 && lastWait == 80 && !parks &&
             blocked == 1 && resumes == 1 && gSleepGeneration == 2 && gSleepAck == 1);
  }
}
"""])

    def test_sleep_ack_deadline_wait(self):
        board = (ROOT / "package/Tb710fuWifi/Tb710fuWifiDriver.cpp").read_text()
        helpers = board[board.index("void wifiIdleWake(void)\n{"):
                        board.index("static uint64_t wifiIdleTicket(")]
        parking = board[board.index("static uint32_t gSleepGeneration;"):
                        board.index("static void wifiParkUntilResume(")]
        notice = board[board.index("IOReturn wifiSleepNotice("):board.index("int stageAth12k(")]
        self.run_cpp([IDLE_HARNESS, helpers, parking, notice, r"""
static unsigned scenario, asserts;
void notice(unsigned m) {
  assert(wifiSleepNotice(nullptr, nullptr, m, nullptr, nullptr, 0) == kIOReturnSuccess);
}
void thread_wakeup(event_t e) {
  if (e == &gSleepGeneration) ++resumes;
  else if (e == &gSleepAck) ++ackWakes;
  else assert(e == &gWifiIdleEvent);
}
int hook(event_t e, int how, uint64_t deadline) {
  ++asserts;
  assert(e == &gSleepAck && how == THREAD_UNINT && deadline == 2100);
  if (scenario == 1) wifiSleepAck(1);
  if (scenario == 2) notice(kIOMessageSystemWillNotSleep);
  if (scenario == 6) {
    if (asserts == 2) wifiSleepAck(1);
    return THREAD_AWAKENED;
  }
  if (scenario == 7) { fakeClock = 2100; return THREAD_AWAKENED; }
  return THREAD_WAITING;
}
void thread_block(int) {
  ++blocked;
  if (scenario == 3) {
    if (blocked == 1) fakeClock = 600;
    else { fakeClock = 700; wifiSleepAck(1); }
  } else if (scenario == 4) {
    fakeClock = 500; notice(kIOMessageSystemHasPoweredOn);
  } else if (scenario == 5) {
    fakeClock = blocked == 1 ? 1000 : 2100;
  } else {
    assert(false);
  }
}
int main() {
  allowAckWait = true; ackAssertHook = hook;
  for (scenario = 0; scenario <= 7; ++scenario) {
    asserts = blocked = cleared = resumes = ackWakes = ackSleeps = 0;
    fakeClock = 100; gSleepGeneration = 0; gSleepAck = scenario == 0 ? 1 : 0;
    wifiIdleWake();
    assert(!ackWakes && !resumes);
    notice(kIOMessageSystemWillSleep);
    if (scenario == 0) assert(!asserts && !blocked && !cleared && !ackSleeps);
    else if (scenario == 1) assert(asserts == 1 && !blocked && cleared == 1 && ackWakes == 1 && !ackSleeps);
    else if (scenario == 2) assert(asserts == 1 && !blocked && cleared == 1 && ackWakes == 1 && resumes == 1 && gSleepGeneration == 2 && !ackSleeps);
    else if (scenario == 3) assert(asserts == 2 && blocked == 2 && !cleared && ackWakes == 1 && fakeClock == 700 && !ackSleeps);
    else if (scenario == 4) assert(asserts == 1 && blocked == 1 && !cleared && ackWakes == 1 && resumes == 1 && gSleepGeneration == 2 && !ackSleeps);
    else if (scenario == 5) assert(asserts == 2 && blocked == 2 && !cleared && !ackWakes && fakeClock == 2100 && !ackSleeps);
    else if (scenario == 6) assert(asserts == 2 && !blocked && !cleared && ackSleeps == 1 && ackWakes == 1 && fakeClock == 101);
    else assert(asserts == 1 && !blocked && !cleared && !ackSleeps && !ackWakes && fakeClock == 2100);
  }
}
"""])

    def run_cpp(self, parts, *, as_c=False):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / ("wifi-wake.c" if as_c else "wifi-wake.cpp")
            source.write_text("\n".join(parts))
            binary = source.with_suffix(".exe")
            language = ["-x", "c", "-std=c11"] if as_c else ["-std=c++17"]
            subprocess.run([*shlex.split(os.environ.get("CXX", "c++")),
                            *shlex.split(os.environ.get("CXXFLAGS", "")), "-UNDEBUG", *language,
                            "-I", str(MODULE / "include"), "-I", str(ROOT / "package"),
                            str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
