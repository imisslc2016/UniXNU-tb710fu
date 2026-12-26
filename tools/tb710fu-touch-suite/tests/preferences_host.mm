// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the actual Objective-C++ preference bridge against in-memory domains.
// No IOKit device, real user defaults, distributed notifications or login RPC.
#import <AppKit/AppKit.h>
#import <IOKit/hid/IOHIDManager.h>
#include <cassert>

static NSMutableDictionary<NSString *, NSMutableDictionary<NSString *, id> *> *domains;
static NSMutableArray<NSString *> *writes;
static NSMutableArray<NSString *> *notifications;
static NSMutableArray<NSString *> *synchronizedDomains;
static unsigned singleReads, batchReads;
static bool failBatch;

static NSMutableDictionary<NSString *, id> *prefs(CFStringRef domain) {
    NSString *name = (__bridge NSString *)domain;
    if (!domains[name]) domains[name] = [NSMutableDictionary dictionary];
    return domains[name];
}

static CFPropertyListRef fakeCopyPref(CFStringRef key, CFStringRef domain, CFStringRef, CFStringRef) {
    ++singleReads;
    return CFBridgingRetain(prefs(domain)[(__bridge NSString *)key]);
}
static CFDictionaryRef fakeCopyBatch(CFArrayRef keys, CFStringRef domain, CFStringRef user, CFStringRef host) {
    assert(keys && user == kCFPreferencesCurrentUser && host == kCFPreferencesAnyHost);
    ++batchReads;
    if (failBatch) return nullptr;
    NSArray *names = (__bridge NSArray *)keys;
    assert(names.count == [NSSet setWithArray:names].count);
    assert(names.count == (domain == kCFPreferencesAnyApplication ? 4u :
        CFEqual(domain, CFSTR("com.apple.AppleMultitouchTrackpad")) ? 15u : 8u));
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    for (NSString *name in names) {
        id value = prefs(domain)[name];
        if (value) out[name] = value;
    }
    return (CFDictionaryRef)CFBridgingRetain(out);
}
static void fakeSetPref(CFStringRef key, CFPropertyListRef value, CFStringRef domain,
                        CFStringRef, CFStringRef) {
    [writes addObject:(__bridge NSString *)key];
    prefs(domain)[(__bridge NSString *)key] = (__bridge id)value;
}
static Boolean fakeSyncPref(CFStringRef domain, CFStringRef, CFStringRef) {
    [synchronizedDomains addObject:(__bridge NSString *)domain];
    return true;
}

#define CFPreferencesCopyValue fakeCopyPref
#define CFPreferencesCopyMultiple fakeCopyBatch
#define CFPreferencesSetValue fakeSetPref
#define CFPreferencesSynchronize fakeSyncPref
#import "../OPDTouchControl/OPDHidBridge.mm"

extern "C" void opd_reload_control_center(void) { assert(false); }

static opd2515_kbd::KbdInjectDecoded packet;

@interface TestPreferences : OPDTouchBridge
@property(nonatomic) unsigned pushes;
@end
@implementation TestPreferences
- (void)reconnectIOKitIfNeeded {}
- (BOOL)pullFromKernelNotify:(BOOL)notify { (void)notify; return YES; }
- (BOOL)pushConfigToKernelWithMode:(uint32_t)mode {
    assert(mode == 0);
    ++_pushes;
    return YES;
}
- (void)updateOrientationTimer {}
- (void)syncDisplayStateToUnlockDaemon {}
- (void)postTrackpadPreferenceNotification:(NSString *)name { [notifications addObject:name]; }
- (BOOL)sendKbdInjectPacket:(const uint8_t * _Nonnull)bytes {
    return opd2515_kbd::decodeKbdInjectReport(bytes, packet);
}
@end

static void resetLog() {
    [writes removeAllObjects];
    [notifications removeAllObjects];
    [synchronizedDomains removeAllObjects];
}

static void testKeyboardBridge(TestPreferences *bridge) {
    using namespace opd2515_kbd;
    const uint8_t keys[] = {0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b};
    assert([bridge sendKeyStateMods:kModLShift keys:keys count:6]);
    assert(packet.op == kKbdOpSetKeyState && packet.mods == kModLShift);
    assert(!memcmp(packet.keys, keys, sizeof keys));
    assert([bridge sendKeyStateMods:kModLShift keys:nullptr count:0]);
    assert(packet.mods == kModLShift && packet.keys[0] == 0);
    assert([bridge clearAllKeys] && packet.op == kKbdOpClearAll);

    __block int downs = 0, lifts = 0, cancels = 0;
    bridge.onTouchScreenEdge = ^(BOOL down, double, double) {
        if (down) ++downs;
        else ++lifts;
    };
    bridge.onTouchScreenCancel = ^{ ++cancels; };
    uint8_t frame[62] = {3, 3, 4, 8, 0, 11, 0};
    frame[61] = 1;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    frame[1] = 0; // Tip=0, TouchValid=0, same sensor ID and position.
    [bridge handleRawTouchReport:frame length:sizeof frame];
    assert(downs == 1 && cancels == 1 && !lifts);
    frame[1] = 3;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    frame[1] = 2; // A normal lift must still reach double-tap detection.
    [bridge handleRawTouchReport:frame length:sizeof frame];
    assert(downs == 2 && cancels == 1 && lifts == 1);
    frame[1] = 3;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    frame[7] = 3;
    frame[8] = 5;
    frame[61] = 2;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    frame[1] = 2;
    frame[61] = 1;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    frame[7] = 2;
    frame[61] = 0;
    [bridge handleRawTouchReport:frame length:sizeof frame];
    assert(downs == 3 && cancels == 2 && lifts == 1);
}

int main() {
    @autoreleasepool {
        domains = [NSMutableDictionary dictionary];
        writes = [NSMutableArray array];
        notifications = [NSMutableArray array];
        synchronizedDomains = [NSMutableArray array];
        TestPreferences *b = [[TestPreferences alloc] init];
        testKeyboardBridge(b);
        auto mt = prefs((__bridge CFStringRef)kDomainMultitouch);
        auto app = prefs((__bridge CFStringRef)kDomainApp);
        auto global = prefs(kCFPreferencesAnyApplication);
        NSString *four = @"TrackpadFourFingerPinchGesture";
        NSString *five = @"TrackpadFiveFingerPinchGesture";
        NSString *vert = @"TrackpadFourFingerVertSwipeGesture";
        NSString *speed = @"com.apple.trackpad.scaling";
        global[speed] = @0.91357;
        mt[vert] = @7;
        mt[@"Clicking"] = @0;
        mt[@"Dragging"] = @0;
        [synchronizedDomains removeAllObjects];
        singleReads = batchReads = 0;
        [b loadMacOSTrackpadPreferencesIntoCfg];
        assert(batchReads == 3 && singleReads == 0 && synchronizedDomains.count == 3);
        assert([NSSet setWithArray:synchronizedDomains].count == 3);
        failBatch = true;
        assert(![b loadMacOSTrackpadPreferencesIntoCfg]);
        assert(batchReads == 6 && singleReads == 27 && synchronizedDomains.count == 6);
        failBatch = false;
        assert(b.tapToClick && b.tapDrag);
        resetLog();
        [b setTapToClickValue:NO]; // old panel cannot disable the only left click
        [b setTapDragValue:NO];
        assert(b.tapToClick && !b.tapDrag);
        assert([writes isEqualToArray:@[@"VirtualTrackpadTapDrag"]] && !notifications.count);
        assert([synchronizedDomains isEqualToArray:@[kDomainApp]]);
        assert([mt[@"Clicking"] isEqual:@0] && [mt[@"Dragging"] isEqual:@0]);
        mt[@"Dragging"] = @1;
        [b loadMacOSTrackpadPreferencesIntoCfg];
        assert(b.tapToClick && !b.tapDrag);
        assert(b.showDesktopPinch);
        for (NSString *key in @[four, five]) {
            [mt removeObjectForKey:four];
            [mt removeObjectForKey:five];
            mt[key] = @0;
            [b loadMacOSTrackpadPreferencesIntoCfg];
            assert(!b.showDesktopPinch);
            resetLog();
            [b setShowDesktopPinchValue:YES];
            assert([writes isEqualToArray:@[key]] && [mt[key] isEqual:@2]);
            assert([synchronizedDomains isEqualToArray:@[kDomainMultitouch]]);
            NSString *sibling = [key isEqual:four] ? five : four;
            assert(mt[sibling] == nil);
            [b setShowDesktopPinchValue:NO];
            assert([mt[key] isEqual:@0]);
        }

        mt[four] = @0;
        mt[five] = @3;
        [b loadMacOSTrackpadPreferencesIntoCfg];
        assert(b.showDesktopPinch);
        NSDictionary *original = [mt copy];
        resetLog();
        [b setRotationLockedValue:YES];
        [b setRotationAnimationValue:NO];
        [b setAutoRotateEnableValue:NO];
        [b setDynamicVolumeKeysValue:NO];
        [b setFourFingerSingleTapToggleValue:YES];
        assert(writes.count == 5 && synchronizedDomains.count == 5 && !notifications.count);
        for (NSString *domain in synchronizedDomains) assert([domain isEqual:kDomainApp]);
        assert([app[@"RotationLocked"] boolValue] && ![app[@"RotationAnimation"] boolValue]);
        assert([mt isEqualToDictionary:original] && global.count == 1 && [global[speed] isEqual:@0.91357]);

        // Simulate a concurrent System Settings change between poll and edit.
        mt[vert] = @0;
        resetLog();
        [b setSmartZoomValue:NO];
        [b setSmartZoomValue:NO];
        assert([writes isEqualToArray:@[@"TrackpadTwoFingerDoubleTapGesture"]]);
        assert([mt[vert] isEqual:@0] && [mt[four] isEqual:@0] && [mt[five] isEqual:@3]);
        assert([notifications isEqualToArray:@[@"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification"]]);
        resetLog();
        [b loadMacOSTrackpadPreferencesIntoCfg];
        assert(!b.fourFingerVert && !b.smartZoom && !writes.count);
        resetLog();
        [b setNaturalScrollValue:NO];
        assert([writes isEqualToArray:@[@"com.apple.swipescrolldirection"]]);
        assert([notifications isEqualToArray:@[@"SwipeScrollDirectionDidChangeNotification"]]);
        assert([global[speed] isEqual:@0.91357] && global.count == 2);
        resetLog();
        [b setShowDesktopPinchValue:NO];
        assert([writes isEqualToArray:@[five]]);
        [b loadMacOSTrackpadPreferencesIntoCfg];
        assert(!b.showDesktopPinch);
        // Opening the panel between a System Settings edit and its
        // notification must forward the settings without rewriting defaults.
        [b setValue:@YES forKey:@"hidConnected"];
        mt[vert] = @2;
        mt[@"TrackpadThreeFingerDrag"] = @YES;
        mt[@"TrackpadTwoFingerDoubleTapGesture"] = @1;
        resetLog();
        unsigned before = b.pushes;
        [b refreshNow];
        assert(b.fourFingerVert && b.threeFingerDrag && b.smartZoom);
        assert(b.pushes == before + 1 && !writes.count && !notifications.count);
        [b refreshNow];
        [b onMacOSTrackpadPrefChanged:[NSNotification notificationWithName:@"test" object:nil]];
        assert(b.pushes == before + 1);
        singleReads = batchReads = 0;
        for (unsigned i = 0; i < 30; ++i) {
            [b onMacOSTrackpadPrefChanged:[NSNotification notificationWithName:@"test" object:nil]];
        }
        assert(b.pushes == before + 1 && !writes.count && !notifications.count);
        assert(batchReads == 90 && singleReads == 0);
        puts("PASS: Report 3 cancellation, Report 7 rollover, isolated trackpad and app-only changes");
    }
}
