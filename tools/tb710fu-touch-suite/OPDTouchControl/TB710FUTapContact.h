// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Only the desktop focus monitor uses these edges. The touch and
// virtual-keyboard devices continue to receive every contact.
struct TBTapContact {
    enum class Edge { none, down, up, cancel };
    uint32_t active = 0;
    bool blocked = false;

    Edge update(uint32_t mask, uint8_t firstID, bool cancelled) {
        if (blocked) {
            blocked = mask != 0;
            return Edge::none;
        }
        if (cancelled || (mask & (mask - 1u)) || (mask && active && active != firstID + 1u)) {
            // Ignore the remainder of the chord, even during staggered lift.
            active = 0;
            blocked = mask != 0;
            return Edge::cancel;
        }
        if (!mask) {
            if (!active) return Edge::none;
            active = 0;
            return Edge::up;
        }
        if (active) return Edge::none;
        active = firstID + 1u; // Report 1 can use ID zero.
        return Edge::down;
    }
};
