// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU virtual device. Report IDs follow OPD2515TouchHid.cpp in the
// OPPO Pad Mini release. The physical Pogo keyboard keeps its 8-byte ABI.
#pragma once
#include "Opd2515KbdProto.h"
extern "C" {
#include "Tb710fuKeys.h"
}

namespace tb710fu_vk {
constexpr uint8_t keyId = 3u, consumerId = 4u;
constexpr uint8_t descriptor[] = {
    0x05,0x01, 0x09,0x06, 0xa1,0x01, 0x85,keyId,
    0x05,0x07, 0x19,0xe0, 0x29,0xe7, 0x15,0x00, 0x25,0x01,
    0x75,0x01, 0x95,0x08, 0x81,0x02, 0x95,0x01, 0x75,0x08, 0x81,0x01,
    0x95,0x06, 0x15,0x00, 0x26,0xff,0x00, 0x19,0x00, 0x2a,0xff,0x00, 0x81,0x00, 0xc0,
    0x05,0x0c, 0x09,0x01, 0xa1,0x01, 0x85,consumerId,
    0x15,0x00, 0x26,0xff,0x03, 0x19,0x00, 0x2a,0xff,0x03,
    0x75,0x10, 0x95,0x01, 0x81,0x00, 0xc0
};

struct Item {
    uint8_t type; // 0 shortcut, 5 gesture, 6 state, 7 release, 8 consumer tap
    uint8_t mods;
    uint16_t usage;
    uint8_t keys[6];
};

// Protected by gKbdQueueLock. Reserve room for a release if the UI outruns
// the worker. An explicit failure lets the caller resynchronise.
struct Queue {
    static constexpr unsigned capacity = 64u;
    Item items[capacity];
    unsigned head, count;
    bool push(const Item &item) {
        const bool release = item.type == 7u ||
            (item.type == 6u && !item.mods && !opd2515_kbd::packKeys6(item.keys));
        if (count >= capacity - (release ? 0u : 1u)) return false;
        items[(head + count) % capacity] = item;
        ++count;
        return true;
    }
    bool pop(Item &item) {
        if (!count) return false;
        item = items[head];
        head = (head + 1u) % capacity;
        --count;
        return true;
    }
};

inline void consumerReport(uint16_t usage, uint8_t (&out)[3]) {
    out[0] = consumerId;
    out[1] = static_cast<uint8_t>(usage);
    out[2] = static_cast<uint8_t>(usage >> 8);
}

inline void keyReport(uint8_t mods, const uint8_t *keys, uint8_t (&out)[9]) {
    out[0] = keyId;
    out[1] = mods;
    out[2] = 0;
    for (unsigned i = 0; i < 6; ++i) out[3 + i] = keys ? keys[i] : 0u;
}

struct VolumeMapping {
    bool held, swap;
    uint8_t map(uint8_t sample, bool requested) {
        constexpr uint8_t down = TB710FU_KEY_SAMPLE_VOLUME_DOWN, up = TB710FU_KEY_SAMPLE_VOLUME_UP;
        if (!held) swap = requested;
        held = (sample & (down | up)) != 0;
        if (!swap || !held) return sample;
        return static_cast<uint8_t>((sample & ~(down | up)) |
            ((sample & down) ? up : 0u) | ((sample & up) ? down : 0u));
    }
};

// UI refreshes visible direct-touch rectangles every 2 s. Give the application
// two missed heartbeats before returning the region to normal gesture routing.
constexpr uint64_t rectTimeoutMs = 6000u;
inline unsigned waitMs(uint64_t now, uint64_t deadline) {
    return now >= deadline ? 0u : static_cast<unsigned>(deadline - now);
}
} // namespace tb710fu_vk
