// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace avd26 {
// A valid tile is a clipped cell of one regular 1024x1024 NV12 grid.
// Zero extent is reserved for ordinary (exclusive) video frames.
struct Tile {
    uint32_t x = 0, y = 0, width = 0, height = 0;
    static constexpr unsigned edge = 1024;
    static bool eligible(unsigned width, unsigned height, unsigned profile, unsigned depth,
                         unsigned level, unsigned lengthBytes) {
        return width == edge && height == edge && profile == 1 && depth == 8 &&
               level == 120 && lengthBytes == 4;
    }

    static bool clip(uint32_t x, uint32_t y, uint64_t w, uint64_t h, Tile &out) {
        if ((x % edge) || (y % edge) || w > 6144 || h > 6144 || w < edge || h < edge ||
            ((w | h) & 1) || x >= w || y >= h) return false;
        out = {x, y, uint32_t(w - x < edge ? w - x : edge), uint32_t(h - y < edge ? h - y : edge)};
        return true;
    }
    bool separate(const Tile &b) const {
        if (!width || !height || !b.width || !b.height) return false;
        return uint64_t(x) + width <= b.x || uint64_t(b.x) + b.width <= x ||
               uint64_t(y) + height <= b.y || uint64_t(b.y) + b.height <= y;
    }
};

// The VPU input pool can be smaller than the bitstream client's slot ring.
// Ownership stays in the retained target for the lifetime of a staged entry.
struct TileFIFO {
    unsigned slots[16] = {}, head = 0, count = 0;
    bool push(unsigned slot) {
        if (slot >= 16 || count >= 16) return false;
        slots[(head + count++) % 16] = slot;
        return true;
    }
    unsigned pop() {
        if (!count) return 16;
        unsigned slot = slots[head];
        head = (head + 1) % 16;
        --count;
        return slot;
    }
};
}
