/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TB710FU_PEN_HALL_H
#define TB710FU_PEN_HALL_H

#include <stdint.h>
#include "Tb710fuInputHardware.h"

/* Stock and OOS7 hall_switch irq3/4. Read both active-low inputs without
 * reprogramming mux, pull, interrupts, output enable or the charger. */
#define TB710FU_PEN_HALL3 163u
#define TB710FU_PEN_HALL4 200u
#define TB710FU_PEN_HALL_POLL_NS UINT64_C(40000000)
#define TB710FU_PEN_HALL_DEBOUNCE_NS UINT64_C(75000000)
#define TB710FU_PEN_HALL_EXPIRY_NS UINT64_C(500000000)

struct tb710fu_pen_hall {
    uint64_t last, since, published;
    uint32_t candidate, seen;
};

static inline int tb710fu_pen_hall_input(uint32_t config)
{
    const uint32_t bad = (TB710FU_TLMM_MUX_MASK << TB710FU_TLMM_MUX_SHIFT) | (1u << 9);
    return (config & bad) == 0u;
}

/* The keys worker is the only writer. Publish a stable two-bit mask and a
 * timestamp as one 64-bit word. A zero stamp means no trustworthy sample. */
static inline uint64_t tb710fu_pen_hall_sample(struct tb710fu_pen_hall *s, uint64_t now,
                                               uint32_t cfg3, uint32_t io3,
                                               uint32_t cfg4, uint32_t io4)
{
    if (!now || !tb710fu_pen_hall_input(cfg3) || !tb710fu_pen_hall_input(cfg4) ||
        io3 == UINT32_MAX || io4 == UINT32_MAX) {
        s->last = s->since = s->published = 0;
        s->seen = 0;
        return 0;
    }
    if (now < s->last || now - s->last > TB710FU_PEN_HALL_EXPIRY_NS) {
        s->last = s->since = s->published = 0;
        s->seen = 0;
    }
    /* Two floating, zero-filled registers are insufficient evidence that
     * the pen is docked. Wait for evidence that each pin is available. */
    if (cfg3 || (io3 & 1u)) s->seen |= 1u;
    if (cfg4 || (io4 & 1u)) s->seen |= 2u;
    const uint32_t near = ((io3 ^ 1u) & 1u) | (((io4 ^ 1u) & 1u) << 1u);
    if (!s->last || s->candidate != near || s->seen != 3u) {
        s->since = now;
        s->candidate = near;
    } else if (now - s->since >= TB710FU_PEN_HALL_DEBOUNCE_NS) {
        s->published = (now & ~UINT64_C(3)) | near;
    }
    s->last = now;
    return s->published;
}

static inline int tb710fu_pen_hall_mask(uint64_t sample, uint64_t now, int *age_ms)
{
    const uint64_t stamp = sample & ~UINT64_C(3);
    *age_ms = -1;
    if (!stamp || stamp > now || now - stamp > TB710FU_PEN_HALL_EXPIRY_NS) return -1;
    *age_ms = (int)((now - stamp) / UINT64_C(1000000));
    return (int)(sample & 3u);
}

#endif
