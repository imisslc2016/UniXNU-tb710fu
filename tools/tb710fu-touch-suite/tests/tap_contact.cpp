// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../OPDTouchControl/TB710FUTapContact.h"
#include <cassert>
#include <cstdio>

int main() {
    using E = TBTapContact::Edge;
    TBTapContact t;
    for (uint8_t id = 0; id <= 10; ++id) {
        assert(t.update(0, 0, false) == E::none);
        assert(t.update(1, id, false) == E::down);
        assert(t.update(2, id, false) == E::none); // slot change, same contact
        assert(t.update(0, 0, false) == E::up);
        assert(t.update(1, id, false) == E::down);
        assert(t.update(1, id + 1, false) == E::cancel); // slot reused
        assert(t.update(0, 0, false) == E::none);
        assert(t.update(1, id, false) == E::down);
        assert(t.update(0, 0, true) == E::cancel);
        for (unsigned n = 2; n <= 10; ++n) {
            const unsigned mask = (1u << n) - 1u;
            assert(t.update(mask, id, false) == E::cancel);
            assert(t.update(0, 0, false) == E::none);
            assert(t.update(1, id, false) == E::down);
            assert(t.update(mask, id, false) == E::cancel);
            for (unsigned remaining = n; remaining > 0; --remaining)
                assert(t.update((1u << remaining) - 1u, id, false) == E::none);
            assert(t.update(0, 0, false) == E::none);
        }
    }
    puts("PASS desktop single-tap edges, contact replacement, cancellation and staggered lift");
}
