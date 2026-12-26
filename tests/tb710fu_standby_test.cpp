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

int main()
{
    panelPower();
    // Count the worst phase against a 20 Hz standby timer. The first
    // observation only confirms release of the key which caused sleep.
    for (unsigned phase = 0; phase < 50; ++phase) {
        Tb710fuWakeFilter key{};
        assert(!key.sample(true, false));
        bool wake = false;
        for (unsigned t = phase; t < 100; t += 50) wake |= key.sample(true, true);
        assert(wake);
    }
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
