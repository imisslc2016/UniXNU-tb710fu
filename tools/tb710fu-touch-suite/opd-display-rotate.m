// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency macOS 27.3 Display Rotation & Touch-Coordinate Probe for TB710FU (3200x2000).
// Build: clang -arch arm64 -O2 -fobjc-arc -framework Cocoa -framework CoreGraphics \
//          tools/tb710fu-touch-suite/opd-display-rotate.m -o opd-display-rotate
// Usage:
//   opd-display-rotate status
//   opd-display-rotate <0|90|180|270|--reset> [--api=mp|sls] [--keep-scale] [--scale=2.0|3.125|3.333]
//   opd-display-rotate probe-touch [seconds] [--max-events=N]

#import <Cocoa/Cocoa.h>
#include "TB710FURotation.h"
#import <CoreGraphics/CoreGraphics.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

static double now_ms(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static void printDisplayStatus(const char *tag, CGDirectDisplayID d) {
    double rot = CGDisplayRotation(d);
    CGRect bounds = CGDisplayBounds(d);
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    size_t w = 0, h = 0, pw = 0, ph = 0;
    double hz = 0.0;
    if (cur) {
        w = CGDisplayModeGetWidth(cur);
        h = CGDisplayModeGetHeight(cur);
        pw = CGDisplayModeGetPixelWidth(cur);
        ph = CGDisplayModeGetPixelHeight(cur);
        hz = CGDisplayModeGetRefreshRate(cur);
        CGDisplayModeRelease(cur);
    }
    size_t shortSide = w < h ? w : h;
    double eff = shortSide ? (2000.0 / (double)shortSide) : 0.0;
    double backing = (w > 0) ? ((double)pw / (double)w) : 0.0;
    printf("[%s] id=0x%x rot=%.0f bounds=(%.0f,%.0f %.0fx%.0f) mode=%zux%zu pt (%zux%zu px @ %.1f Hz, backing=%.2fx, eff=%.2fx)\n",
           tag, d, rot,
           bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height,
           w, h, pw, ph, hz, backing, eff);
    fflush(stdout);
}

static id loadMPDisplay(CGDirectDisplayID d, BOOL verbose) {
    void *h = dlopen("/System/Library/PrivateFrameworks/MonitorPanel.framework/MonitorPanel", RTLD_NOW);
    if (!h) {
        if (verbose) fprintf(stderr, "[mp] dlopen failed: %s\n", dlerror());
        return nil;
    }
    Class mgrCls = NSClassFromString(@"MPDisplayMgr");
    if (!mgrCls) {
        if (verbose) fprintf(stderr, "[mp] MPDisplayMgr class not found\n");
        return nil;
    }
    id mgr = [[mgrCls alloc] init];
    if (!mgr) return nil;
    id mp = nil;
    SEL selWithID = NSSelectorFromString(@"displayWithID:");
    if ([mgr respondsToSelector:selWithID]) {
        mp = ((id (*)(id, SEL, int))objc_msgSend)(mgr, selWithID, (int)d);
    }
    if (!mp && d == CGMainDisplayID() && [mgr respondsToSelector:NSSelectorFromString(@"mainDisplay")]) {
        mp = ((id (*)(id, SEL))objc_msgSend)(mgr, NSSelectorFromString(@"mainDisplay"));
    }
    if (mp && [mp respondsToSelector:NSSelectorFromString(@"displayID")] &&
        ((CGDirectDisplayID (*)(id, SEL))objc_msgSend)(mp, NSSelectorFromString(@"displayID")) != d) return nil;
    if (mp && verbose) {
        BOOL canRot = NO, hasSens = NO;
        int mpOrient = -1, mpID = -1;
        if ([mp respondsToSelector:NSSelectorFromString(@"canChangeOrientation")])
            canRot = ((BOOL (*)(id, SEL))objc_msgSend)(mp, NSSelectorFromString(@"canChangeOrientation"));
        if ([mp respondsToSelector:NSSelectorFromString(@"hasRotationSensor")])
            hasSens = ((BOOL (*)(id, SEL))objc_msgSend)(mp, NSSelectorFromString(@"hasRotationSensor"));
        if ([mp respondsToSelector:NSSelectorFromString(@"orientation")])
            mpOrient = ((int (*)(id, SEL))objc_msgSend)(mp, NSSelectorFromString(@"orientation"));
        if ([mp respondsToSelector:NSSelectorFromString(@"displayID")])
            mpID = ((int (*)(id, SEL))objc_msgSend)(mp, NSSelectorFromString(@"displayID"));
        printf("[mp] MPDisplay id=0x%x canChangeOrientation=%d orientation=%d hasRotationSensor=%d\n",
               mpID, canRot ? 1 : 0, mpOrient, hasSens ? 1 : 0);
        fflush(stdout);
    }
    return mp;
}

@interface OPDTouchProbeView : NSView
@property (nonatomic, assign) CGDirectDisplayID panelID;
@property (nonatomic, assign) int eventCount;
@property (nonatomic, assign) int maxEvents;
@end

@implementation OPDTouchProbeView
- (BOOL)acceptsFirstMouse:(NSEvent *)event { return YES; }
- (void)logEvent:(const char *)kind event:(NSEvent *)ev {
    CGDirectDisplayID d = self.panelID;
    CGRect b = CGDisplayBounds(d);
    double rot = CGDisplayRotation(d);
    NSPoint nsLoc = [NSEvent mouseLocation];
    CGPoint cgLoc = CGEventGetLocation([ev CGEvent]);
    double nx = b.size.width  > 0 ? (cgLoc.x - b.origin.x) / b.size.width  : 0.0;
    double ny = b.size.height > 0 ? (cgLoc.y - b.origin.y) / b.size.height : 0.0;
    printf("[touch-probe] #%d %s rot=%.0f bounds=%.0fx%.0f cg=(%.1f,%.1f) norm=(%.3f,%.3f) ns=(%.1f,%.1f) subtype=%ld\n",
           self.eventCount + 1, kind, rot, b.size.width, b.size.height,
           cgLoc.x, cgLoc.y, nx, ny, nsLoc.x, nsLoc.y, (long)ev.subtype);
    fflush(stdout);
    self.eventCount++;
    if (self.maxEvents > 0 && self.eventCount >= self.maxEvents) {
        [NSApp stop:nil];
    }
}
- (void)mouseDown:(NSEvent *)ev { [self logEvent:"mouseDown" event:ev]; }
- (void)rightMouseDown:(NSEvent *)ev { [self logEvent:"rightMouseDown" event:ev]; }
@end

static int runTouchProbe(CGDirectDisplayID d, double seconds, int maxEvents) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    printDisplayStatus("probe-start", d);
    NSScreen *scr = nil;
    for (NSScreen *candidate in [NSScreen screens]) {
        if ([candidate.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == d) {
            scr = candidate;
            break;
        }
    }
    if (!scr) { fprintf(stderr, "No AppKit screen for panel\n"); return 1; }
    NSRect frame = scr.frame;
    NSWindow *win = [[NSWindow alloc] initWithContentRect:frame
                                                styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    [win setLevel:NSScreenSaverWindowLevel];
    [win setOpaque:NO];
    [win setBackgroundColor:[NSColor colorWithWhite:0.0 alpha:0.02]];
    [win setIgnoresMouseEvents:NO];
    [win setCollectionBehavior:NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary];

    OPDTouchProbeView *view = [[OPDTouchProbeView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    view.panelID = d;
    view.maxEvents = maxEvents;
    [win setContentView:view];
    [win makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    printf("[probe-ready] listening %.1fs maxEvents=%d frame=(%.0f,%.0f %.0fx%.0f)\n",
           seconds, maxEvents, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height);
    fflush(stdout);

    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [NSApp stop:nil];
        // Post dummy event to break runloop promptly
        NSEvent *dummy = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                            location:NSZeroPoint
                                       modifierFlags:0
                                           timestamp:0
                                        windowNumber:0
                                             context:nil
                                             subtype:0
                                               data1:0
                                               data2:0];
        [NSApp postEvent:dummy atStart:YES];
    });
    [NSApp run];
    printf("[probe-done] events=%d\n", view.eventCount);
    fflush(stdout);
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CGDirectDisplayID d = tb710fuBuiltinDisplayID();
        if (!d) {
            fprintf(stderr, "TB710FU panel missing or ambiguous\n");
            return 1;
        }
        if (argc < 2 || strcmp(argv[1], "status") == 0) {
            printDisplayStatus("status", d);
            (void)loadMPDisplay(d, YES);
            void *sls = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
            void *fn = sls ? dlsym(sls, "SLSSetDisplayRotation") : NULL;
            printf("[sls] SLSSetDisplayRotation=%s\n", fn ? "AVAILABLE" : "MISSING");
            return 0;
        }

        if (strcmp(argv[1], "probe-touch") == 0) {
            double sec = (argc >= 3 && argv[2][0] != '-') ? atof(argv[2]) : 8.0;
            int maxEv = 0;
            for (int i = 2; i < argc; i++) {
                if (strncmp(argv[i], "--max-events=", 13) == 0) maxEv = atoi(argv[i] + 13);
            }
            return runTouchProbe(d, sec, maxEv);
        }

        int targetDeg = -1;
        const char *api = "sls";
        BOOL keepScale = NO;
        double explicitScale = 0.0;

        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--reset") == 0) {
                targetDeg = 0;
            } else if (strcmp(argv[i], "0") == 0 || strcmp(argv[i], "90") == 0 ||
                       strcmp(argv[i], "180") == 0 || strcmp(argv[i], "270") == 0) {
                targetDeg = atoi(argv[i]);
            } else if (strncmp(argv[i], "--api=", 6) == 0) {
                api = argv[i] + 6;
            } else if (strcmp(argv[i], "--keep-scale") == 0) {
                keepScale = YES;
            } else if (strncmp(argv[i], "--scale=", 8) == 0) {
                explicitScale = atof(argv[i] + 8);
            }
        }

        if (targetDeg < 0) {
            fprintf(stderr, "Usage: %s [status | <0|90|180|270|--reset> [--api=mp|sls] [--keep-scale] [--scale=3.125] | probe-touch [sec]]\n", argv[0]);
            return 2;
        }

        const TB710FURotationMode savedMode = tbRotationSnapshot(d);
        printDisplayStatus("before", d);
        double t0 = now_ms();
        int rc = 0;

        if (strcmp(api, "mp") == 0) {
            id mp = loadMPDisplay(d, YES);
            if (!mp) {
                fprintf(stderr, "[mp] failed to load MPDisplay\n");
                return 3;
            }
            SEL selSet = NSSelectorFromString(@"setOrientation:");
            if (![mp respondsToSelector:selSet]) {
                fprintf(stderr, "[mp] setOrientation: missing\n");
                return 3;
            }
            ((void (*)(id, SEL, int))objc_msgSend)(mp, selSet, targetDeg);
        } else if (strcmp(api, "sls") == 0) {
            void *sls = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
            SLSSetDisplayRotationFn fn = sls ? (SLSSetDisplayRotationFn)dlsym(sls, "SLSSetDisplayRotation") : NULL;
            if (!fn) {
                fprintf(stderr, "[sls] SLSSetDisplayRotation not found\n");
                return 3;
            }
            CGError err = fn(d, (uint32_t)targetDeg);
            printf("[sls] SLSSetDisplayRotation(0x%x, %d) -> err=%d\n", d, targetDeg, err);
            rc = (err == kCGErrorSuccess) ? 0 : (int)err;
        } else {
            fprintf(stderr, "Unknown --api=%s (use mp or sls)\n", api);
            return 2;
        }

        double dt = now_ms() - t0;
        printf("[rotate] api=%s target=%d elapsed_ms=%.1f\n", api, targetDeg, dt);
        // Wait briefly for WindowServer mode update to settle
        usleep(120000);
        printDisplayStatus("after", d);

        if (rc == 0 && (keepScale || (isfinite(explicitScale) && explicitScale > 0.5))) {
            rc = tbRestoreRotationMode(d, savedMode, explicitScale);
            if (rc) fprintf(stderr, "[scale] could not restore panel mode (error %d)\n", rc);
            printDisplayStatus("after-scale", d);
        }
        return rc;
    }
}
