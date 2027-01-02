"""Check the app's Bluetooth permission and explicit pairing entry points."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "tools/tb710fu-touch-suite/OPDTouchControl"
DRIVER = ROOT / "package/Tb710fuInput"


class PenPairing(unittest.TestCase):
    def test_manual_pairing_excludes_the_optional_battery_client(self):
        source = (APP / "LenovoPenPairing.swift").read_text(encoding="utf-8")
        battery = (APP / "TBPenBattery.swift").read_text(encoding="utf-8")
        build = (APP / "build_and_install.sh").read_text(encoding="utf-8")
        for path in ("LenovoPenPairing.swift", "LenovoPenRefresh.swift", "TBPenBattery.swift"):
            self.assertEqual(build.count(f'"$SCRIPT_DIR/{path}"'), 1)
        self.assertIn("TBPenBattery.shared.setPairingActive(active)", source)
        search = source.split("func search()", 1)[1].split("private func endPairingMode()", 1)[0]
        self.assertLess(search.index("active = true"), search.index("CBCentralManager(delegate:"))
        cancel = source.split("func cancel(", 1)[1].split("private func explainBluetoothAccess", 1)[0]
        self.assertLess(cancel.index("manager = nil"), cancel.index("active = false"))
        gate = battery.split("private func reconcileSession()", 1)[1].split("reader.start(self)", 1)[0]
        self.assertIn("guard requested, !pairingActive else {", gate)
        self.assertLess(gate.index("session?.stop()"), gate.index("let reader = TBPenSession()"))
        self.assertIn("guard session == nil else { return }", gate)

    def test_denial_precedes_scanning_and_links_to_privacy(self):
        source = (APP / "LenovoPenPairing.swift").read_text(encoding="utf-8")
        build = (APP / "build_and_install.sh").read_text(encoding="utf-8")
        self.assertIn("<key>NSBluetoothAlwaysUsageDescription</key>", build)
        search = source.split("func search()", 1)[1].split("CBCentralManager(delegate:", 1)[0]
        self.assertIn("CBManager.authorization", search)
        self.assertRegex(search, r"if access == \.denied \|\| access == \.restricted \{\s*"
                                 r"explainBluetoothAccess\(access\)\s*return")
        self.assertIn("case .unauthorized: explainBluetoothAccess(CBManager.authorization)", source)
        self.assertIn("if enabled && connection.needsBluetoothAccess", source)
        self.assertIn("com.apple.settings.PrivacySecurity.extension?Privacy_Bluetooth", source)
        self.assertEqual(source.count("manager.connect("), 1)
        self.assertIn("connection.connect(candidate)", source)

    def test_manual_search_only(self):
        source = (APP / "LenovoPenPairing.swift").read_text(encoding="utf-8")
        self.assertEqual(source.count("setPenPairing(true)"), 1)
        powered = source.split("case .poweredOn:", 1)[1].split("case .unknown:", 1)[0]
        self.assertLess(powered.index("authorization == .allowedAlways"),
                        powered.index("setPenPairing(true)"))
        self.assertLess(powered.index("setPenPairing(true)"), powered.index("scanForPeripherals"))
        self.assertIn("setPenPairing(false)", source)
        self.assertIn("endPairingMode()", source.split("func cancel(", 1)[1].split("timeout?.cancel", 1)[0])
        # NT36532 mode 2 must survive selection until didConnect. All error,
        # timeout and suspension paths release it through cancel().
        connect = source.split("func connect(", 1)[1].split("didConnect peripheral:", 1)[0]
        self.assertIn("manager.stopScan()", connect)
        self.assertNotIn("endPairingMode()", connect)
        did = source.split("didConnect peripheral:", 1)[1].split("didFailToConnect", 1)[0]
        self.assertLess(did.index("endPairingMode()"), did.index("discoverServices("))
        for selector in ("didFailToConnect", "didDisconnectPeripheral"):
            self.assertIn("cancel(", source.split(selector, 1)[1].split("\n    }", 1)[0])
        store = (APP / "OPDPopoverView.swift").read_text(encoding="utf-8")
        self.assertIn("NSWorkspace.screensDidSleepNotification", store)
        self.assertIn("penConnection.suspend()", store.split("func setDesktopPaused(", 1)[1].split("resetPenNotices()", 1)[0])
        self.assertIn("penConnection.suspend()", store.split("func stop()", 1)[1].split("penStarted = false", 1)[0])
        self.assertIn(".onDisappear { connection.panelClosed() }", source)
        self.assertIn("if active { cancel() }", source.split("func panelClosed()", 1)[1].split("func suspend()", 1)[0])
        self.assertIn("if !on { connection.cancel() }", source)
        self.assertIn('writeSysctlInt("kern.tb710fu_pen_pairing", searching)',
                      (APP / "OPDTelemetryBridge.mm").read_text(encoding="utf-8"))

    def test_discovery_window_and_verification(self):
        source = (APP / "LenovoPenPairing.swift").read_text(encoding="utf-8")
        powered = source.split("case .poweredOn:", 1)[1].split("case .unknown:", 1)[0]
        self.assertIn("retrieveConnectedPeripherals(", powered)
        self.assertIn("CBCentralManagerScanOptionAllowDuplicatesKey: true", powered)
        self.assertIn("deadline(30)", powered)
        scan = source.split("didDiscover peripheral:", 1)[1].split("func connect(", 1)[0]
        self.assertNotIn("deadline(", scan)
        self.assertIn("CBAdvertisementDataIsConnectable", scan)
        self.assertIn("CBAdvertisementDataServiceDataKey", scan)
        self.assertIn("candidates.firstIndex", scan)
        self.assertIn("TBPenModel.verified(data, expected: expected)", source)
        self.assertIn("guard identified != nil, let hid", source)
        self.assertNotIn("writeValue(", source)
        finish = source.split("private func finish(", 1)[1].split("\n    }", 1)[0]
        self.assertLess(finish.index("verified = model"), finish.index("active = false"))
        self.assertNotIn("cancelPeripheralConnection", finish)

    def test_manual_search_worker(self):
        driver = (DRIVER / "Tb710fuInputProbe.cpp").read_text(encoding="utf-8")
        parts = [
            r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include "Tb710fuNvt.h"
#include "Tb710fuPenSleep.h"
struct IOService { uint64_t getRegistryEntryID() { return 1; } };
Tb710fuPenSleep gPenSleep{};
uint32_t gKeysReady = 1, gStop = 0, workCalls = 0;
bool gPenSleepWork = true;
void thread_call_enter(bool work) { assert(work); ++workCalls; }
int tb710fu_pen_sleep_get(void);
static bool off, gUseGpioSpi, gPenActive;
static uint64_t ns = 123;
static unsigned failStart, failStop, failHaptics, logs;
static tb710fu_nvt_chip gChip;
static int gGeni;
static char events[64];
uint64_t now_ns() { return ns; }
bool tb710fu_backlight_is_off() { return off; }
void tb710fu_pen_dock_off() {}
void tb710fu_geni_recover(int*) {}
int tb710fu_pen_get(void);
void tb710fu_pen_pairing_set(int);
void tb710fu_nvt_pen_begin(tb710fu_nvt_pen_cmd *cmd, int mode) {
    *cmd = {};
    cmd->mode = mode;
    cmd->pending = 1;
}
void tb710fu_nvt_pen_step(tb710fu_nvt_chip*, tb710fu_nvt_pen_cmd *cmd, uint64_t now) {
    assert(now >= cmd->due_ns);
    if (!cmd->attempts++) {
        assert(logs < sizeof events - 1);
        events[logs++] = cmd->haptics ? (cmd->mode ? 'H' : 'h') : '0' + cmd->mode;
    } else {
        cmd->pending = 0;
        cmd->rc = ((cmd->mode == 2 && failStart) || (cmd->mode == 3 && failStop) ||
                   (cmd->haptics && failHaptics))
                ? TB710FU_NVT_ERR_TIMEOUT : TB710FU_NVT_OK;
    }
}
""",
            driver[driver.index("int gPenSleepEnabled ="):driver.index("void applyPenSleep(")],
            driver[driver.index("void endPenSleep("):driver.index("void prepareStandby()")],
            driver[driver.index('extern "C" uint64_t tb710fu_pen_sleep_token('):driver.index('extern "C" int tb710fu_double_tap_wake_get(')],
            driver[driver.index("volatile int32_t gPenEnabled"):driver.index("volatile uint32_t gPenHidReady")],
            driver[driver.index("void apply_pen_mode()"):driver.index("static uint16_t pen_report_word(")],
            driver[driver.index('extern "C" int tb710fu_pen_get('):driver.index('extern "C" size_t tb710fu_touch_status(')].replace('extern "C" ', ''),
            r"""
void complete() {
    assert(gPenCommand.pending);
    assert(pen_needs_service());
    const unsigned before = logs;
    ns = gPenCommand.due_ns - 1;
    service_pen_pairing();
    assert(gPenCommand.pending && logs == before);
    ++ns;
    service_pen_pairing();
    assert(!gPenCommand.pending);
}
void reset() {
    logs = 0;
    memset(events, 0, sizeof events);
    failStart = failStop = failHaptics = 0;
    off = gPenActive = false;
    gPenProManual = 0;
    gPenProUntilNs = 0;
    gPenProSent = 0;
    gPenProAck = -1;
    gPenLastCmdRc = -1;
    gPenDirty = gPenCmdPending = 0;
    gPenEnabled = 1;
    gPenPairActiveUntilNs = gPenPairUntilNs = 0;
    gPenCommand = {};
}
void cycle() {
    service_pen_pairing();
    complete();
}
void test_manual_profile() {
    reset();
    apply_pen_mode();
    cycle();
    gPenActive = true;
    tb710fu_pen_profile_set(1);
    service_pen_pairing();
    assert(tb710fu_pen_profile_get() && !tb710fu_pen_pro_get() && !strcmp(events, "1"));
    gPenActive = false;
    cycle();
    assert(!strcmp(events, "1H") && gPenProAck == 1 && !tb710fu_pen_pro_get());
    tb710fu_pen_pro_set(1);
    tb710fu_pen_profile_set(0);
    service_pen_pairing();
    assert(!strcmp(events, "1H") && tb710fu_pen_pro_get());
    tb710fu_pen_pro_set(0);
    cycle();
    assert(!strcmp(events, "1Hh"));
    tb710fu_pen_profile_set(1);
    failHaptics = 1;
    cycle();
    assert(!strcmp(events, "1HhH") && gPenProAck == 0);
    tb710fu_pen_profile_set(0);
    cycle();
    assert(!strcmp(events, "1HhHh") && gPenProAck == -1);
    tb710fu_pen_profile_set(1);
    char status[384];
    // The default only arms the entry path. A second notice shares its deadline.
    assert(tb710fu_pen_sleep_get() && tb710fu_pen_get() && tb710fu_pen_profile_get());
    assert(!gPenSleep.token() && !workCalls && !gPenSleep.starts);
    assert(tb710fu_pen_sleep_status(status, sizeof status));
    assert(!strcmp(status, "v=1 enabled=1 ready=1 pending=0 active=0 starts=0 attempts=0 missing=0 "
                           "rejected=0 busy=0 acquired=0 released=0 expired=0 tickles=0 last=0 latency_us=0 "
                           "changes=0 pen=1"));
    tb710fu_pen_sleep_set(1);
    beginPenSleep();
    const uint64_t deadline = gPenSleep.token();
    assert(deadline == ns + 4000000000ull && workCalls == 1);
    ++ns;
    beginPenSleep();
    assert(gPenSleep.token() == deadline && workCalls == 1 && gPenSleep.coalesced == 1);
    tb710fu_pen_sleep_set(0);
    tb710fu_pen_sleep_set(0);
    beginPenSleep();
    beginPenSleep();
    assert(!tb710fu_pen_sleep_get() && gPenSleep.starts == 1);
    assert(!gPenSleep.token() && tb710fu_pen_get() && tb710fu_pen_profile_get() && workCalls == 2);
    assert(tb710fu_pen_sleep_status(status,sizeof status) &&
           strstr(status,"enabled=0 ready=1 pending=0 active=0") && strstr(status,"changes=1 pen=1"));
    assert(!tb710fu_pen_sleep_status(status, 8));
    tb710fu_pen_sleep_set(1);
    beginPenSleep();
    tb710fu_pen_set(0);
    beginPenSleep();
    assert(!gPenSleep.token() && gPenSleepChanges == 2 && tb710fu_pen_sleep_get() && workCalls == 4);
    assert(tb710fu_pen_sleep_detail(status, sizeof status));
    assert(!strcmp(status, "v=1 starts=2 coalesced=1 acquired=0 released=0 filtered=0 last_held_us=0 "
                           "timeout=0 cancelled=0 refused=0 waking=0 relit=0 disabled=1 pen_off=1 stopped=0"));
    assert(!tb710fu_pen_sleep_detail(status, 8) && !tb710fu_pen_sleep_detail(nullptr, sizeof status));
    assert(!tb710fu_pen_profile_get());
    tb710fu_pen_set(1);
    off = false;
    ++ns;
    const uint64_t old = beginPenSleep();
    assert(old && old == tb710fu_pen_sleep_token());
    endPenSleep(Tb710fuPenSleep::Cancelled);
    ++ns;
    const uint64_t current = beginPenSleep();
    assert(current && current != old && !beginPenSleep());
    const auto calls = workCalls;
    tb710fu_pen_sleep_relit(old);
    endPenSleep(Tb710fuPenSleep::Refused, old);
    endPenSleep(Tb710fuPenSleep::Refused, 0);
    assert(tb710fu_pen_sleep_token() == current && workCalls == calls);
    tb710fu_pen_sleep_relit(current);
    assert(!tb710fu_pen_sleep_token() && workCalls == calls + 1);
}
void test_pro_link() {
    reset();
    tb710fu_pen_pro_set(1);
    service_pen_pairing();
    assert(!logs); // support has not been acknowledged yet
    apply_pen_mode();
    cycle();
    const uint64_t status = gPenCommandStatus;
    gPenActive = true;
    service_pen_pairing();
    assert(!strcmp(events, "1"));
    gPenActive = false;
    cycle();
    assert(!strcmp(events, "1H") && gPenProAck == 1 && gPenCommandStatus == status);
    ns += 30000000000ull;
    tb710fu_pen_pro_set(1);
    ns += 64999999999ull;
    service_pen_pairing();
    assert(!strcmp(events, "1H") && tb710fu_pen_pro_get());
    ++ns;
    assert(!tb710fu_pen_pro_get());
    cycle();
    assert(!strcmp(events, "1Hh") && gPenProAck == -1);
    // Discovery owns the same mailbox through stop and support restore.
    tb710fu_pen_pairing_set(1);
    cycle();
    tb710fu_pen_pro_set(1);
    service_pen_pairing();
    assert(!strcmp(events, "1Hh2"));
    tb710fu_pen_pairing_set(0);
    cycle();
    cycle();
    failHaptics = 1;
    cycle();
    for (int i = 0; i < 10; ++i) service_pen_pairing();
    assert(!strcmp(events, "1Hh231H") && gPenProAck == 0);
    assert(gPenLastCmdRc == TB710FU_NVT_OK && gPenCommandStatus == status);
    failHaptics = 0;
    apply_pen_mode();
    cycle();
    cycle();
    assert(!strcmp(events, "1Hh231H1H") && gPenProAck == 1);
    tb710fu_pen_set(0);
    cycle();
    assert(!tb710fu_pen_pro_get());
    tb710fu_pen_pro_set(1);
    tb710fu_pen_set(1);
    cycle();
    cycle();
    assert(!tb710fu_pen_pro_get() && !strcmp(events, "1Hh231H1H01h"));
    // A dark display, a stroke, or a disconnect during the ACK wait must
    // not generate a retry or a stale profile acknowledgement.
    for (int reason = 0; reason < 3; ++reason) {
        reset();
        apply_pen_mode();
        cycle();
        tb710fu_pen_pro_set(1);
        service_pen_pairing();
        off = reason == 0;
        gPenActive = reason == 1;
        if (reason == 2) tb710fu_pen_pro_set(0);
        ns = gPenCommand.due_ns;
        service_pen_pairing();
        if (reason != 2) {
            assert(!gPenCmdPending && !gPenCommand.pending && !strcmp(events, "1H"));
            off = gPenActive = false;
            service_pen_pairing();
        }
        complete();
        assert(!strcmp(events, reason == 1 ? "1HH" : "1Hh"));
        assert(tb710fu_pen_pro_get() == (reason == 1));
        assert(gPenProAck == (reason == 1 ? 1 : -1));
    }
}
void test_tip_hint() {
    reset();
    const uint8_t f0[] = {0xf0, 1, 2, 3, 4, 5, 6, 77};
    const uint8_t f1[] = {0xf1, 1, 2, 3, 4, 5, 6};
    const uint8_t zeros[] = {0xf0,0,0,0,0,0,0};
    const uint8_t ones[] = {0xf0,255,255,255,255,255,255};
    pen_tip_for_search(f0,sizeof f0,0);
    assert(!tb710fu_pen_search_tip() && !gPenTipPeer);
    tb710fu_pen_pairing_set(1);
    uint64_t first = gPenPairUntilNs;
    for (unsigned n = 0; n < 7; ++n) {
        pen_tip_for_search(f0,n,first);
        assert(!tb710fu_pen_search_tip());
    }
    pen_tip_for_search(f1,sizeof f1,first); assert(!tb710fu_pen_search_tip());
    pen_tip_for_search(zeros,sizeof zeros,first); assert(!tb710fu_pen_search_tip());
    pen_tip_for_search(ones,sizeof ones,first); assert(!tb710fu_pen_search_tip());
    pen_tip_for_search(f0,sizeof f0,first);
    assert(tb710fu_pen_search_tip() == 0x060504030201ull);
    off = true; assert(!tb710fu_pen_search_tip()); off = false;
    ++ns;
    tb710fu_pen_pairing_set(1);
    assert(!tb710fu_pen_search_tip());
    pen_tip_for_search(f0,sizeof f0,gPenPairUntilNs);
    ns = gPenPairUntilNs;
    assert(!tb710fu_pen_search_tip());
    service_pen_pairing();
    assert(!gPenTipPeer && !gPenTipUntilNs);
    tb710fu_pen_pairing_set(1);
    pen_tip_for_search(f0,sizeof f0,gPenPairUntilNs);
    tb710fu_pen_pairing_set(0);
    assert(!gPenTipPeer && !gPenTipUntilNs);
    reset();
}
void test_quiet_guard() {
    reset();
    for (unsigned i = 0; i < 256; ++i) {
        gPenCommand.pending = (i & 1u) != 0;
        gPenPairActiveUntilNs = i & 2u;
        gPenProSent = (i & 4u) ? -1 : 0;
        gPenDirty = i & 8u;
        gPenPairUntilNs = i & 16u;
        gPenTipUntilNs = i & 32u;
        gPenProUntilNs = i & 64u;
        gPenProManual = i & 128u;
        assert(pen_needs_service() == (i != 0));
    }
    gPenTipUntilNs = 0;
    reset();
    const uint8_t f0[] = {0xf0, 1, 2, 3, 4, 5, 6, 77};
    tb710fu_pen_pairing_set(1);
    pen_tip_for_search(f0, sizeof f0, gPenPairUntilNs);
    gPenPairUntilNs = 0; // stale tip without matching request
    assert(gPenTipUntilNs && gPenTipPeer && pen_needs_service());
    service_pen_pairing();
    assert(!gPenTipUntilNs && !gPenTipPeer && !logs && !pen_needs_service());
    tb710fu_pen_pairing_set(1);
    off = true;
    assert(pen_needs_service());
    service_pen_pairing();
    assert(!gPenPairUntilNs && !logs && !pen_needs_service());
    reset();
}
int main() {
    test_quiet_guard();
    test_tip_hint();
    test_manual_profile();
    test_pro_link();
    for (int mode = 0; mode <= 7; ++mode) {
        reset();
        off = true;
        tb710fu_pen_pairing_set(1);
        service_pen_pairing();
        assert(!logs);
        off = false;
        tb710fu_pen_set(0);
        tb710fu_pen_pairing_set(1);
        service_pen_pairing();
        complete();
        assert(!strcmp(events, "0") && !tb710fu_pen_pairing_get());
        tb710fu_pen_set(1);
        service_pen_pairing();
        complete();
        assert(!strcmp(events, "01"));
        reset();
        failStart = mode == 4;
        failStop = mode == 5;
        const uint64_t begin = ns;
        tb710fu_pen_pairing_set(1);
        if (mode == 6) {
            tb710fu_pen_pairing_set(0);
            service_pen_pairing();
            assert(!logs);
            continue;
        }
        service_pen_pairing();
        complete();
        assert(!strcmp(events, "2"));
        assert(uint8_t(gPenCommandStatus) == 2 && !(gPenCommandStatus & 0x100));
        assert(int32_t(gPenCommandStatus >> 32) == (failStart ? TB710FU_NVT_ERR_TIMEOUT : 0));
        if (mode != 4) {
            ns = begin + 29999999999ull;
            service_pen_pairing();
            assert(!strcmp(events, "2") && tb710fu_pen_pairing_get());
        }
        switch (mode) {
        case 0: ++ns; break;
        case 1: tb710fu_pen_pairing_set(0); break;
        case 2: off = true; break;
        case 3: tb710fu_pen_set(0); break;
        case 4: break;
        case 5: tb710fu_pen_pairing_set(0); break;
        case 7: tb710fu_pen_pairing_set(0); tb710fu_pen_pairing_set(1); break;
        }
        service_pen_pairing();
        complete();
        service_pen_pairing();
        complete();
        assert(!strcmp(events, mode == 3 ? "230" : "231"));
        if (mode == 7) {
            service_pen_pairing();
            complete();
            assert(!strcmp(events, "2312"));
            tb710fu_pen_pairing_set(0);
            service_pen_pairing();
            complete();
            service_pen_pairing();
            complete();
            assert(!strcmp(events, "231231"));
        }
        assert(!tb710fu_pen_pairing_get());
        const unsigned before = logs;
        off = false;
        service_pen_pairing();
        assert(logs == before);
    }
    // A search arriving during the support ACK cannot take the mailbox.
    reset();
    apply_pen_mode();
    service_pen_pairing();
    tb710fu_pen_pairing_set(1);
    complete();
    service_pen_pairing();
    assert(!strcmp(events, "12"));
    // A disabled pen cancels an unacknowledged start at the next safe time.
    tb710fu_pen_set(0);
    service_pen_pairing();
    assert(!strcmp(events, "12"));
    ns = gPenCommand.due_ns;
    service_pen_pairing();
    complete();
    service_pen_pairing();
    complete();
    assert(!strcmp(events, "1230"));
}
""",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "pen-pair.cpp"
            src.write_text("\n".join(parts), encoding="utf-8")
            binary = src.with_suffix(".exe")
            subprocess.run([*shlex.split(os.environ.get("CXX", "c++")),
                            *shlex.split(os.environ.get("CXXFLAGS", "")), "-std=c++17", "-I", str(DRIVER),
                            str(src), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
