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
}

int main()
{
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
