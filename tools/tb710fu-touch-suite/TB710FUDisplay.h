// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the Aqua app, the login UI and the two display utilities.
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint32_t id;
    uint32_t builtin;
    uint32_t vendor;
    uint32_t width;
    uint32_t height;
    uint32_t model;
} TB710FUDisplay;

// Some GOP revisions omit the built-in flag. The board's generated EDID
// advertises LEN (0x30ae). A scaled mode can expose a smaller backing size.
// Never use the main-display position to break a tie with an external screen.
static inline uint32_t tb710fuSelectPanel(const TB710FUDisplay *list, size_t count)
{
    uint32_t result = 0, best = 0;
    for (size_t i = 0; i < count; ++i) {
        const TB710FUDisplay d = list[i];
        if (!d.id) continue;
        const uint32_t w = d.width > d.height ? d.width : d.height;
        const uint32_t h = d.width > d.height ? d.height : d.width;
        const int native = w == 3200 && h == 2000;
        const int scaled = (w == 2048 && h == 1280) || (w == 1920 && h == 1200);
        // GopDisplayStart.cpp encodes the model as 00 01 (little-endian).
        // Keep the legacy 710f tag for previously shipped panel descriptors.
        const int tagged = d.vendor == 0x30ae && (d.model == 0x0100 || d.model == 0x710f);
        const uint32_t rank = (d.builtin ? 16u : 0u)
                            + (tagged ? 8u : 0u)
                            + (d.vendor == 0x30ae && (native || scaled) ? 4u : 0u)
                            + (native ? 2u : 0u);
        if (rank > best) {
            best = rank;
            result = d.id;
        } else if (rank == best) {
            result = 0;
        }
    }
    return result;
}

#if defined(__APPLE__) && defined(__OBJC__)
#import <CoreGraphics/CoreGraphics.h>

static inline CGDirectDisplayID tb710fuBuiltinDisplayID(void)
{
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess || !count || count > 16)
        return kCGNullDirectDisplay;
    TB710FUDisplay displays[16] = {};
    for (uint32_t i = 0; i < count; ++i) {
        displays[i].id = ids[i];
        displays[i].builtin = CGDisplayIsBuiltin(ids[i]);
        if (count == 1 && displays[i].builtin) return ids[i];
        displays[i].vendor = CGDisplayVendorNumber(ids[i]);
        displays[i].model = CGDisplayModelNumber(ids[i]);
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(ids[i]);
        if (mode) {
            displays[i].width = (uint32_t)CGDisplayModeGetPixelWidth(mode);
            displays[i].height = (uint32_t)CGDisplayModeGetPixelHeight(mode);
            CGDisplayModeRelease(mode);
        }
    }
    return tb710fuSelectPanel(displays, count);
}
#endif
