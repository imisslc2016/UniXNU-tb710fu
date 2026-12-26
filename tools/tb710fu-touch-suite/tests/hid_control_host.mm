// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the production bridge with simulated HID transport and console state.
// No GUI startup, physical HID matching, preferences writes or notifications.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <IOKit/hid/IOHIDManager.h>
#include <atomic>
#include <cassert>
#include <initializer_list>
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
#include "Tb710fuTouchRouting.h"

static IOReturn openResult, readResult, configResult;
static std::atomic<IOReturn> keyResult{kIOReturnSuccess};
static std::atomic<unsigned> opened{0}, closed{0}, keys{0};
static std::atomic<unsigned> notReadyWrites{0};
static std::atomic<uint64_t> primary{0}, secondary{0};
static opd2515_kbd::KbdInjectDecoded wire[64];
static bool shortReport;
static bool consoleSession = true;
static tb_touch::Control requested{opd2515_touch::defaultGestureConfig(), opd2515_touch::kModeTrackpad, 3};
static uint32_t publishedMode = opd2515_touch::kModeTouch, publishedSeq = 4;

static CFDictionaryRef fakeSession(void) {
    return consoleSession ? CFDictionaryCreate(nullptr, nullptr, nullptr, 0, nullptr, nullptr) : nullptr;
}

static IOReturn fakeOpen(IOHIDDeviceRef, IOOptionBits) {
    if (!openResult) ++opened;
    return openResult;
}
static IOReturn fakeClose(IOHIDDeviceRef, IOOptionBits) {
    ++closed;
    return kIOReturnSuccess;
}
static CFTypeRef fakeProperty(IOHIDDeviceRef, CFStringRef key) {
    if (CFEqual(key, CFSTR(kIOHIDVendorIDKey))) return (__bridge CFTypeRef)@(0x17ef);
    if (CFEqual(key, CFSTR(kIOHIDProductIDKey))) return (__bridge CFTypeRef)@(0x0008);
    return nullptr;
}
static IOReturn fakeGet(IOHIDDeviceRef, IOHIDReportType type, CFIndex rid, uint8_t *out, CFIndex *n) {
    using namespace opd2515_touch;
    assert(type == kIOHIDReportTypeFeature && rid == kTouchCtrlReportId && *n == kTouchCtrlReportLen);
    uint8_t packet[kTouchCtrlReportLen] = {};
    encodeTouchControlReport(requested.mode, requested.modeSeq, requested.cfg, kCtrlApplyMode, packet);
    *n -= shortReport ? 1 : 0;
    memcpy(out, packet + (shortReport ? 1 : 0), (size_t)*n);
    return readResult;
}
static IOReturn fakeSet(IOHIDDeviceRef, IOHIDReportType type, CFIndex rid, const uint8_t *data, CFIndex n) {
    assert(type == kIOHIDReportTypeFeature);
    if (rid == opd2515_touch::kTouchCtrlReportId) {
        using namespace opd2515_touch;
        if (shortReport && n == kTouchCtrlReportLen) return kIOReturnBadArgument;
        if (configResult) return configResult;
        assert(n == kTouchCtrlReportLen || n == kTouchCtrlReportLen - 1);
        uint8_t packet[kTouchCtrlReportLen] = {kTouchCtrlReportId};
        memcpy(packet + (kTouchCtrlReportLen - n), data, (size_t)n);
        return requested.request(packet) ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    using namespace opd2515_kbd;
    assert(rid == kKbdInjectReportId);
    IOReturn result = keyResult.load();
    if (result != kIOReturnSuccess) return result;
    assert(n == kKbdInjectReportLen || n == kKbdInjectReportLen - 1);
    uint8_t packet[kKbdInjectReportLen] = {kKbdInjectReportId};
    memcpy(packet + (kKbdInjectReportLen - n), data, (size_t)n);
    KbdInjectDecoded decoded = {};
    assert(decodeKbdInjectReport(packet, decoded));
    if (decoded.op == kKbdOpSetDirectRect) {
        if (notReadyWrites.load()) {
            --notReadyWrites;
            return kIOReturnNotReady;
        }
        const uint64_t packed = packDirectRect(decoded.rect);
        if (decoded.rectFlags & kKbdRectFlagSecondary) secondary = packed;
        else {
            primary = packed;
            if (!packed) secondary = 0;
        }
    }
    assert(keys.load() < sizeof(wire) / sizeof(wire[0]));
    wire[keys.load()] = decoded;
    ++keys;
    return result;
}
#include "../TB710FURotation.h"
static TB710FURotationMode fakeSnapshot(CGDirectDisplayID) { return {}; }
static double fakeRotation(CGDirectDisplayID) { return 0; }
#define tb710fuBuiltinDisplayID() (0xdeadU)
#define tbRotationSnapshot fakeSnapshot
#define CGDisplayRotation fakeRotation
#define CGSessionCopyCurrentDictionary fakeSession
#define IOHIDDeviceOpen fakeOpen
#define IOHIDDeviceClose fakeClose
#define IOHIDDeviceGetProperty fakeProperty
#define IOHIDDeviceGetReport fakeGet
#define IOHIDDeviceSetReport fakeSet
#import "../OPDTouchControl/OPDHidBridge.mm"

extern "C" void opd_reload_control_center(void) { assert(false); }

@interface TestControl : OPDTouchBridge
@property(nonatomic) unsigned watcherAttempts;
@property(nonatomic, assign) IOHIDDeviceRef nextMatch;
@end
@implementation TestControl
- (void)writeSharedModeState {}
- (void)setupIOKitBridge {
    if (IOHIDDeviceRef dev = self.nextMatch) {
        self.nextMatch = nullptr;
        [self attachControlDevice:dev];
    }
}
- (void)attachIORegistryInterest { self.watcherAttempts++; }
- (BOOL)readKernelModeFromIORegistry:(uint32_t *)mode seq:(uint32_t *)seq {
    *mode = publishedMode;
    *seq = publishedSeq;
    return YES;
}
@end

static void waitFor(bool (^done)(void)) {
    CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 2.0;
    while (!done() && CFAbsoluteTimeGetCurrent() < end)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    assert(done());
}

static void testModeSwitches(TestControl *bridge) {
    using namespace opd2515_touch;
    __block unsigned hud = 0;
    bridge.onModeSwitched = ^(uint32_t mode) {
        assert(mode == requested.mode);
        ++hud;
    };
    [bridge setTouchMode:kModeMouse];
    assert(bridge.mode == kModeMouse && bridge.modeSeq == requested.modeSeq && hud == 1);
    assert([touchModeName(bridge.mode) isEqualToString:@"mouse"]);
    [bridge handleKernelModePropertyChange]; // stale registry value cannot undo Report 6
    [bridge setTouchMode:kModeMouse];
    assert(bridge.mode == kModeMouse && hud == 1);
    [bridge toggleTouchTrackpadMode];
    assert(bridge.mode == kModeTrackpad && hud == 2);
    [bridge toggleTouchTrackpadMode];
    assert(bridge.mode == kModeTouch && hud == 3);

    // Receive the driver's debug mode without adding it to the normal picker.
    uint8_t packet[kTouchCtrlReportLen] = {};
    encodeTouchControlReport(kModeBoth, requested.modeSeq, requested.cfg, kCtrlApplyMode, packet);
    assert(requested.request(packet));
    for (auto mode : {kModeBoth, kModeTrackpad, kModeTouch}) {
        if (mode != kModeBoth) assert(requested.toggle(requested.modeSeq));
        publishedMode = requested.mode;
        publishedSeq = requested.modeSeq;
        [bridge handleKernelModePropertyChange];
        [bridge handleKernelModePropertyChange];
        assert(bridge.mode == mode && bridge.modeSeq == publishedSeq);
        if (mode == kModeBoth) assert([touchModeName(bridge.mode) isEqualToString:@"both"]);
    }
    assert(hud == 6);
    bridge.onModeSwitched = nil;
}

static void checkTouch(int32_t x, bool direct) {
    tb_touch::Routing routing = {};
    opd2515_touch::TouchGestureEngine engine;
    opd2515_touch::initGestureEngine(engine);
    const tb710fu_track_point p = {10, x, 1650, 1};
    const auto frame = routing.route(engine, opd2515_touch::kModeTrackpad, 99, &p, 1,
        opd2515_kbd::unpackDirectRect(primary.load()), opd2515_kbd::unpackDirectRect(secondary.load()));
    assert(frame.mask == frame.keys && frame.keys == (direct ? tb_touch::bit(10) : 0u));
}

static void testRectRecovery(TestControl *bridge, IOHIDDeviceRef dev) {
    using namespace opd2515_kbd;
    enum Layout { hidden, single, split };
    __block Layout layout = split;
    __block int32_t rotation = 0;
    __block unsigned requests = 0;
    __block unsigned interruptions = 0;
    __weak TestControl *weakBridge = bridge;
    bridge.onKeyboardInputInterrupted = ^{
        assert([NSThread isMainThread] && !weakBridge.keyboardInputAvailable);
        ++interruptions;
    };
    bridge.onDirectTouchRectRequested = ^{
        TestControl *b = weakBridge;
        assert([NSThread isMainThread] && b.keyboardInputAvailable);
        ++requests;
        if (layout == hidden) {
            assert([b clearDirectTouchRect]);
            return;
        }
        const NSRect screen = NSMakeRect(0, 0, 1600, 1000);
        const NSRect left = NSMakeRect(0, 0, layout == split ? 648 : 1600, 300);
        const NSRect right = layout == split ? NSMakeRect(952, 0, 648, 300) : NSZeroRect;
        assert([b syncLogicalPanelFrame:left inScreenFrame:screen rotationDeg:rotation]);
        assert([b syncSecondaryLogicalPanelFrame:right inScreenFrame:screen rotationDeg:rotation]);
    };
    waitFor(^bool{ return keys.load() >= 4; }); // two successful attaches before this test
    const unsigned first = keys.load();
    const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    onHidDeviceRemoved((__bridge void *)bridge, kIOReturnSuccess, nullptr, dev);
    bridge.nextMatch = dev;
    onHidDeviceMatched((__bridge void *)bridge, kIOReturnSuccess, nullptr, dev);
    assert(!bridge.hidConnected); // old device has not finished closing
    while (keys.load() < first + 4 && CFAbsoluteTimeGetCurrent() - start < 0.100)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
    assert(keys.load() == first + 4 && requests == 1 && bridge.hidConnected);
    assert(interruptions == 1);
    assert(wire[first].op == kKbdOpClearAll);
    assert(wire[first + 1].op == kKbdOpSetDirectRect && !isDirectRectEnabled(wire[first + 1].rect));
    assert(isDirectRectEnabled(wire[first + 2].rect) && !(wire[first + 2].rectFlags & kKbdRectFlagSecondary));
    assert(isDirectRectEnabled(wire[first + 3].rect) && (wire[first + 3].rectFlags & kKbdRectFlagSecondary));
    checkTouch(400, true);
    checkTouch(2800, true);
    checkTouch(1600, false);

    NSNotification *wake = [NSNotification notificationWithName:NSWorkspaceScreensDidWakeNotification object:nil];
    consoleSession = false;
    [bridge onDirectTouchWake:wake];
    assert(requests == 1);
    consoleSession = true;
    layout = single;
    rotation = 90;
    primary = 0;
    secondary = 0;
    notReadyWrites = 4; // both Report 7 encodings refused for both zones
    [bridge onDirectTouchWake:wake];
    assert(requests == 2);
    waitFor(^bool{ return keys.load() >= first + 6; });
    assert(requests == 3 && !secondary.load());
    checkTouch(2640, true);
    checkTouch(1600, false);

    // Hiding before the retry must invalidate both wings, even if the
    // pre-sleep panel still has a valid frame.
    layout = split;
    notReadyWrites = 4;
    [bridge onDirectTouchWake:wake];
    layout = hidden;
    waitFor(^bool{ return keys.load() >= first + 7; });
    assert(requests == 5 && !primary.load() && !secondary.load());
    checkTouch(400, false);
    checkTouch(2800, false);

    // Both display and system notifications can arrive for one sleep.
    // Suppress stale heartbeat writes and retries, restore once on wake.
    const unsigned sleeping = keys.load();
    NSNotification *sleep = [NSNotification notificationWithName:NSWorkspaceScreensDidSleepNotification object:nil];
    [bridge onDirectTouchSleep:sleep];
    [bridge onDirectTouchSleep:sleep];
    assert(interruptions == 2 && !bridge.keyboardInputAvailable);
    const uint8_t usage = 4;
    assert(![bridge sendKeyStateMods:0 keys:&usage count:1]);
    [bridge requestDirectTouchRectWithRetries:2];
    assert(requests == 5);
    waitFor(^bool{ return keys.load() >= sleeping + 2; });
    assert(wire[sleeping].op == kKbdOpClearAll && !isDirectRectEnabled(wire[sleeping + 1].rect));
    layout = split;
    rotation = 0;
    [bridge onDirectTouchWake:wake];
    assert(bridge.keyboardInputAvailable && requests == 6);
    assert([bridge sendKeyStateMods:0 keys:&usage count:1]);
    [bridge onDirectTouchWake:wake];
    waitFor(^bool{ return keys.load() >= sleeping + 9; });
    assert(keys.load() == sleeping + 9 && requests == 7);
    assert(wire[sleeping + 2].op == kKbdOpClearAll && !isDirectRectEnabled(wire[sleeping + 3].rect));
    assert(isDirectRectEnabled(wire[sleeping + 4].rect) && isDirectRectEnabled(wire[sleeping + 5].rect));
    assert(wire[sleeping + 6].op == kKbdOpSetKeyState);
    assert(wire[sleeping + 7].op == kKbdOpSetDirectRect && wire[sleeping + 8].op == kKbdOpSetDirectRect);
    checkTouch(400, true);
    checkTouch(2800, true);
    // A console session can remain active with its display asleep.
    // Polling alone must never re-arm the desktop's keyboard zones.
    [bridge onDirectTouchSleep:sleep];
    assert(![bridge desktopInputReadyForPoll] && !bridge.keyboardInputAvailable);
    consoleSession = false;
    [bridge onDirectTouchWake:wake];
    assert(![bridge desktopInputReadyForPoll]);
    [bridge onDirectTouchSleep:sleep]; // late sleep supersedes the pending wake
    consoleSession = true;
    assert(![bridge desktopInputReadyForPoll] && requests == 7);
    consoleSession = false;
    [bridge onDirectTouchWake:wake];
    assert(!bridge.keyboardInputAvailable && requests == 7);
    consoleSession = true;
    assert([bridge desktopInputReadyForPoll] && bridge.keyboardInputAvailable);
    assert([bridge desktopInputReadyForPoll] && requests == 8);
    waitFor(^bool{ return keys.load() >= sleeping + 15; });
    assert(keys.load() == sleeping + 15 && interruptions == 3);
    bridge.onKeyboardInputInterrupted = nil;
    bridge.onDirectTouchRectRequested = nil;
}

// Neither callback can reach the actual rotation API. The stale callback
// must leave the second turn alone even if the session changes again.
static void testInterruptedRotation(void) {
    TestControl *bridge = [[TestControl alloc] init];
    [bridge setValue:@YES forKey:@"bridgeRunning"];
    __block void (^pending)(void) = nil;
    __block void (^complete)(void) = nil;
    __block int32_t requestedDegrees = 0;
    bridge.onRotationWillChange = ^(int32_t degrees, void (^commit)(void), void (^finish)(void)) {
        pending = [commit copy];
        complete = [finish copy];
        requestedDegrees = degrees;
    };
    [bridge setDisplayRotationDeg:90 fromUser:YES];
    assert(requestedDegrees == 90 && pending);
    void (^stale)(void) = pending;
    void (^discarded)(void) = complete;
    [bridge setDisplayRotationDeg:180 fromUser:NO];
    [bridge setDisplayRotationDeg:270 fromUser:YES];
    [bridge setDisplayRotationDeg:180 fromUser:YES];
    assert(requestedDegrees == 90);
    // Simulate a failed display change. Only the last manual request survives.
    discarded();
    assert(requestedDegrees == 180);
    [bridge setDisplayRotationDeg:90 fromUser:YES];
    NSNotification *note = [NSNotification notificationWithName:@"test" object:nil];
    [bridge onDirectTouchSleep:note];
    [bridge onDirectTouchWake:note];
    [bridge setDisplayRotationDeg:270 fromUser:NO];
    assert(requestedDegrees == 270 && pending != stale);
    consoleSession = false;
    stale();
    discarded();
    assert([[bridge valueForKey:@"rotationInFlight"] boolValue]);
    pending();
    complete();
    assert(![[bridge valueForKey:@"rotationInFlight"] boolValue]);
    consoleSession = true;
    bridge.onRotationWillChange = nil;
    [bridge setValue:@NO forKey:@"bridgeRunning"];
}

@interface TimerControl : TestControl
@end
@implementation TimerControl
- (void)commitConfigChange {}
- (void)syncDisplayStateToUnlockDaemon {}
- (void)seedGestureActionSequence {}
- (void)reconnectIOKitIfNeeded {}
@end

static void testSleepTimers() {
    TimerControl *bridge = [TimerControl new];
    [bridge setValue:@YES forKey:@"bridgeRunning"];
    [bridge setAutoRotateEnableValue:YES];
    [bridge setRotationLockedValue:NO];
    [bridge reconcileDeviceTimers];
    auto fast = [&]() -> NSTimer * { return [bridge valueForKey:@"orientationTimer"]; };
    auto slow = [&]() -> NSTimer * { return [bridge valueForKey:@"pollTimer"]; };
    NSTimer *imu = fast(), *prefs = slow();
    assert(imu.valid && prefs.valid);
    [bridge setValue:@2 forKey:@"manualTurn"];
    NSNotification *sleep = [NSNotification notificationWithName:NSWorkspaceScreensDidSleepNotification object:nil];
    NSNotification *wake = [NSNotification notificationWithName:NSWorkspaceScreensDidWakeNotification object:nil];
    [bridge onDirectTouchSleep:sleep];
    assert(!imu.valid && !prefs.valid && !fast() && !slow());
    assert([[bridge valueForKey:@"manualTurn"] intValue] == 2);
    [bridge updateOrientationTimer]; // stale preference callback
    assert(!fast());
    consoleSession = false;
    [bridge onDirectTouchWake:wake];
    NSTimer *retry = slow();
    assert(retry.valid && !fast() && ![bridge desktopInputReadyForPoll]);
    [bridge onDirectTouchSleep:sleep];
    assert(!retry.valid && !fast() && !slow());
    [bridge onDirectTouchWake:wake];
    consoleSession = true;
    assert([bridge desktopInputReadyForPoll]);
    imu = fast(); prefs = slow();
    assert(imu.valid && prefs.valid);
    [bridge onDirectTouchWake:wake];
    assert(imu == fast() && prefs == slow());
    [bridge setRotationLockedValue:YES];
    assert(!imu.valid && !fast() && prefs == slow());
    [bridge onDirectTouchSleep:sleep];
    [bridge onDirectTouchWake:wake];
    assert(slow().valid && !fast());
    [bridge setValue:@NO forKey:@"bridgeRunning"];
    [bridge reconcileDeviceTimers];
    assert(!slow() && !fast());
    puts("PASS sleep timers: suspended, early-wake poll only, duplicate wake, manual turn and rotation lock");
}

int main() {
    @autoreleasepool {
        testSleepTimers();
        TestControl *bridge = [[TestControl alloc] init];
        [bridge setValue:@YES forKey:@"bridgeRunning"];
        testInterruptedRotation();
        CFMutableDataRef storage = CFDataCreateMutable(kCFAllocatorDefault, 0);
        IOHIDDeviceRef dev = reinterpret_cast<IOHIDDeviceRef>(storage);
        assert(isSelfVirtualKeyboard(dev));
        openResult = kIOReturnExclusiveAccess;
        [bridge attachControlDevice:dev];
        assert(!bridge.hidConnected && !opened.load());
        openResult = kIOReturnSuccess;
        readResult = kIOReturnNotOpen;
        [bridge attachControlDevice:dev];
        assert(!bridge.hidConnected); // IORegistry-only fallback cannot validate HID.
        waitFor(^bool{ return ![[bridge valueForKey:@"hidClosing"] boolValue]; });
        readResult = kIOReturnSuccess;
        configResult = kIOReturnNoDevice;
        [bridge attachControlDevice:dev];
        assert(!bridge.hidConnected);
        waitFor(^bool{ return ![[bridge valueForKey:@"hidClosing"] boolValue]; });
        configResult = kIOReturnSuccess;
        shortReport = true;
        [bridge attachControlDevice:dev];
        [bridge attachControlDevice:dev];
        assert(bridge.hidConnected && bridge.mode == opd2515_touch::kModeTrackpad);
        assert(opened.load() == 3 && closed.load() == 2);
        [bridge reconnectIOKitIfNeeded];
        assert(bridge.watcherAttempts == 1);
        testModeSwitches(bridge);
        waitFor(^bool{ return keys.load() >= 2; });
        keyResult = kIOReturnNoSpace;
        assert([bridge clearAllKeys]);
        waitFor(^bool{ return [[bridge valueForKey:@"keyboardError"] intValue] == kIOReturnNoSpace; });
        assert(bridge.hidConnected);
        keyResult = kIOReturnNoDevice;
        assert([bridge clearAllKeys]);
        waitFor(^bool{ return !bridge.hidConnected && ![[bridge valueForKey:@"hidClosing"] boolValue]; });
        assert(![bridge clearAllKeys]);
        [bridge setTouchMode:opd2515_touch::kModeMouse];
        assert(bridge.mode == opd2515_touch::kModeTouch);
        keyResult = kIOReturnSuccess;
        shortReport = false;
        [bridge attachControlDevice:dev];
        assert(bridge.hidConnected);
        testRectRecovery(bridge, dev);
        onHidDeviceRemoved((__bridge void *)bridge, kIOReturnSuccess, nullptr, dev);
        waitFor(^bool{ return ![[bridge valueForKey:@"hidClosing"] boolValue]; });
        assert(!bridge.hidConnected && closed.load() == opened.load());
        CFRelease(storage);
        puts("PASS HID open/close, watcher and Report 6/7 failures, early reconnect, wake and hidden routing");
    }
}
