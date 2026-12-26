// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../TB710FUDisplay.h"
#include "../TB710FURotation.h"
#include <assert.h>
#include <stdio.h>

static void testRotationModes(void)
{
    const TB710FURotationMode before = { 1600, 1000, 3200, 2000, 144 };
    const TB710FURotationMode portrait = { 1000, 1600, 2000, 3200, 60 };
    const TB710FURotationMode fast = { 1000, 1600, 2000, 3200, 144 };
    const TB710FURotationMode fallback = { 1000, 1600, 2000, 3200, 120 };
    const TB710FURotationMode lo = { 1000, 1600, 1000, 1600, 144 };
    const TB710FURotationMode unknown = { 1000, 1600, 2000, 3200, NAN };
    const TB710FURotationMode scaled = { 640, 1024, 1280, 2048, 144 };
    const TB710FURotationMode rounded = { 641, 1026, 1282, 2052, 144 };
    const TB710FURotationMode fractional = { 1000, 1600, 2000, 3200, 59.94 };
    const TB710FURotationMode direct = { 3200, 2000, 3200, 2000, 120 };
    const TB710FURotationMode direct90 = { 2000, 3200, 2000, 3200, 120 };
    const TB710FURotationMode empty = { 0 };
    TB710FURotationMode target = tbRotationTarget(before, portrait, 0);
    assert(tbRotationScale(target) == 2.0);
    assert(tbRotationDistance(target, fast) == 0.0);
    assert(tbRotationDistance(target, portrait) > tbRotationDistance(target, fallback));
    assert(tbRotationDistance(target, unknown) > tbRotationDistance(target, portrait));
    assert(!isfinite(tbRotationDistance(target, before)));
    assert(!isfinite(tbRotationDistance(target, lo)));
    assert(!isfinite(tbRotationDistance(target, scaled)));
    assert(!isfinite(tbRotationDistance(target, empty)));
    assert(tbRotationDistance(tbRotationTarget(fast, before, 0), before) == 0.0);
    assert(tbRotationDistance(tbRotationTarget(direct, portrait, 0), direct90) == 0.0);
    target = tbRotationTarget(unknown, portrait, 0);
    assert(tbRotationDistance(target, fractional) == 0.0);
    assert(tbRotationDistance(tbRotationTarget(unknown, unknown, 0), portrait) == 0.0);
    target = tbRotationTarget(before, portrait, 3.125);
    assert(tbRotationScale(target) == 3.125);
    assert(tbRotationDistance(target, scaled) == 0.0);
    assert(tbRotationDistance(target, rounded) == 3.0);
}

int main(void)
{
    testRotationModes();
    const TB710FUDisplay external = { 17, 0, 0xabcd, 3840, 2160, 0 };
    const TB710FUDisplay native = { 2, 0, 0x30ae, 3200, 2000, 0 };
    const TB710FUDisplay portrait = { 3, 0, 0x30ae, 1280, 2048, 0 };
    const TB710FUDisplay scaled = { 4, 0, 0x30ae, 1920, 1200, 0 };
    const TB710FUDisplay another = { 5, 0, 0x30ae, 2000, 3200, 0 };
    const TB710FUDisplay builtin = { 6, 1, 0x0000, 1440, 900, 0 };
    const TB710FUDisplay unknown = { 7, 0, 0x1234, 1920, 1200, 0 };
    const TB710FUDisplay tagged = { 8, 0, 0x30ae, 1536, 960, 0x710f };
    const TB710FUDisplay gop = { 9, 0, 0x30ae, 960, 1536, 0x0100 };
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ external, gop }, 2) == 9);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ gop, native }, 2) == 9);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ gop, tagged }, 2) == 0);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ gop, builtin }, 2) == 6);
    assert(tb710fuSelectPanel(NULL, 0) == 0);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ native, tagged }, 2) == 8);
    assert(tb710fuSelectPanel(&unknown, 1) == 0);
    assert(tb710fuSelectPanel(&external, 1) == 0);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ external, native }, 2) == 2);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ portrait, external }, 2) == 3);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ external, scaled }, 2) == 4);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ native, another }, 2) == 0);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ another, builtin, external }, 3) == 6);
    assert(tb710fuSelectPanel((TB710FUDisplay[]){ unknown, external }, 2) == 0);
    puts("PASS: TB710FU panel selection and rotation mode policy");
    return 0;
}
