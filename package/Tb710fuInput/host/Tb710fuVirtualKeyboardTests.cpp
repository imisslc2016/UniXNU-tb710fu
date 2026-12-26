// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuVirtualKeyboard.h"
#include <cassert>
#include <cstdio>

int main()
{
    using namespace tb710fu_vk;
    using namespace opd2515_kbd;
    // Parse the actual HID descriptor. Each top-level collection has its
    // own report ID and the array sizes match the bytes submitted to IOHID.
    unsigned id = 0, bits = 0, count = 0, lengths[5] = {};
    for (unsigned i = 0; i < sizeof(descriptor);) {
        unsigned op = descriptor[i++];
        const unsigned n = (op & 3u) == 3 ? 4 : op & 3u;
        assert(n <= sizeof(descriptor) - i);
        unsigned val = 0;
        for (unsigned j = 0; j < n; ++j) val |= unsigned(descriptor[i++]) << (8 * j);
        if (op == 0x85) { id = val; assert(id == 3 || id == 4); }
        if (op == 0x75) bits = val;
        if (op == 0x95) count = val;
        if (op == 0x81) lengths[id] += bits * count;
    }
    assert(lengths[keyId] == 64 && lengths[consumerId] == 16);
    uint8_t wire[kKbdInjectReportLen], consumer[3], report[9];
    KbdInjectDecoded decoded{};
    encodeKbdConsumerTap(0x029d, wire);
    assert(decodeKbdInjectReport(wire, decoded) && decoded.consumerUsage == 0x029d);
    consumerReport(decoded.consumerUsage, consumer);
    assert(consumer[0] == 4 && consumer[1] == 0x9d && consumer[2] == 2);
    consumerReport(0, consumer);
    assert(consumer[0] == 4 && !consumer[1] && !consumer[2]);
    wire[4] ^= 0x01;
    assert(!decodeKbdInjectReport(wire, decoded));

    const uint8_t keys[] = {4, 5, 6, 7, 8, 9};
    KbdWatchdogState state{};
    kbdWatchdogOnKeyState(state, 3, keys, 0);
    keyReport(state.activeMods, state.activeKeys, report);
    assert(report[0] == 3 && report[1] == 3 && !report[2] && !memcmp(report + 3, keys, 6));
    for (unsigned i = 1; i <= 10; ++i) {
        assert(!kbdWatchdogCheckTimeout(state, i * 1500));
        kbdWatchdogOnKeyState(state, 3, keys, i * 1500);
    }
    assert(!kbdWatchdogCheckTimeout(state, 17999));
    assert(kbdWatchdogCheckTimeout(state, 18000));
    keyReport(state.activeMods, state.activeKeys, report);
    for (unsigned i = 1; i < sizeof(report); ++i) assert(!report[i]);
    assert(!kbdWatchdogCheckTimeout(state, 20000) && state.watchdogReleases == 1);
    assert(waitMs(5999, rectTimeoutMs) == 1 && !waitMs(6000, rectTimeoutMs));

    Queue queue{};
    Item item{};
    for (unsigned loops = 0; loops < 5; ++loops) {
        for (unsigned i = 0; i < Queue::capacity - 1; ++i) {
            item.type = 6; item.mods = static_cast<uint8_t>(i + 1);
            assert(queue.push(item));
        }
        assert(!queue.push(item));
        item.type = 7;
        assert(queue.push(item) && !queue.push(item));
        for (unsigned i = 0; i < Queue::capacity - 1; ++i)
            assert(queue.pop(item) && item.type == 6 && item.mods == i + 1);
        assert(queue.pop(item) && item.type == 7 && !queue.pop(item));
    }
    VolumeMapping vol{};
    constexpr auto pwr = TB710FU_KEY_SAMPLE_POWER, up = TB710FU_KEY_SAMPLE_VOLUME_UP, down = TB710FU_KEY_SAMPLE_VOLUME_DOWN;
    assert(vol.map(pwr | up, false) == (pwr | up));
    assert(vol.map(up, true) == up); // rotated while held
    assert(vol.map(0, true) == 0);
    assert(vol.map(down, true) == up);
    assert(vol.map(pwr | down, false) == (pwr | up));
    assert(vol.map(up | down, false) == (up | down));
    assert(vol.map(pwr, false) == pwr);
    assert(vol.map(down, false) == down);
    puts("PASS: virtual HID, globe, 6KRO, lease, queue overflow and volume rotation");
}
