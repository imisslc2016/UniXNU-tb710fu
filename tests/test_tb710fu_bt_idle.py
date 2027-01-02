# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the board H4 worker and shim with scripted TTY and GENI events."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
BT_DIR = REPO_ROOT / "package" / "Tb710fuBluetooth"


def extract_worker_slice():
    src = (BT_DIR / "Tb710fuBluetooth.cpp").read_text(encoding="utf-8")
    start = src.index("    static uint64_t bridgeSession;")
    end = src.index("\n}\n\n}  // namespace", start)
    return src[start:end]


def session_helpers():
    src = (BT_DIR / "Tb710fuBtTty.c").read_text(encoding="utf-8")
    start = src.index("uint64_t qbt_transport_session_state(")
    return src[start:src.index("bool qbt_transport_active(", start)]


HARNESS = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include "Tb710fuBluetoothGeni.h"
#include "Tb710fuBluetoothHciShim.h"
#include "qbt_transport.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define btprintf(...) do { if (gLog) printf("TB710FU BT: " __VA_ARGS__); } while (0)

static bool gLog = false, gBacklightOff = false, gTtyStalled = false;
static bool gFailNextWrite = false, gBumpTicketOnRead = false, gIbsArmAckOn3 = false;
static TbBtGeni gGeni = {};
static int32_t native_tb710fu_bt_stats[24] = {};
static uint64_t gBtIdleEvent = 0, gSession = 0, gNowNs = 1000000ull, gIbsDl2 = 0;
static Tb710fuBtVscShim gVscShim = {};
static int gReadErr = TB_BT_GENI_OK;
static uint32_t gDuplexWrites = 0, gIgnoreCtsWrites = 0;
static uint32_t gIbsPostReads = 0, gIbsSavedPostReads = 0;
static uint32_t gTickCount = 0, gReadsSinceWait = 0, gStopAfter = 0;
static uint32_t gTickReads[1300] = {}, gTickWaits[1300] = {};
static std::vector<uint8_t> gRxQ, gTxQ, gTtyRx, gUartTx;
struct Stop {};
static uint32_t gTakes[1300] = {};
static bool slowFifo;
static void (*gHook)(uint32_t) = nullptr;

int qbt_le_compat = 0, qbt_sco_block = 0;
uint32_t qbt_le_sequence = 0, qbt_le_counts[QBT_LE_COUNTERS] = {};

static uint64_t nowNs() { gNowNs += 1000ull; return gNowNs; }
static void delayUs(uint32_t us) {
    gNowNs += uint64_t(us) * 1000ull;
    if (gIgnoreCtsWrites == 2u && gIbsDl2 && gNowNs + 1000ull >= gIbsDl2) gIbsPostReads = 0;
}
static void btIdleWait(uint64_t, uint32_t ms) {
    if (gTickCount < 1300u) { gTickReads[gTickCount] = gReadsSinceWait; gTickWaits[gTickCount] = ms; }
    gReadsSinceWait = 0;
    ++gTickCount;
    if (gHook) gHook(gTickCount);
    gNowNs += uint64_t(ms) * 1000000ull;
    if (gTickCount >= gStopAfter) throw Stop{};
}

extern "C" bool tb710fu_backlight_is_off(void) { return gBacklightOff; }
extern "C" void qbt_transport_sco_report(const struct qbt_sco_stats *) {}
static struct {
    bool open, closing;
    int boot;
    uint64_t session;
    uint32_t tx_len;
} bt_tty;
static bool bt_tty_lock;
static void lck_mtx_lock(bool *held) {
    CHECK(!*held);
    *held = true;
    bt_tty.open = gSession != 0;
    bt_tty.session = gSession;
    bt_tty.tx_len = uint32_t(gTxQ.size());
}
static void lck_mtx_unlock(bool *held) { CHECK(*held); *held = false; }
__SESSION__
extern "C" uint32_t qbt_transport_receive_session(uint64_t, const uint8_t *p, uint32_t n) {
    if (gTtyStalled) return 0;
    gTtyRx.insert(gTtyRx.end(), p, p + n);
    return n;
}
extern "C" uint32_t qbt_transport_tx_take_session(uint64_t, uint8_t *p, uint32_t n) {
    ++gTakes[gTickCount];
    const uint32_t k = n < gTxQ.size() ? n : uint32_t(gTxQ.size());
    if (k) { memcpy(p, gTxQ.data(), k); gTxQ.erase(gTxQ.begin(), gTxQ.begin() + k); }
    return k;
}
extern "C" int tb_bt_geni_read(TbBtGeni *, uint8_t *out, uint32_t cap, uint32_t *got) {
    ++gReadsSinceWait;
    if (slowFifo) { slowFifo = false; gNowNs += 49000ull; }
    if (gIgnoreCtsWrites == 2u) ++gIbsPostReads;
    if (gBumpTicketOnRead) { gBumpTicketOnRead = false; __atomic_fetch_add(&gBtIdleEvent, 1ull, __ATOMIC_RELEASE); }
    if (gReadErr != TB_BT_GENI_OK) { *got = 0; return gReadErr; }
    const uint32_t k = cap < gRxQ.size() ? cap : uint32_t(gRxQ.size());
    if (k) { memcpy(out, gRxQ.data(), k); gRxQ.erase(gRxQ.begin(), gRxQ.begin() + k); }
    *got = k;
    return TB_BT_GENI_OK;
}
extern "C" int tb_bt_geni_write_duplex(TbBtGeni *, const uint8_t *p, uint32_t n, TbBtGeniRx *) {
    ++gDuplexWrites;
    if (gFailNextWrite) { gFailNextWrite = false; return 0; }
    gUartTx.insert(gUartTx.end(), p, p + n);
    return int(n);
}
extern "C" int tb_bt_geni_write_ignore_cts(TbBtGeni *, const uint8_t *, uint32_t) {
    ++gIgnoreCtsWrites;
    if (gIgnoreCtsWrites == 2u) gIbsDl2 = gNowNs + 25001000ull;
    if (gIgnoreCtsWrites == 3u) {
        gIbsSavedPostReads = gIbsPostReads;
        if (gIbsArmAckOn3) gRxQ.push_back(0xfcu);
    }
    return 1;
}

static void runSlice() {
__WORKER_SLICE__
}
static void runCase(uint32_t ticks, void (*hook)(uint32_t)) {
    gStopAfter = ticks; gHook = hook;
    try { runSlice(); } catch (Stop &) {}
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const char *name = argv[1];
    gSession = 1;
    bt_tty.boot = 1;
    CHECK(!qbt_transport_session());
    bt_tty.boot = 0;
    bt_tty.closing = true;
    CHECK(!qbt_transport_session());
    bt_tty.closing = false;
    CHECK(qbt_transport_session() == 1 && !bt_tty_lock);
    if (!strcmp(name, "idle_tiers")) {
        runCase(408, [](uint32_t t) { if (t == 405) gBacklightOff = true; });
        for (uint32_t i = 0; i < 39; ++i) CHECK(gTickWaits[i] == 1 && gTickReads[i] == 2);
        for (uint32_t i = 39; i < 399; ++i) CHECK(gTickWaits[i] == 4 && gTickReads[i] == 2);
        CHECK(gTickWaits[399] == 16 && gTickReads[399] == 2);
        for (uint32_t i = 400; i < 405; ++i) CHECK(gTickWaits[i] == 16 && gTickReads[i] == 1);
        for (uint32_t i = 405; i < 408; ++i) CHECK(gTickWaits[i] == 80 && gTickReads[i] == 1);
        CHECK(gTakes[399] == 1);
        for (uint32_t i = 400; i < 408; ++i) CHECK(gTakes[i] == 0);
    } else if (!strcmp(name, "preempted")) {
        runCase(403, [](uint32_t t) { if (t == 401) slowFifo = true; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 2 && gTickReads[402] == 1);
        CHECK(gTakes[400] == 0 && gTakes[401] == 1 && gTakes[402] == 0);
    } else if (!strcmp(name, "pending")) {
        runCase(406, [](uint32_t t) {
            if (t == 401) gVscShim.le.waitCredit = true;
            if (t == 402) { gVscShim.le.waitCredit = false; gTxQ = {0x01}; }
            if (t == 405) {
                CHECK(gVscShim.txHave == 1);
                gTxQ = {0x09, 0x10, 0x00};
            }
        });
        CHECK(gTickReads[401] == 2 && gTickReads[402] == 2);
        CHECK(gTickReads[403] == 2 && gTickReads[404] == 2);
        CHECK(gDuplexWrites == 1 && gTickWaits[405] == 1);
        CHECK(gUartTx == std::vector<uint8_t>({0x01, 0x09, 0x10, 0x00}));
    } else if (!strcmp(name, "closed")) {
        gSession = 0;
        runCase(10, nullptr);
        for (uint32_t i = 0; i < 10; ++i) CHECK(gTickWaits[i] == 100 && gTickReads[i] == 1);
    } else if (!strcmp(name, "session_change")) {
        runCase(403, [](uint32_t t) { if (t == 401) gSession = 2; if (t == 402) gSession = 0; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 2 && gTickWaits[401] == 1);
        CHECK(gTickReads[402] == 1 && gTickWaits[402] == 100);
    } else if (!strcmp(name, "rx_activity")) {
        runCase(403, [](uint32_t t) { if (t == 401) gRxQ = {0x04, 0xff, 0x01, 0xaa}; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 4 && gTickWaits[401] == 1 && gTtyRx.size() == 4);
    } else if (!strcmp(name, "tx_activity")) {
        runCase(402, [](uint32_t t) { if (t == 401) gTxQ = {0x01, 0x09, 0x10, 0x00}; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 4 && gTickWaits[401] == 1);
        CHECK(gDuplexWrites == 1 && gUartTx == std::vector<uint8_t>({0x01, 0x09, 0x10, 0x00}));
    } else if (!strcmp(name, "vsc_activity")) {
        runCase(402, [](uint32_t t) { if (t == 401) gTxQ = {0x01, 0x01, 0xfc, 0x00}; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 4 && gTickWaits[401] == 1);
        CHECK(gDuplexWrites == 0 && gTtyRx.size() == 7);
    } else if (!strcmp(name, "geni_fault")) {
        runCase(403, [](uint32_t t) { gReadErr = (t == 401) ? TB_BT_GENI_ERROR : TB_BT_GENI_OK; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 2 && gTickWaits[401] == 16);
        CHECK(native_tb710fu_bt_stats[1] == -TB_BT_GENI_ERROR && gTickReads[402] == 1);
    } else if (!strcmp(name, "short_tx")) {
        runCase(805, [](uint32_t t) { if (t == 401) { gTxQ = {0x01, 0x09, 0x10, 0x00}; gFailNextWrite = true; } });
        CHECK(gDuplexWrites == 1);
        for (uint32_t i = 801; i < 805; ++i) CHECK(gTickWaits[i] == 16 && gTickReads[i] == 2);
    } else if (!strcmp(name, "stalled_tty")) {
        runCase(806, [](uint32_t t) {
            if (t == 401) { gTtyStalled = true; gRxQ = {0x04, 0xff, 0x01, 0x55}; }
            if (t == 805) { CHECK(gVscShim.rxLen == 4); gTtyStalled = false; }
        });
        for (uint32_t i = 801; i < 805; ++i) CHECK(gTickWaits[i] == 16 && gTickReads[i] == 2);
        CHECK(gTickReads[805] == 2 && gTtyRx.size() == 4);
    } else if (!strcmp(name, "partial_frame")) {
        runCase(1210, [](uint32_t t) {
            if (t == 401) gRxQ = {0x04, 0xff};
            if (t == 805) { CHECK(gVscShim.rxFramer.pos == 2); gRxQ = {0x01, 0x77}; }
        });
        for (uint32_t i = 801; i < 805; ++i) CHECK(gTickWaits[i] == 16 && gTickReads[i] == 2);
        for (uint32_t i = 1206; i < 1210; ++i) CHECK(gTickWaits[i] == 16 && gTickReads[i] == 1);
    } else if (!strcmp(name, "ticket_change")) {
        runCase(403, [](uint32_t t) { if (t == 401) gBumpTicketOnRead = true; });
        CHECK(gTickReads[400] == 1 && gTickReads[401] == 2 && gTickReads[402] == 1);
    } else if (!strcmp(name, "ibs_retry")) {
        runCase(402, [](uint32_t t) {
            if (t == 401) { gRxQ = {0xfe}; gTxQ = {0x01, 0x09, 0x10, 0x00}; gIbsArmAckOn3 = true; }
        });
        CHECK(gIgnoreCtsWrites == 3 && gIbsSavedPostReads == 2 && gDuplexWrites == 1);
        CHECK(!gVscShim.txReady && gUartTx == std::vector<uint8_t>({0x01, 0x09, 0x10, 0x00}));
        CHECK(gTickWaits[401] == 1);
    } else {
        return 2;
    }
    return 0;
}
"""


class Tb710fuBtIdleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmpdir.cleanup)
        root = Path(cls.tmpdir.name)
        stub = REPO_ROOT / "tests" / "stubs"
        cpp = root / "bt_idle_replay.cpp"
        cls.exe = root / ("bt_idle_replay.exe" if os.name == "nt" else "bt_idle_replay")
        worker = HARNESS.replace("__WORKER_SLICE__", extract_worker_slice())
        cpp.write_text(worker.replace("__SESSION__", session_helpers()), encoding="utf-8")
        cxx = shlex.split(os.environ.get("CXX", "c++"))
        cxxflags = shlex.split(os.environ.get("CXXFLAGS", ""))
        cmd = cxx + ["-std=c++17", *cxxflags, "-I", str(BT_DIR), "-idirafter", str(stub), str(cpp), "-o", str(cls.exe)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f"compile failed ({res.returncode}):\n{res.stdout}\n{res.stderr}")

    def _run(self, case):
        res = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=12)
        self.assertEqual(res.returncode, 0, msg=f"{case} failed:\n{res.stdout}\n{res.stderr}")

    def test_idle_tiers(self): self._run("idle_tiers")
    def test_preempted(self): self._run("preempted")
    def test_pending(self): self._run("pending")
    def test_closed(self): self._run("closed")
    def test_session_change(self): self._run("session_change")
    def test_rx_activity(self): self._run("rx_activity")
    def test_tx_activity(self): self._run("tx_activity")
    def test_vsc_activity(self): self._run("vsc_activity")
    def test_geni_fault(self): self._run("geni_fault")
    def test_short_tx(self): self._run("short_tx")
    def test_stalled_tty(self): self._run("stalled_tty")
    def test_partial_frame(self): self._run("partial_frame")
    def test_ticket_change(self): self._run("ticket_change")
    def test_ibs_retry(self): self._run("ibs_retry")


if __name__ == "__main__":
    unittest.main()
