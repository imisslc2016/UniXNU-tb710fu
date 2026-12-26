// SPDX-License-Identifier: MIT
#include "Tb710fuTorch.h"
#include <cassert>
using namespace tb710fu_torch;

int main()
{
    Gate gate{};
    assert(targetMa(gate, 0) == -1);
    Gate configured{};
    configured.after(Applied, 85, 1, 0, 100);
    for (int ma = 1; ma <= 200; ++ma)
        assert(targetMa(configured, ma) == (ma < 10 ? 10 : ma / 10 * 10));
    configured.after(RetryOff, 0, 2, 101, 100);
    assert(targetMa(configured, 85) == -1);
    configured.after(OffAfterFailure, 0, 3, 0, 100);
    assert(targetMa(configured, 0) == 0);
    constexpr uint64_t duration = 60000000000ull;
    assert(!gate.permit(false, 1, 0)); // no HID or polling thread
    assert(gate.permit(true, 1, 0));
    auto deadline = gate.after(Applied, 80, 1, 0, duration);
    assert(deadline == 1 + duration);
    assert(gate.after(Applied, 60, 9, deadline, duration) == deadline);
    assert(!gate.permit(true, deadline, deadline) && gate.expired(deadline, deadline));
    // A stale poll must not turn off a newly enabled light.
    assert(!gate.expired(deadline, deadline + duration));
    gate.park(false);
    assert(!gate.permit(true, 3, deadline) && !gate.expired(deadline, deadline));
    const auto retry = gate.after(RetryOff, 0, 10, deadline, duration);
    gate.resume();
    assert(!gate.permit(true, 20, retry) && retry == 250000010);
    assert(gate.expired(retry, retry));
    assert(gate.after(Applied, 0, retry, retry, duration) == 0);
    assert(gate.permit(true, retry + 1, 0));
    gate.park(true);
    gate.resume();
    assert(!gate.permit(true, 1, 0));
    // PMIC refused all three shutdown attempts. A dark wake may restore
    // the poller long before delivering kIOMessageSystemHasPoweredOn.
    Gate asleep{};
    auto dl = asleep.after(Applied, 80, 1, 0, duration);
    asleep.park(false);
    assert(!asleep.expired(dl, dl, true)); // no pending failure
    for (int i = 0; i < 3; ++i) dl = asleep.after(RetryOff, 0, 100 + i, dl, duration);
    assert(!asleep.expired(dl, dl, false)); // board not restored or SPMI unavailable
    assert(!asleep.expired(dl - 1, dl, true));
    assert(asleep.expired(dl, dl, true) && !asleep.permit(true, dl, dl));
    dl = asleep.after(RetryOff, 0, dl, dl, duration);
    assert(asleep.expired(dl, dl, true));
    assert(!asleep.after(Applied, 0, dl, dl, duration));
    assert(!asleep.permit(true, dl + 1, 0));
    asleep.resume();
    assert(asleep.permit(true, dl + 2, 0));
    asleep.park(true);
    dl = asleep.after(RetryOff, 0, dl, 0, duration);
    assert(!asleep.expired(dl, dl, true));
    // Fail each operation in turn, including the final enable transfer.
    for (int fault = 0; fault <= 13; ++fault) {
        int calls = 0;
        bool enabled = false;
        unsigned module = 0;
        const auto read8 = [&](uint8_t reg, uint8_t *out) {
            *out = reg == 0x4e ? 0x80 : 0;
            return ++calls == fault;
        };
        const auto write8 = [&](uint8_t reg, uint8_t value) {
            if (++calls == fault) return true;
            if (reg == 0x46) module = value;
            if (reg == 0x4e) {
                assert(value & 0x80); // preserve upper bits
                if (value & 9) enabled = true;
            }
            return false;
        };
        Result result = apply(100, read8, write8);
        assert(enabled == (fault == 0));
        assert(module == (fault ? 0u : 128u));
        assert(result == (!fault ? Applied : fault <= 3 ? RetryOff : OffAfterFailure));
        if (!fault) assert(apply(0, read8, write8) == Applied && module == 0);
    }
    // Sibling on CH2 and/or CH3: neither the initial stop, an explicit
    // off nor rollback after a failed write may cycle the common module.
    for (unsigned siblings = 2; siblings <= 6; siblings += 2) {
        for (int fault = 0; fault <= 12; ++fault) {
            if (fault == 1) continue; // unreadable channel mask tested above
            int calls = 0;
            uint8_t channels = (uint8_t)(siblings | 9u);
            const auto read8 = [&](uint8_t reg, uint8_t *out) {
                *out = reg == 0x4e ? channels : reg == 0x46 ? 0x80 : 0x06;
                return ++calls == fault;
            };
            const auto write8 = [&](uint8_t reg, uint8_t value) {
                assert(reg != 0x46);
                if (++calls == fault) return true;
                if (reg == 0x49) assert(value == 0x0f);
                if (reg == 0x4e) channels = value;
                assert((channels & 6u) == siblings);
                return false;
            };
            const Result r = apply(80, read8, write8);
            if (fault == 2) assert(r == RetryOff);
            else if (fault >= 3) assert(r == OffAfterFailure && channels == siblings);
            else assert(r == Applied && channels == (siblings | 9u));
            assert(apply(0, read8, write8) == Applied && channels == siblings);
        }
    }
    // Stale sibling enables do not authorize turning the module on.
    int writes = 0;
    const auto inactive = [](uint8_t reg, uint8_t *out) {
        *out = reg == 0x4e ? 0x0f : 0;
        return 0;
    };
    const auto clear = [&](uint8_t reg, uint8_t value) {
        ++writes;
        assert(reg == 0x4e && value == 6);
        return 0;
    };
    assert(apply(80, inactive, clear) == OffAfterFailure && writes == 1);
}
