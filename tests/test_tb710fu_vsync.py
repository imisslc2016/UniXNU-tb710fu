"""Exercise internal and external VSync pacing isolation and counters."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS_HEAD = r"""
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>
#include "Tb710fuPowerPolicy.h"
namespace {
constexpr uintptr_t kLegacySwapNotifyDispatchFixture = 0x1000u;
uintptr_t gIoavSlide = 0x2000u;
volatile uint64_t gFrames, gVsyncSends, gVsyncDelivered;
uint32_t native_legacy_swapstat[16], gExtStats[16], gBacklightGen;
bool gVsyncLogged, gSenderAvailable = true, gBacklightOff, gExtConnected;
uint64_t gNowNs, gTouchNs, gExtHotplugGuardUntil;
int gPowerMode;
unsigned gLogCalls, gPolicyQueries;
struct Event { void *disp; uint64_t ts, cont, iv; };
std::vector<Event> gEvents;
int mockPrintf(const char *, ...) { ++gLogCalls; return 0; }
uint32_t tb710fu_backlight_power_gen() { ++gPolicyQueries; return gBacklightGen; }
bool tb710fu_ext_display_connected() { ++gPolicyQueries; return gExtConnected; }
uint64_t mach_absolute_time() { ++gPolicyQueries; return gNowNs; }
uint64_t tb710fu_touch_last_mach() { ++gPolicyQueries; return gTouchNs; }
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }
void recordSend(void *d, uint64_t t, uint64_t c, uint64_t iv) { gEvents.push_back({d, t, c, iv}); }
template <typename Fn> Fn legacyFamilyFunction(uintptr_t f) {
    assert(f == kLegacySwapNotifyDispatchFixture); return gSenderAvailable ? recordSend : nullptr;
}
"""

HARNESS_MAIN = r"""
namespace {
int primaryObj;
ExternalDisplay ext;
void reset(int mode, uint64_t nowNs, uint64_t touchNs, bool sender = true) {
    gPromotionMode = mode; gPromoDiv = 1u; gPromoSkipped = 0u; gCadence = {};
    gPromoSkipCount = 0u; gVsyncSends = 0u; gVsyncDelivered = 0u; gFrames = 0u;
    native_legacy_swapstat[0] = 0u; native_legacy_swapstat[9] = 0u;
    gVsyncLogged = false; gSenderAvailable = sender; gBacklightOff = false; gExtConnected = false;
    gBacklightGen = 1u; gPowerMode = TbPower::Balanced; gExtHotplugGuardUntil = 0u;
    gNowNs = nowNs; gTouchNs = touchNs; gLogCalls = 0u; gPolicyQueries = 0u; gEvents.clear(); ext = {};
}
void prime(uint64_t iv, uint64_t workAge, uint64_t onsetAge, uint32_t hist, bool presented) {
    const uint32_t flips = native_legacy_swapstat[9] + static_cast<uint32_t>(gFrames);
    gCadence = {gNowNs, gNowNs - workAge, gNowNs - onsetAge, iv, 0ull, gBacklightGen,
                native_legacy_swapstat[0] + flips, flips, hist, gBacklightOff, presented};
}
}  // namespace
int main() {
    const uint64_t ms = 1000000ull, iv60 = 16666667ull, ivDp = 16683333ull, iv120 = 8333333ull, iv144 = 6944444ull;
    reset(1, 5000 * ms, 0, true); // No display / no sender & DP gate off.
    native_legacy_vsync_notify(nullptr, 10, 20, iv60); gSenderAvailable = false;
    native_legacy_vsync_notify(&primaryObj, 30, 40, iv60); ext.handleVsyncOnGate(50, 60, true);
    ext.connected = false; ext.handleVsyncOnGate(70, 80, true);
    assert(gVsyncSends == 3 && !gVsyncDelivered && !gPromoSkipped && !gPolicyQueries &&
           gEvents.empty() && gLogCalls == 1 && ext.lastVsyncSent == 50);

    reset(1, 5000 * ms, 0); ext.vsyncInterval = ivDp; // External alone: no promo reads/skips.
    for (size_t i = 0; i < 6; ++i) ext.handleVsyncOnGate(1000ull + i * 100ull, 9000ull + i * 100ull, true);
    assert(gEvents.size() == 6 && gVsyncSends == 6 && gVsyncDelivered == 6 && !gPromoSkipped &&
           gPromoDiv == 1u && !gPromoSkipCount && !gPolicyQueries && gLogCalls == 1);
    for (size_t i = 0; i < 6; ++i) assert(gEvents[i].disp == &ext && gEvents[i].ts == 1000ull + i * 100ull &&
                                          gEvents[i].cont == 9000ull + i * 100ull && gEvents[i].iv == ivDp);

    for (int rev : {0, 1}) for (unsigned d : {2u, 4u}) { // Interleaved equal Hz (both orders).
        reset(1, 3000 * ms, 1000 * ms); ext.vsyncInterval = ivDp;
        if (d == 2u) { gPowerMode = TbPower::Saver; native_legacy_swapstat[0] = 1u; prime(iv60, iv60, iv60, 0u, false); }
        else { gFrames = 1u; prime(iv60, 500 * ms, 500 * ms, 0u, true); }
        for (unsigned i = 0; i < 12; ++i) {
            const uint64_t ts = ms + uint64_t(i) * iv60, ct = ts + 777ull;
            gNowNs += iv60;
            if (rev) { ext.handleVsyncOnGate(ts + 1, ct + 1, true); native_legacy_vsync_notify(&primaryObj, ts, ct, iv60); }
            else { native_legacy_vsync_notify(&primaryObj, ts, ct, iv60); ext.handleVsyncOnGate(ts + 1, ct + 1, true); }
        }
        unsigned pSeen = 0, eSeen = 0;
        for (const auto &e : gEvents) {
            if (e.disp == &primaryObj) { assert(e.iv == iv60 * d); ++pSeen; }
            else { const uint64_t ts = ms + uint64_t(eSeen++) * iv60 + 1;
                   assert(e.disp == &ext && e.ts == ts && e.cont == ts + 777ull && e.iv == ivDp); }
        }
        assert(gPromoDiv == d && pSeen == 12u / d && eSeen == 12u && gVsyncSends == 24u &&
               gVsyncDelivered == pSeen + eSeen && gPromoSkipped == 12u - pSeen);
    }

    reset(2, 4000 * ms, 0); ext.vsyncInterval = iv60; prime(iv144, 500 * ms, 500 * ms, 0u, false); // Unequal rates.
    uint64_t nextP = 0, nextE = 0, eIdx = 0, eSeen = 0; unsigned pSeen = 0;
    for (unsigned i = 0; i < 25; ++i) {
        gNowNs += iv144;
        native_legacy_vsync_notify(&primaryObj, nextP, nextP + 5, iv144); nextP += iv144;
        if (nextP >= nextE) { ext.handleVsyncOnGate(nextE, nextE + 9, true); nextE += iv60; ++eIdx; }
    }
    for (const auto &e : gEvents) {
        if (e.disp == &primaryObj) { assert(e.iv == iv144 * 5u); ++pSeen; }
        else { assert(e.disp == &ext && e.ts == eSeen * iv60 && e.cont == eSeen * iv60 + 9 && e.iv == iv60); ++eSeen; }
    }
    assert(gPromoDiv == 5u && pSeen == 5 && eSeen == eIdx && eIdx > 0 &&
           gVsyncSends == 25ull + eIdx && gVsyncDelivered == pSeen + eSeen && gPromoSkipped == 20u);

    reset(3, 4000 * ms, 0); prime(iv144, 500 * ms, 500 * ms, 0u, false); // Primary alone (div=6) & off mode.
    for (unsigned i = 0; i < 12; ++i) { gNowNs += iv144; native_legacy_vsync_notify(&primaryObj, i * iv144, i * iv144, iv144); }
    assert(gPromoDiv == 6u && gEvents.size() == 2 && gEvents[0].iv == iv144 * 6u && gPromoSkipped == 10);
    reset(0, 5000 * ms, 0);
    for (unsigned i = 0; i < 4; ++i) { native_legacy_vsync_notify(&primaryObj, i, i, iv60); ext.handleVsyncOnGate(100ull + i, 200ull + i, true); }
    assert(gPromoDiv == 1u && !gPromoSkipped && gVsyncSends == 8 && gVsyncDelivered == 8);

    reset(1, 5000 * ms, 0); // Forced full on init, long gap, gen, rate, backwards clock & ext unaffected.
    native_legacy_vsync_notify(&primaryObj, 1, 1, iv60); assert(gPromoDiv == 1u);
    prime(iv60, 500 * ms, 500 * ms, 0u, false); gNowNs += iv60;
    native_legacy_vsync_notify(&primaryObj, 2, 2, iv60); assert(gPromoDiv == 4u);
    gNowNs += 101 * ms; native_legacy_vsync_notify(&primaryObj, 3, 3, iv60); assert(gPromoDiv == 1u);
    prime(iv60, 500 * ms, 500 * ms, 0u, false); ++gBacklightGen; gNowNs += iv60;
    native_legacy_vsync_notify(&primaryObj, 4, 4, iv60); assert(gPromoDiv == 1u);
    prime(iv60, 500 * ms, 500 * ms, 0u, false); gNowNs += iv120;
    native_legacy_vsync_notify(&primaryObj, 5, 5, iv120); assert(gPromoDiv == 1u);
    prime(iv120, 500 * ms, 500 * ms, 0u, false); gNowNs -= 1u;
    native_legacy_vsync_notify(&primaryObj, 6, 6, iv120); ext.handleVsyncOnGate(7, 8, true);
    assert(gPromoDiv == 1u && gPromoSkipped == 1 && gVsyncDelivered == 6 &&
           gEvents.back().disp == &ext && gEvents.back().iv == iv60);

    reset(1, 5000 * ms, 5000 * ms - 1470 * ms); prime(iv60, 500 * ms, 500 * ms, 0u, false); // Touch hold & expiry.
    gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 1, 1, iv60); assert(gPromoDiv == 1u && gVsyncDelivered == 1);
    gNowNs += 20 * ms; native_legacy_vsync_notify(&primaryObj, 2, 2, iv60); assert(gPromoDiv == 4u && gPromoSkipped == 1);

    reset(1, 5000 * ms, 0); prime(iv120, 500 * ms, 500 * ms, 0u, false); // Cold validated submit before flip.
    gNowNs += iv120; native_legacy_vsync_notify(&primaryObj, 1, 1, iv120); assert(gPromoDiv == 4u);
    gNowNs += iv120; ++native_legacy_swapstat[0]; native_legacy_vsync_notify(&primaryObj, 2, 2, iv120);
    assert(gPromoDiv == 1u && gCadence.onsetNs == gNowNs && gCadence.workNs == gNowNs && !gCadence.presented);

    reset(1, 5000 * ms, 0); gPowerMode = TbPower::Saver; prime(iv120, 500 * ms, 500 * ms, 0u, false); // Sparse cursor.
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 1, 1, iv120);
    assert(gPromoDiv == 1u && gCadence.presented);
    gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 2, 2, iv120); assert(gPromoDiv == 4u);
    reset(1, 5000 * ms, 0); gPowerMode = TbPower::Saver; prime(iv120, 500 * ms, 500 * ms, 0u, false); // Late pending fence.
    gNowNs += iv120; ++native_legacy_swapstat[0]; native_legacy_vsync_notify(&primaryObj, 1, 1, iv120);
    assert(gPromoDiv == 1u && !gCadence.presented);
    gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 2, 2, iv120); assert(gPromoDiv == 2u);
    for (unsigned i = 0; i < 6u; ++i) { gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 3u + i, 3u + i, iv120); }
    assert(gPromoDiv == 4u);
    reset(1, 5000 * ms, 0); gPowerMode = TbPower::Saver; prime(iv120, 500 * ms, 500 * ms, 0u, false); // Validation after sparse flip.
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 1, 1, iv120);
    assert(gPromoDiv == 1u && gCadence.presented);
    gNowNs += 20 * ms; ++native_legacy_swapstat[0]; native_legacy_vsync_notify(&primaryObj, 2, 2, iv120);
    assert(gPromoDiv == 2u && !gCadence.presented);
    gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 3, 3, iv120); assert(gPromoDiv == 2u);
    gNowNs += 50 * ms; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 4, 4, iv120);
    assert(gPromoDiv == 2u && gCadence.presented);
    for (unsigned i = 0; i < 6u; ++i) { gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 5u + i, 5u + i, iv120); assert(gPromoDiv == 2u); }
    gNowNs += 50 * ms; native_legacy_vsync_notify(&primaryObj, 11, 11, iv120); assert(gPromoDiv == 4u);

    reset(1, 5000 * ms, 0); prime(iv120, 0u, 20 * ms, 0x2au, true); // Onset guard, video half, high-rate & gap fail.
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 1, 1, iv120); assert(gPromoDiv == 1u);
    reset(1, 5000 * ms, 0); prime(iv120, 0u, 60 * ms, 0x24u, true);
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 2, 2, iv120); assert(gPromoDiv == 2u);
    reset(1, 5000 * ms, 0); prime(iv120, 0u, 60 * ms, 0x0fu, true);
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 3, 3, iv120); assert(gPromoDiv == 1u);
    reset(1, 5000 * ms, 0); prime(iv120, 0u, 60 * ms, 0xfeu, true);
    gNowNs += 13 * ms; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 4, 4, iv120);
    assert(gPromoDiv == 1u); // one missed tick is not a long stall
    gNowNs += 26 * ms; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 5, 5, iv120);
    assert(gPromoDiv == 2u && gCadence.history == 1u);
    reset(1, 5000 * ms, 0); gPowerMode = TbPower::Performance; prime(iv120, 0u, 60 * ms, 0x2au, true);
    gNowNs += iv120; ++native_legacy_swapstat[9]; native_legacy_vsync_notify(&primaryObj, 5, 5, iv120); assert(gPromoDiv == 1u);

    // Half-rate producer. Offer one additional message, preserve phase, then back off.
    reset(1, 5000 * ms, 0); prime(iv120, 0u, 70 * ms, 0x2au, true);
    for (unsigned i = 0; i < 18; ++i) {
        gNowNs += iv120;
        if (!(i & 1u)) ++native_legacy_swapstat[9];
        native_legacy_vsync_notify(&primaryObj, i, i, iv120);
        assert(gPromoDiv == ((i < 2 || i >= 16) ? 1u : 2u));
    }
    assert(gEvents.size() == 11u);
    for (const Event &e : gEvents) assert(e.ts == 0 || e.ts == 16 || (e.ts & 1u));

    // If the renderer uses the extra message, continue at full rate.
    reset(1, 5000 * ms, 0); prime(iv144, 0u, 70 * ms, 0x2au, true);
    for (unsigned i = 0; i < 24; ++i) {
        gNowNs += iv144;
        ++native_legacy_swapstat[9];
        native_legacy_vsync_notify(&primaryObj, i, i, iv144);
        assert(gPromoDiv == 1u && gVsyncDelivered == i + 1u);
    }

    reset(1, 5000 * ms, 0); prime(iv60, 0u, 60 * ms, 0x01u, true); // 60Hz Balanced vs Saver vs explicit modes.
    gNowNs += iv60; ++native_legacy_swapstat[0]; native_legacy_vsync_notify(&primaryObj, 6, 6, iv60); assert(gPromoDiv == 1u);
    gPowerMode = TbPower::Saver; gNowNs += iv60; ++native_legacy_swapstat[0];
    native_legacy_vsync_notify(&primaryObj, 7, 7, iv60); assert(gPromoDiv == 2u);
    for (int m : {2, 3}) {
        reset(m, 5000 * ms, 0); gPowerMode = TbPower::Performance; prime(iv60, 0u, 60 * ms, 0x01u, true);
        gNowNs += iv60; ++native_legacy_swapstat[0]; native_legacy_vsync_notify(&primaryObj, 8, 8, iv60); assert(gPromoDiv == 2u);
    }

    reset(1, 5000 * ms, 0); prime(iv60, 500 * ms, 500 * ms, 0u, false); // Dark quiet, hotplug guard & active external.
    gBacklightOff = true; gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 1, 1, iv60); assert(gPromoDiv == 1u);
    prime(iv60, 100 * ms, 100 * ms, 0u, false); gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 2, 2, iv60); assert(gPromoDiv == 1u);
    prime(iv60, 500 * ms, 500 * ms, 0u, false); gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 3, 3, iv60); assert(gPromoDiv == 4u);
    gExtHotplugGuardUntil = gNowNs + 1000 * ms; gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 4, 4, iv60); assert(gPromoDiv == 1u);
    gExtHotplugGuardUntil = gNowNs; gExtConnected = true; gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 5, 5, iv60); assert(gPromoDiv == 1u);
    gExtConnected = false; gNowNs += iv60; native_legacy_vsync_notify(&primaryObj, 6, 6, iv60); assert(gPromoDiv == 4u);
}
"""


class VsyncPacing(unittest.TestCase):
    def test_internal_external_vsync_isolation(self):
        gop = (ROOT / "package/GopDisplaySupport.cpp").read_text()
        ext = (ROOT / "package/Tb710fuExternalDisplay.cpp").read_text()
        promo = gop[gop.index("int gPromotionMode = 1;"):gop.index("int promotionSysctl(")]
        vsync = gop[gop.index('extern "C" void native_legacy_gpu_fallback_observed('):
                    gop.index('extern "C" bool native_legacy_set_refresh_properties(')]
        gate = ext[ext.index("void handleVsyncOnGate("):ext.index("bool presentSwapRequestLocked(")]
        ext_struct = ("struct ExternalDisplay {\n"
                      "    bool stopping{}, connected = true, powered = true, outputFailed{}, draining{}, swapInFlight{};\n"
                      "    uint32_t irqSeq{}, handledIrqSeq{}; uint64_t lastVsyncSent{}, vsyncInterval = 16666667ull;\n"
                      "    void armFallbackVsyncLocked() {} void checkLatchOnGate(uint64_t) {}\n"
                      "    bool pendingSwapRequest() { return false; } void kickOnceLocked() {}\n" + gate + "};\n")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "vsync.cpp"
            src.write_text("\n".join([HARNESS_HEAD, promo, "}  // namespace",
                                      'extern "C" bool tb710fu_backlight_is_off() { ++gPolicyQueries; return gBacklightOff; }',
                                      'extern "C" int tb710fu_power_mode(void) { ++gPolicyQueries; return gPowerMode; }',
                                      "#define printf mockPrintf",
                                      vsync, "#undef printf", ext_struct, HARNESS_MAIN]))
            exe = src.with_suffix(".exe")
            subprocess.run([*shlex.split(os.environ.get("CXX", "c++")), *shlex.split(os.environ.get("CXXFLAGS", "")),
                            "-UNDEBUG", "-std=c++17", f"-I{ROOT / 'package'}", str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
