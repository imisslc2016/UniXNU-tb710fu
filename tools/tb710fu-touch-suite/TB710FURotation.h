// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by OPDTouchControl and opd-display-rotate. A rotation may reset
// the refresh rate even when the logical screen dimensions are unchanged.
#pragma once
#include <math.h>
#include <stddef.h>

typedef struct {
    size_t width, height, pixelWidth, pixelHeight;
    double hz;
} TB710FURotationMode;

static inline double tbRotationHz(double hz) {
    return isfinite(hz) && hz > 0 ? hz : 0;
}

static inline double tbRotationScale(TB710FURotationMode mode) {
    size_t shortSide = mode.width < mode.height ? mode.width : mode.height;
    return shortSide ? 2000.0 / (double)shortSide : 0;
}

// Keep the exact old logical and backing sizes when possible. Recomputing
// from an effective scale alone can round a non-integral mode differently.
static inline TB710FURotationMode tbRotationTarget(TB710FURotationMode saved,
                                                  TB710FURotationMode current,
                                                  double explicitScale) {
    if (isfinite(explicitScale) && explicitScale > 0.5) {
        saved.width = (size_t)llround(3200.0 / explicitScale);
        saved.height = (size_t)llround(2000.0 / explicitScale);
        saved.pixelWidth = saved.width * 2;
        saved.pixelHeight = saved.height * 2;
    }
    if ((saved.width > saved.height) != (current.width > current.height)) {
        size_t width = saved.width, pixels = saved.pixelWidth;
        saved.width = saved.height;
        saved.height = width;
        saved.pixelWidth = saved.pixelHeight;
        saved.pixelHeight = pixels;
    }
    if (!tbRotationHz(saved.hz)) saved.hz = tbRotationHz(current.hz);
    return saved;
}

// On TB710FU the supported modes use either 1x or 2x backing. Avoid a
// change of pixel density or orientation to obtain a higher refresh rate.
static inline double tbRotationDistance(TB710FURotationMode target, TB710FURotationMode mode) {
    if (!target.width || !target.height || !mode.width || !mode.height ||
        (mode.width > mode.height) != (target.width > target.height)) return HUGE_VAL;
    double delta = fabs((double)mode.width - target.width) + fabs((double)mode.height - target.height);
    if (delta > 4.0) return HUGE_VAL;
    const size_t backing = target.pixelWidth == target.width ? 1 : 2;
    if (target.pixelWidth != target.width * backing || target.pixelHeight != target.height * backing ||
        mode.pixelWidth != mode.width * backing || mode.pixelHeight != mode.height * backing)
        return HUGE_VAL;
    // Prefer the requested rate, then the nearest supported one. If the
    // driver doesn't expose rates, use only the logical dimensions.
    double wanted = tbRotationHz(target.hz), hz = tbRotationHz(mode.hz);
    if (wanted == 0) return delta;
    if (hz == 0) return 10000.0 + delta;
    double gap = fabs(hz - wanted);
    return (gap <= 0.5 ? 0.0 : gap * 10.0) + delta;
}

#if defined(__APPLE__) && defined(__OBJC__)
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include "TB710FUDisplay.h"

static inline TB710FURotationMode tbRotationMode(CGDisplayModeRef mode) {
    const TB710FURotationMode result = {
        CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
        CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode),
        tbRotationHz(CGDisplayModeGetRefreshRate(mode))
    };
    return result;
}

static inline TB710FURotationMode tbRotationSnapshot(CGDirectDisplayID panel) {
    TB710FURotationMode result = {0, 0, 0, 0, 0};
    CGDisplayModeRef mode = panel ? CGDisplayCopyDisplayMode(panel) : NULL;
    if (mode) {
        result = tbRotationMode(mode);
        CGDisplayModeRelease(mode);
    }
    return result;
}

static inline int tbRestoreRotationMode(CGDirectDisplayID panel, TB710FURotationMode saved,
                                        double explicitScale) {
    if (!panel || panel != tb710fuBuiltinDisplayID()) return -1;
    TB710FURotationMode current = tbRotationSnapshot(panel);
    TB710FURotationMode target = tbRotationTarget(saved, current, explicitScale);
    if (!current.width || !current.height || !target.width || !target.height) return -1;
    double bestDistance = tbRotationDistance(target, current);
    if (bestDistance == 0.0) return 0;
    NSDictionary *options = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, (__bridge CFDictionaryRef)options);
    if (!modes) return -1;
    CGDisplayModeRef best = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        double distance = tbRotationDistance(target, tbRotationMode(mode));
        if (distance < bestDistance) {
            bestDistance = distance;
            best = mode;
            if (distance == 0.0) break;
        }
    }
    int rc = isfinite(bestDistance) ? 0 : -2;
    if (best) {
        CGDisplayConfigRef config = NULL;
        CGError error = CGBeginDisplayConfiguration(&config);
        if (error == kCGErrorSuccess && config) {
            error = CGConfigureDisplayWithDisplayMode(config, panel, best, NULL);
            if (error == kCGErrorSuccess) error = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
            else CGCancelDisplayConfiguration(config);
        } else if (error == kCGErrorSuccess) error = kCGErrorFailure;
        rc = (int)error;
    }
    CFRelease(modes);
    return rc;
}
#endif
