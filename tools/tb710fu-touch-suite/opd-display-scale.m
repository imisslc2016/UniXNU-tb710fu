// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency macOS 27.3 HiDPI Display Scale Switcher for TB710FU (3200x2000).
// Build: clang -arch arm64 -O2 -fobjc-arc -framework Cocoa opd-display-scale.m -o opd-display-scale
// Usage: opd-display-scale [list | 2.0 | 3.125 | 3.333 | <w_pt> <h_pt>] [--persist]

#import <Cocoa/Cocoa.h>
#include "TB710FUDisplay.h"
#import <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static void printCurrent(CGDirectDisplayID d) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    size_t pw = CGDisplayModeGetPixelWidth(cur), ph = CGDisplayModeGetPixelHeight(cur);
    double eff = w ? (2000.0 / (double)(w < h ? w : h)) : 0.0;
    printf("current: %zux%zu pt (%zux%zu px @ %.1f Hz, eff=%.2fx)\n",
           w, h, pw, ph, CGDisplayModeGetRefreshRate(cur), eff);
    CGDisplayModeRelease(cur);
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CGDirectDisplayID d = tb710fuBuiltinDisplayID();
        if (!d) {
            fprintf(stderr, "TB710FU panel missing or ambiguous\n");
            return 1;
        }
        if (argc < 2 || strcmp(argv[1], "status") == 0) {
            printCurrent(d);
            return 0;
        }
        NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
        if (!modes) return 1;

        if (strcmp(argv[1], "list") == 0) {
            printCurrent(d);
            for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
                CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
                size_t pw = CGDisplayModeGetPixelWidth(m), ph = CGDisplayModeGetPixelHeight(m);
                if (w && h && pw == w * 2 && ph == h * 2 && (w * 5 == h * 8 || h * 5 == w * 8)) {
                    double eff = 2000.0 / (double)(w < h ? w : h);
                    printf("  HiDPI %4zux%-4zu pt (%4zux%-4zu px @ %.0fHz, eff=%.2fx)\n",
                           w, h, pw, ph, CGDisplayModeGetRefreshRate(m), eff);
                }
            }
            CFRelease(modes);
            return 0;
        }

        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        if (!cur) { CFRelease(modes); return 1; }
        BOOL landscape = CGDisplayModeGetWidth(cur) > CGDisplayModeGetHeight(cur);
        double hz = CGDisplayModeGetRefreshRate(cur);
        CGDisplayModeRelease(cur);

        size_t tw = 0, th = 0;
        CGConfigureOption cfgOpt = kCGConfigureForSession;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--persist") == 0) cfgOpt = kCGConfigurePermanently;
        }
        if (strcmp(argv[1], "2.0") == 0 || strcmp(argv[1], "2") == 0) {
            tw = landscape ? 1600 : 1000; th = landscape ? 1000 : 1600;
        } else if (strcmp(argv[1], "3.125") == 0 || strcmp(argv[1], "sweet") == 0) {
            tw = landscape ? 1024 : 640; th = landscape ? 640 : 1024;
        } else if (strcmp(argv[1], "3.333") == 0 || strcmp(argv[1], "large") == 0) {
            tw = landscape ? 960 : 600; th = landscape ? 600 : 960;
        } else if (argc >= 3) {
            tw = (size_t)atoi(argv[1]);
            th = (size_t)atoi(argv[2]);
        } else {
            fprintf(stderr, "Usage: %s [status|list|2.0|3.125|3.333|<w> <h>] [--persist]\n", argv[0]);
            CFRelease(modes);
            return 2;
        }

        CGDisplayModeRef best = NULL;
        for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
            size_t pw = CGDisplayModeGetPixelWidth(m);
            if (w == tw && h == th && pw == w * 2 && CGDisplayModeGetPixelHeight(m) == h * 2 &&
                fabs(CGDisplayModeGetRefreshRate(m) - hz) <= 0.5) { best = m; break; }
        }
        if (!best) {
            fprintf(stderr, "HiDPI mode %zux%zu not found\n", tw, th);
            CFRelease(modes);
            return 3;
        }
        CGDisplayConfigRef cfg = NULL;
        CGError err = CGBeginDisplayConfiguration(&cfg);
        if (err == kCGErrorSuccess) {
            err = CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
            if (err == kCGErrorSuccess) err = CGCompleteDisplayConfiguration(cfg, cfgOpt);
            else CGCancelDisplayConfiguration(cfg);
        }
        printf("set %zux%zu -> err=%d\n", tw, th, err);
        printCurrent(d);
        CFRelease(modes);
        return err == kCGErrorSuccess ? 0 : 4;
    }
}
