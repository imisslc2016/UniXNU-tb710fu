// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuInput/Tb710fuStandby.h"
#include "../package/GopPanelPower.h"
#include <cassert>
#include <cstdio>

static void panelPower()
{
    Tb710fuPanelPower panel{};
    bool masked = false;
    unsigned off = 0, on = 0;
    auto mask = [&](bool quiet) { assert(masked != quiet); masked = quiet; };
    auto send = [&](unsigned cmd) {
        assert(masked && !panel.canSwitch());
        if (cmd == 0x28) {
            ++off;
            return 5u; // Display Off might have latched despite a timeout.
        }
        assert(cmd == 0x29);
        return ++on < 3 ? 5u : 1u;
    };
    assert(panel.canSwitch() && panel.resume(send, mask) == 0);
    assert(panel.suspend(send, mask) == 5 && masked && !panel.canSwitch());
    assert(panel.suspend(send, mask) == 0 && off == 1);
    assert(panel.resume(send, mask) == 5 && on == 2 && !masked && !panel.canSwitch());
    assert(panel.resume(send, mask) == 1 && on == 3 && !masked && panel.canSwitch());
    assert(panel.resume(send, mask) == 0 && on == 3 && !masked);
    auto ok = [](unsigned) { return 1u; };
    assert(panel.suspend(ok, mask) == 1 && !panel.canSwitch());
    assert(panel.resume(ok, mask) == 1 && panel.canSwitch());
}

static void scanoutRecovery()
{
    Tb710fuPanelPower panel{};
    bool masked = false;
    unsigned on = 0, attempts = 0;
    auto mask = [&](bool quiet) { assert(masked != quiet); masked = quiet; };
    auto send = [&](unsigned cmd) {
        assert(masked && !panel.canSwitch());
        if (cmd == 0x29u) ++on;
        else assert(cmd == 0x28u);
        return 1u;
    };
    auto start = [&] {
        assert(masked && !panel.canSwitch() && attempts == on);
        return ++attempts != 1u;
    };
    assert(panel.suspend(send, mask) == 1u);
    assert(panel.resume(send, mask, start) == 1u);
    assert(!masked && !panel.canSwitch() && panel.pendingOn);
    assert(panel.resume(send, mask, start) == 1u);
    assert(!masked && panel.canSwitch() && on == 2u && attempts == 2u);
    assert(panel.resume(send, mask, start) == 0u && attempts == 2u);
    // A second suspend can arrive before the previous failure was retried.
    assert(panel.suspend(send, mask) == 1u);
    assert(panel.resume(send, mask, [] { return false; }) == 1u);
    assert(panel.suspend(send, mask) == 1u);
    assert(panel.suspend(send, mask) == 0u);
    assert(panel.resume(send, mask, [] { return true; }) == 1u);
    assert(!masked && panel.canSwitch());
    assert(!panel.needsWakeRetry());
    assert(panel.suspend(send, mask) == 1u && !panel.needsWakeRetry());
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        assert(panel.resume(send, mask, [] { return false; }) == 1u);
    }
    assert(panel.needsWakeRetry() && !masked);
    assert(panel.resume(send, mask, [] { return true; }) == 1u);
    assert(!panel.needsWakeRetry() && panel.canSwitch() && !masked);
}

// Ideal timer grid. The first sample is taken at prepare, and every
// proposed press must survive an independent 20 ms verification.
static int phases(int width)
{
    int hits = 0;
    for (int start = 1; start <= 50; ++start) {
        Tb710fuWakeFilter key{};
        assert(!key.sample(true, false));
        for (int t = 50; t <= 350; t += key.previousDown ? 20 : 50) {
            if (key.sample(true, t >= start && t < start + width)) {
                ++hits;
                assert(t == 70);
                break;
            }
        }
    }
    return hits;
}

static void shortPress()
{
    assert(phases(20) == 0 && phases(50) == 30 && phases(69) == 49);
    assert(phases(70) == 50 && phases(80) == 50 && phases(400) == 50);
    Tb710fuWakeFilter key{};
    assert(!key.sample(false, false)); // observer unavailable at prepare
    assert(!key.sample(true, true) && !key.previousDown);
    assert(!key.sample(true, false));
    for (int tick = 1; tick <= 100; ++tick) {
        assert(key.coverDue() == (tick % 2 == 0));
        assert(!key.sample(true, tick == 8 || tick == 15));
        if (key.previousDown) {
            assert(!key.coverDue()); // confirmation cannot accelerate Hall
            assert(!key.sample(tick == 8, false) && !key.previousDown);
        }
    }
    Tb710fuWakeRelease release{true, false};
    assert(release.consume(true, true));
    assert(release.consume(true, false));
    assert(release.consume(true, true) && release.active); // contact bounced
    assert(release.consume(true, true));
    assert(release.consume(true, false));
    assert(release.consume(false, false)); // invalid does not confirm release
    assert(release.consume(true, false) && release.active);
    assert(release.consume(true, false) && !release.active);
    assert(!release.consume(true, true)); // next real press reaches HID
    release = {};
    assert(!release.consume(true, true)); // don't swallow the first press after RTC
}

int main()
{
    shortPress();
    Tb710fuWakeCycle cycle{};
    assert(!cycle.restored(9));
    cycle.begin(9);
    cycle.begin(9);
    assert(!cycle.restored(9));
    assert(cycle.restored(10)); // actual restore, both power-on messages
    assert(cycle.restored(10));
    cycle.finish();
    cycle.begin(10);
    assert(!cycle.restored(10)); // automatic return from dark, previous PON is stale
    cycle.finish();
    assert(!cycle.restored(11)); // WillNotSleep or duplicate HasPoweredOn
    cycle.begin(UINT32_MAX);
    assert(cycle.restored(0));
    panelPower();
    scanoutRecovery();
    Tb710fuWakeFilter key{};
    for (int n = 0; n != 50; ++n) assert(!key.sample(true, true));
    assert(!key.sample(false, false));
    assert(!key.sample(true, true));
    assert(!key.sample(true, false));
    assert(!key.sample(true, true));
    assert(!key.sample(false, true));
    assert(!key.sample(true, true));
    assert(!key.sample(true, false));
    assert(!key.sample(true, true));
    assert(key.sample(true, true));
    key = {};
    assert(!key.sample(true, true));
    assert(!key.sample(true, true));
    std::puts("PASS standby PON, debounce, bus errors and dual-DSI sleep recovery");
}
