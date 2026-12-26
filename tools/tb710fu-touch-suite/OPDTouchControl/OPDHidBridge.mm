// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDHidBridge — IOKit HID Feature Report (0x27c6:0x9969, Vendor 0xFF00)
// + IORegistry Interest Notification + macOS Trackpad Settings bidirectional sync.
// Shares Opd2515TouchGesture.h directly with Tb710fuInputProbe.cpp.

#import "OPDHidBridge.h"
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/hid/IOHIDManager.h>
#import <CoreFoundation/CoreFoundation.h>

#include <dlfcn.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>
#include <sys/sysctl.h>
#include <vector>
#include "TB710FUMotion.h"
#include "../TB710FURotation.h"
#import <objc/message.h>
#include "TB710FUTouchPoint.h"
#include "TB710FUTapContact.h"
#include "Opd2515KbdProto.h"
#include "OPDUnlockCore.h"

NS_ASSUME_NONNULL_BEGIN

extern "C" void opd_reload_control_center(void);

uint32_t OPDPanelDisplayID(void) {
    return tb710fuBuiltinDisplayID();
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);
static CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = (SLSSetDisplayRotationFn)dlsym(h, "SLSSetDisplayRotation");
    });
    if (fn && fn(d, deg) == kCGErrorSuccess) return kCGErrorSuccess;
    // MonitorPanel only exposes the internal panel unambiguously on a single display.
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) || count != 1 || d != CGMainDisplayID())
        return kCGErrorNotImplemented;
    [[NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/MonitorPanel.framework"] load];
    id mgr = [[NSClassFromString(@"MPDisplayMgr") alloc] init];
    if (![mgr respondsToSelector:@selector(displays)]) return kCGErrorNotImplemented;
    NSArray *displays = ((id (*)(id, SEL))objc_msgSend)(mgr, @selector(displays));
    id panel = displays.firstObject;
    if (![panel respondsToSelector:@selector(setOrientation:)]) return kCGErrorNotImplemented;
    ((void (*)(id, SEL, int))objc_msgSend)(panel, @selector(setOrientation:), (int)deg);
    return kCGErrorSuccess;
}

static void preserveHiDPIScale(CGDirectDisplayID d, double targetEff) {
    if (!d || targetEff <= 0.5) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    BOOL landscape = (cw > ch);
    double hz = CGDisplayModeGetRefreshRate(cur);
    CGDisplayModeRelease(cur);

    size_t shortTarget = (size_t)llround(2000.0 / targetEff);
    size_t longTarget  = (size_t)llround(3200.0 / targetEff);
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th) return;

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2 || CGDisplayModeGetPixelHeight(m) != h * 2 || w != tw || h != th) continue;
        if (fabs(CGDisplayModeGetRefreshRate(m) - hz) > 0.5) continue;
        best = m;
        break;
    }
    if (best) {
        CGDisplayConfigRef cfg = NULL;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            if (CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL) == kCGErrorSuccess)
                CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            else CGCancelDisplayConfiguration(cfg);
        }
    }
    CFRelease(modes);
}

static uint32_t readCurrentEffectiveScaleMilli(CGDirectDisplayID d) {
    double eff = tbRotationScale(tbRotationSnapshot(d));
    if (eff <= 0.5) return 0u;
    return opd_unlock::clampDisplayScaleMilli((uint32_t)llround(eff * 1000.0));
}

static constexpr const char *kUnlockDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

static bool unlockDaemonRpc(const std::string &reqJson, std::string &respJson) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kUnlockDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) { close(fd); return false; }
        off += static_cast<size_t>(w);
    }
    char buf[2048];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 8192) break;
    }
    close(fd);
    return !respJson.empty();
}

static int32_t readCurrentDisplayRotationDeg(CGDirectDisplayID d) {
    if (!d) return 0;
    double r = CGDisplayRotation(d);
    return (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(r));
}

static BOOL isSessionOnConsole(void) {
    NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!sess || [sess[@"CGSSessionScreenIsLocked"] boolValue]) return NO;
    NSNumber *onCon = sess[(__bridge NSString *)kCGSessionOnConsoleKey];
    if (!onCon) return YES;
    return onCon.boolValue;
}

typedef void (*CoreDockSendNotifFn)(CFStringRef notification, void * _Nullable unused);
static void sendCoreDockNotification(CFStringRef notif) {
    static CoreDockSendNotifFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (CoreDockSendNotifFn)dlsym(h, "CoreDockSendNotification");
    });
    if (fn && notif) fn(notif, NULL);
}

// Use the existing system clock item. Never synthesize a click at an
// assumed menu bar position (the main display and language can change).
static void toggleNotificationCenter(void) {
    if (!isSessionOnConsole() || !AXIsProcessTrusted()) return;
    NSRunningApplication *control = [NSRunningApplication
        runningApplicationsWithBundleIdentifier:@"com.apple.controlcenter"].firstObject;
    if (!control) return;
    const pid_t pid = control.processIdentifier;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        AXUIElementRef app = AXUIElementCreateApplication(pid);
        if (!app) return;
        AXUIElementSetMessagingTimeout(app, 0.10f);
        CFTypeRef bar = nullptr, children = nullptr;
        if (AXUIElementCopyAttributeValue(app, CFSTR("AXExtrasMenuBar"), &bar) == kAXErrorSuccess &&
            bar && CFGetTypeID(bar) == AXUIElementGetTypeID() &&
            AXUIElementCopyAttributeValue((AXUIElementRef)bar, CFSTR("AXChildren"), &children) == kAXErrorSuccess &&
            children && CFGetTypeID(children) == CFArrayGetTypeID()) {
            CFArrayRef items = (CFArrayRef)children;
            for (CFIndex i = 0; i < CFArrayGetCount(items); ++i) {
                AXUIElementRef item = (AXUIElementRef)CFArrayGetValueAtIndex(items, i);
                if (CFGetTypeID(item) != AXUIElementGetTypeID()) continue;
                CFTypeRef name = nullptr;
                AXUIElementCopyAttributeValue(item, CFSTR("AXIdentifier"), &name);
                if (!name) continue;
                const bool clock = CFEqual(name, CFSTR("com.apple.menuextra.clock"));
                CFRelease(name);
                if (clock) {
                    if (isSessionOnConsole()) AXUIElementPerformAction(item, CFSTR("AXPress"));
                    break;
                }
            }
        }
        if (children) CFRelease(children);
        if (bar) CFRelease(bar);
        CFRelease(app);
    });
}

static NSString *const kDomainApp        = @"org.unixnu.OPDTouchControl";
static NSString *const kDomainMultitouch = @"com.apple.AppleMultitouchTrackpad";
static NSString *const kNotifSetMode        = @"org.unixnu.opdtouch.SetMode";
static NSString *const kNotifTogglePanel    = @"org.unixnu.opdtouch.TogglePanel";
static NSString *const kNotifSetRotation    = @"org.unixnu.opdtouch.SetRotation";
static NSString *const kNotifToggleRotLock  = @"org.unixnu.opdtouch.ToggleRotationLock";
static NSString *const kNotifSetAutoRotate  = @"org.unixnu.opdtouch.SetAutoRotate";
static NSString *const kNotifSetDynVol      = @"org.unixnu.opdtouch.SetDynamicVolume";
static NSString *const kNotifSetRotAnim     = @"org.unixnu.opdtouch.SetRotationAnimation";
static NSString *const kNotifOrientDidChg   = @"org.unixnu.opdtouch.OrientationDidChange";
static NSString *const kStateFilePath       = @"/tmp/opd2515_touch_mode.txt";
static NSString *const kControlStatePath    = @"/tmp/opd2515_control_state.json";
static NSString *const kNotifControlAction  = @"org.unixnu.opdtouch.ControlAction";
static NSString *const kRotStateFilePath    = @"/tmp/opd2515_display_rot.txt";

static NSString *touchModeName(uint32_t mode) {
    switch (mode) {
        case opd2515_touch::kModeTouch:    return @"touch";
        case opd2515_touch::kModeMouse:    return @"mouse";
        case opd2515_touch::kModeBoth:     return @"both";
        case opd2515_touch::kModeTrackpad: return @"trackpad";
        default: return @"unknown";
    }
}

static void closeHIDManager(IOHIDManagerRef _Nullable &mgr, CFStringRef mode) {
    if (!mgr) return;
    IOHIDManagerUnscheduleFromRunLoop(mgr, CFRunLoopGetMain(), mode);
    IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
    CFRelease(mgr);
    mgr = NULL;
}

@implementation OPDTouchBridge {
    IOHIDManagerRef       _hidMgr;
    IOHIDManagerRef       _touchMgr;
    TBTapContact          _tapContact;
    double                _lastTouchNormX;
    double                _lastTouchNormY;
    IOHIDDeviceRef        _ctrlDev; // retained while open, closed on _hidIoQueue
    uint64_t              _hidGeneration;
    uint64_t              _interestGeneration;
    BOOL                  _bridgeRunning;
    BOOL                  _keyboardAsleep;
    BOOL                  _awaitingConsoleWake;
    BOOL                  _hidClosing;
    BOOL                  _rematchAfterClose;
    uint64_t              _rectRecoverySeq;
    unsigned              _rectRetries; // only set inside the synchronous geometry callback
    IOReturn              _keyboardError;
    IOReturn              _lastQueuedError; // only touched on _hidIoQueue
    IOHIDManagerRef       _extKbdMgr;
    NSMutableSet<NSValue *> *_extKbdSet;
    IONotificationPortRef _notifyPort;
    io_object_t           _interestNotif;
    io_service_t          _ctrlService;
    NSTimer              *_pollTimer;

    uint32_t _mode;
    uint32_t _modeSeq;
    uint32_t _lastActionSeq;
    int32_t  _imuOrient;
    uint32_t _imuOrientSeq;
    NSTimer *_orientationTimer;
    int _candidateTurn, _stableSamples, _manualTurn;
    NSTimeInterval _lastRotation;
    int32_t  _displayRotDeg;
    uint32_t _displayScaleMilli;
    dispatch_queue_t _displaySyncQueue;
    uint64_t _displayGeneration;
    dispatch_queue_t _hidIoQueue;
    BOOL     _rotationAnimation;
    BOOL     _rotationInFlight;
    uint64_t _rotationGeneration;
    int32_t  _pendingManualRotation;
    BOOL     _hidConnected;
    BOOL     _hasExternalHardwareKeyboard;
    BOOL     _suppressPrefLoop;
    opd2515_touch::GestureConfig _cfg;
    // Compare against the last import or explicit edit, never against live
    // defaults. A concurrent change in System Settings belongs to that app.
    opd2515_touch::GestureConfig _savedPrefCfg;
    BOOL _savedPrefAnimation;
}

static void onServiceInterest(void * _Nullable refcon, io_service_t service, uint32_t messageType, void * _Nullable messageArgument) {
    (void)messageArgument;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)refcon;
    if (!self || service != self->_ctrlService) return;
    const uint64_t generation = self->_interestGeneration;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (generation != self->_interestGeneration || service != self->_ctrlService) return;
        if (messageType == kIOMessageServiceIsTerminated) {
            [self detachIORegistryInterest];
        } else if (messageType == kIOMessageServicePropertyChange) {
            if (isSessionOnConsole()) [self handleKernelModePropertyChange];
            else [self seedGestureActionSequence];
        }
    });
}

static void onHidDeviceMatched(void * _Nullable ctx, IOReturn res, void * _Nullable sender, IOHIDDeviceRef dev) {
    (void)sender;
    if (res == kIOReturnSuccess && isSessionOnConsole())
        [(__bridge OPDTouchBridge *)ctx attachControlDevice:dev];
}

static void onHidDeviceRemoved(void * _Nullable ctx, IOReturn res, void * _Nullable sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (self && self->_ctrlDev == dev) {
        [self detachIORegistryInterest];
        [self detachControlDevice];
    }
}

static BOOL isSelfVirtualKeyboard(IOHIDDeviceRef dev) {
    if (!dev) return YES;
    CFTypeRef vidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey));
    CFTypeRef pidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey));
    int vid = 0, pid = 0;
    if (vidRef && CFGetTypeID(vidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vidRef, kCFNumberIntType, &vid);
    if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    if (vid == 0x0627 && pid == 0x0001) return YES;
    // Exclude OPPO Pencil 3 BLE HOGP descriptor (F21 double-tap button, not a typing keyboard).
    if (vid == 0x00d2 && pid == 0x0580) return YES;
    // Exclude Lenovo TB710FU built-in Keys (power/volume, 0x17ef:0x0002) and Stylus (0x17ef:0x0007).
    if (vid == 0x17ef && (pid == 0x0002 || pid == 0x0007)) return YES;
    // TB710FU Keyboard (0x17ef:0x0004) is always registered in IORegistry even when Pogo keyboard is detached.
    // The software keyboard is also a Generic Desktop keyboard. Do not
    // suppress auto-popup just because the kernel registered the injection sink.
    if (vid == 0x17ef && (pid == 0x0004 || pid == 0x0008)) return YES;
    CFTypeRef prodRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (prodRef && CFGetTypeID(prodRef) == CFStringGetTypeID()) {
        if (CFStringCompare((CFStringRef)prodRef, CFSTR("OPD2515 Virtual Keyboard"), 0) == kCFCompareEqualTo ||
            CFStringCompare((CFStringRef)prodRef, CFSTR("TB710FU On-Screen Keyboard"), 0) == kCFCompareEqualTo ||
            CFStringCompare((CFStringRef)prodRef, CFSTR("TB710FU Keys"), 0) == kCFCompareEqualTo ||
            CFStringCompare((CFStringRef)prodRef, CFSTR("TB710FU Stylus"), 0) == kCFCompareEqualTo) {
            return YES;
        }
        CFRange penRange = CFStringFind((CFStringRef)prodRef, CFSTR("OPPO Pencil"), kCFCompareCaseInsensitive);
        if (penRange.location != kCFNotFound) {
            return YES;
        }
    }
    return NO;
}

static void onExtKbdMatched(void * _Nullable ctx, IOReturn res, void * _Nullable sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self || isSelfVirtualKeyboard(dev)) return;
    [self handleExternalKeyboardDevice:dev added:YES];
}

static void onExtKbdRemoved(void * _Nullable ctx, IOReturn res, void * _Nullable sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self) return;
    [self handleExternalKeyboardDevice:dev added:NO];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _mode = opd2515_touch::kModeTouch;
        _modeSeq = 0;
        _imuOrient = -1;
        _manualTurn = -1;
        _imuOrientSeq = 0;
        _displayRotDeg = 0;
        _displayScaleMilli = 0u;
        _displaySyncQueue = dispatch_queue_create("org.unixnu.opdtouch.displaysync", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _hidIoQueue = dispatch_queue_create("org.unixnu.opdtouch.hidio", hiAttr);
        _rotationAnimation = YES;
        _rotationInFlight = NO;
        _pendingManualRotation = -1;
        _cfg = opd2515_touch::defaultGestureConfig();
        _savedPrefCfg = _cfg;
        _savedPrefAnimation = _rotationAnimation;
        _extKbdSet = [NSMutableSet set];
    }
    return self;
}

- (void)start {
    if (_bridgeRunning) return;
    _bridgeRunning = YES;
    _keyboardAsleep = !isSessionOnConsole();
    _awaitingConsoleWake = _keyboardAsleep;
    [self loadMacOSTrackpadPreferencesIntoCfg];
    CGDirectDisplayID panel = OPDPanelDisplayID();
    _displayRotDeg = readCurrentDisplayRotationDeg(panel);
    _cfg.displayRotation = (uint8_t)((_displayRotDeg / 90) & 3);
    [self reconnectIOKitIfNeeded];
    [self setupExternalKeyboardMonitor];
    [self setupDistributedNotifications];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChanged:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];
    [[[NSWorkspace sharedWorkspace] notificationCenter] addObserver:self
                                                           selector:@selector(onSessionDidBecomeActive:)
                                                               name:NSWorkspaceSessionDidBecomeActiveNotification
                                                             object:nil];
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace addObserver:self selector:@selector(onDirectTouchSleep:)
                      name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [workspace addObserver:self selector:@selector(onDirectTouchSleep:)
                      name:NSWorkspaceWillSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(onDirectTouchSleep:)
                      name:NSWorkspaceScreensDidSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(onDirectTouchWake:)
                      name:NSWorkspaceDidWakeNotification object:nil];
    [workspace addObserver:self selector:@selector(onDirectTouchWake:)
                      name:NSWorkspaceScreensDidWakeNotification object:nil];
    if (!_ctrlDev) [self pullFromKernelNotify:NO];
    [self writeSharedModeState];
    [self writeSharedRotationState];
    [self reconcileDisplayStateFromUnlockDaemon];
    _displayScaleMilli = readCurrentEffectiveScaleMilli(panel);
    [self notifyStateChanged];

    [self reconcileDeviceTimers];
}

// A dark panel needs no orientation or preference callbacks. If a wake
// arrived before the console changed, keep only the existing slow poll
// until it can resume desktop input. A later sleep cancels that retry.
- (void)reconcileDeviceTimers {
    [self updateOrientationTimer];
    if (!_bridgeRunning || (_keyboardAsleep && !_awaitingConsoleWake)) {
        [_pollTimer invalidate];
        _pollTimer = nil;
        return;
    }
    if (_pollTimer) return;
    __weak __typeof__(self) weakSelf = self;
    _pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        [s pollKernelModeAndPrefsLight];
    }];
}

- (void)stop {
    if (!_bridgeRunning) return;
    _bridgeRunning = NO;
    [self cancelPendingRotation];
    if (_ctrlDev) {
        [self clearAllKeys];
        [self clearDirectTouchRect];
    }
    [_orientationTimer invalidate];
    _orientationTimer = nil;
    [_pollTimer invalidate];
    _pollTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    [self detachIORegistryInterest];
    [self detachControlDevice];
    // Let the final key-up and empty touch rectangle reach the device before
    // closing its manager. Ordinary keystrokes never wait on this queue.
    dispatch_sync(_hidIoQueue, ^{});
    _hidClosing = NO;
    _rematchAfterClose = NO;
    closeHIDManager(_extKbdMgr, kCFRunLoopDefaultMode);
    [_extKbdSet removeAllObjects];
    closeHIDManager(_touchMgr, kCFRunLoopCommonModes);
    closeHIDManager(_hidMgr, kCFRunLoopCommonModes);
    _tapContact = {};
}

- (void)refreshNow {
    // Opening the menu can beat the distributed notification and poll.
    // Importing consumes the delta. Publish it before a later refresh sees
    // the same values. A newly matched device gets it during attachment.
    const BOOL changed = [self loadMacOSTrackpadPreferencesIntoCfg];
    if (changed && _hidConnected) [self pushConfigToKernelWithMode:0];
    [self reconnectIOKitIfNeeded];
    [self pullFromKernelNotify:NO];
    [self notifyStateChanged];
}

// -----------------------------------------------------------------------------
// Property accessors
// -----------------------------------------------------------------------------
- (uint32_t)mode                { return _mode; }
- (uint32_t)modeSeq             { return _modeSeq; }
- (BOOL)hidConnected            { return _hidConnected; }
- (BOOL)keyboardInputAvailable  { return _hidConnected && !_keyboardAsleep; }
- (BOOL)hasExternalHardwareKeyboard { return _hasExternalHardwareKeyboard; }
- (double)trackingScale         { return opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg)); }
- (double)gainMultiplier        { return (double)opd2515_touch::encodeGainQ4(_cfg) / 16.0; }
- (double)scrollScale           { return opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx); }
- (int32_t)scrollStepPx         { return _cfg.scrollStepPx; }
- (BOOL)naturalScroll           { return _cfg.naturalScroll; }
- (BOOL)tapToClick              { return _cfg.enableTapToClick; }
- (BOOL)twoFingerRightClick     { return _cfg.enableTwoFingerRightClick; }
- (BOOL)tapDrag                 { return _cfg.enableTapDrag; }
- (BOOL)inertiaScroll           { return _cfg.enableInertiaScroll; }
- (BOOL)threeFingerVert         { return _cfg.enableThreeFingerVert; }
- (BOOL)threeFingerHoriz        { return _cfg.enableThreeFingerHoriz; }
- (BOOL)fourFingerToggle          { return _cfg.enableFourFingerToggle; }
- (BOOL)edgeFilter                { return _cfg.enableEdgeFilter; }
- (BOOL)threeFingerDrag           { return _cfg.enableThreeFingerDrag; }
- (BOOL)threeFingerLookup         { return _cfg.enableThreeFingerLookup; }
- (BOOL)twoFingerPinch            { return _cfg.enableTwoFingerPinch; }
- (BOOL)dragLock                  { return _cfg.enableDragLock; }
- (uint8_t)cornerSecondaryClick   { return _cfg.cornerSecondaryClick; }
- (BOOL)swipeNav                  { return _cfg.enableSwipeNav; }
- (BOOL)fourFingerVert            { return _cfg.enableFourFingerVert; }
- (BOOL)fourFingerHoriz           { return _cfg.enableFourFingerHoriz; }
- (BOOL)rightEdgeNotif            { return _cfg.enableRightEdgeNotif; }
- (BOOL)showDesktopPinch          { return _cfg.enableShowDesktopPinch; }
- (BOOL)smartZoom                 { return _cfg.enableSmartZoom; }
- (BOOL)fourFingerSingleTapToggle { return _cfg.fourFingerSingleTapToggle; }
- (int32_t)displayRotationDeg     { return _displayRotDeg; }
- (BOOL)autoRotateEnable          { return _cfg.autoRotateEnable; }
- (BOOL)rotationLocked            { return _cfg.rotationLocked; }
- (BOOL)dynamicVolumeKeys         { return _cfg.dynamicVolumeKeys; }
- (BOOL)rotationAnimation         { return _rotationAnimation; }
- (int32_t)imuOrient              { return _imuOrient; }
- (uint32_t)imuOrientSeq          { return _imuOrientSeq; }

- (void)notifyStateChanged {
    if (self.onStateChanged) self.onStateChanged();
}

- (void)notifyModeSwitched:(uint32_t)m {
    // syncControlWidgetState reloads controls after publishing the new JSON.
    if (self.onModeSwitched) self.onModeSwitched(m);
}

// -----------------------------------------------------------------------------
// Mutators (UI -> Kernel HID + macOS Trackpad Settings defaults)
// -----------------------------------------------------------------------------
- (void)setTouchMode:(uint32_t)newMode {
    if (newMode < 1u || newMode > 4u) return;
    [self pushConfigToKernelWithMode:newMode];
}

- (void)toggleTouchTrackpadMode {
    uint32_t nxt = (_mode == opd2515_touch::kModeTrackpad)
                       ? opd2515_touch::kModeTouch
                       : opd2515_touch::kModeTrackpad;
    [self pushConfigToKernelWithMode:nxt];
}

- (void)commitConfigChange {
    _cfg.enableThreeFinger = (_cfg.enableThreeFingerVert || _cfg.enableThreeFingerHoriz);
    [self pushConfigToKernelWithMode:0];
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)setTrackingScaleValue:(double)scaling {
    _cfg.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    _cfg.gainDen = 16;
    [self commitConfigChange];
}

- (void)setScrollScaleValue:(double)scrolling {
    _cfg.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrolling);
    [self commitConfigChange];
}

- (void)setNaturalScrollValue:(BOOL)v        { _cfg.naturalScroll = v; [self commitConfigChange]; }
// Keep the selector for older panels. This surface has no mechanical click.
- (void)setTapToClickValue:(BOOL)v           { (void)v; _cfg.enableTapToClick = true; [self commitConfigChange]; }
- (void)setTwoFingerRightClickValue:(BOOL)v  { _cfg.enableTwoFingerRightClick = v; [self commitConfigChange]; }
- (void)setTapDragValue:(BOOL)v              { _cfg.enableTapDrag = v; [self commitConfigChange]; }
- (void)setInertiaScrollValue:(BOOL)v        { _cfg.enableInertiaScroll = v; [self commitConfigChange]; }
- (void)setThreeFingerVertValue:(BOOL)v      { _cfg.enableThreeFingerVert = v; [self commitConfigChange]; }
- (void)setThreeFingerHorizValue:(BOOL)v     { _cfg.enableThreeFingerHoriz = v; [self commitConfigChange]; }
- (void)setFourFingerToggleValue:(BOOL)v          { _cfg.enableFourFingerToggle = v; [self commitConfigChange]; }
- (void)setEdgeFilterValue:(BOOL)v                { _cfg.enableEdgeFilter = v; [self commitConfigChange]; }
- (void)setThreeFingerDragValue:(BOOL)v           { _cfg.enableThreeFingerDrag = v; [self commitConfigChange]; }
- (void)setThreeFingerLookupValue:(BOOL)v         { _cfg.enableThreeFingerLookup = v; [self commitConfigChange]; }
- (void)setTwoFingerPinchValue:(BOOL)v            { _cfg.enableTwoFingerPinch = v; [self commitConfigChange]; }
- (void)setDragLockValue:(BOOL)v                  { _cfg.enableDragLock = v; [self commitConfigChange]; }
- (void)setCornerSecondaryClickValue:(uint8_t)v   { _cfg.cornerSecondaryClick = (v <= 2u ? v : 0u); [self commitConfigChange]; }
- (void)setSwipeNavValue:(BOOL)v                  { _cfg.enableSwipeNav = v; [self commitConfigChange]; }
- (void)setFourFingerVertValue:(BOOL)v            { _cfg.enableFourFingerVert = v; [self commitConfigChange]; }
- (void)setFourFingerHorizValue:(BOOL)v           { _cfg.enableFourFingerHoriz = v; [self commitConfigChange]; }
- (void)setRightEdgeNotifValue:(BOOL)v            { _cfg.enableRightEdgeNotif = v; [self commitConfigChange]; }
- (void)setShowDesktopPinchValue:(BOOL)v          { _cfg.enableShowDesktopPinch = v; [self commitConfigChange]; }
- (void)setSmartZoomValue:(BOOL)v                 { _cfg.enableSmartZoom = v; [self commitConfigChange]; }
- (void)setFourFingerSingleTapToggleValue:(BOOL)v { _cfg.fourFingerSingleTapToggle = v; [self commitConfigChange]; }

- (void)resetDefaults {
    uint8_t keepRot = _cfg.displayRotation;
    _cfg = opd2515_touch::defaultGestureConfig();
    _cfg.displayRotation = keepRot;
    _rotationAnimation = YES;
    [self commitConfigChange];
}

- (void)cancelPendingRotation {
    // A delayed commit from before sleep must not release a newer turn.
    ++_rotationGeneration;
    _rotationInFlight = NO;
    _pendingManualRotation = -1;
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser {
    [self setDisplayRotationDeg:deg fromUser:fromUser animated:_rotationAnimation];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser animated:(BOOL)animated {
    if (!isSessionOnConsole()) return;
    int32_t norm = (int32_t)opd2515_kbd::normalizeRotationDeg((int)deg);
    if (_rotationInFlight) {
        // The most recent manual selection wins, including a return to the
        // original angle while the first curtain is still closing.
        if (fromUser) _pendingManualRotation = norm;
        return;
    }
    const CGDirectDisplayID panel = OPDPanelDisplayID();
    if (!panel) return;
    int32_t cur = readCurrentDisplayRotationDeg(panel);
    if (fromUser && _orientationTimer) _manualTurn = tbReadQuarterTurn();
    if (norm == cur && norm == _displayRotDeg) {
        _cfg.displayRotation = (uint8_t)((norm / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        return;
    }

    _rotationInFlight = YES;
    const uint64_t generation = ++_rotationGeneration;
    const TB710FURotationMode savedMode = tbRotationSnapshot(panel);
    if (self.onBeforeDisplayRotation) {
        self.onBeforeDisplayRotation(norm);
    }

    __weak __typeof__(self) weakSelf = self;
    __block BOOL committed = NO;
    void (^commit)(void) = ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !s->_rotationInFlight || generation != s->_rotationGeneration || committed) return;
        committed = YES;
        // Display topology may have changed during the transition.
        if (s->_keyboardAsleep || !isSessionOnConsole() || panel != OPDPanelDisplayID()) {
            [s cancelPendingRotation];
            return;
        }
        CGDirectDisplayID d = panel;
        CGError err = callSLSSetDisplayRotation(d, (uint32_t)norm);
        if (err == kCGErrorSuccess) {
            if (savedMode.width && savedMode.height) {
                (void)tbRestoreRotationMode(d, savedMode, 0);
            }
            s->_displayRotDeg = readCurrentDisplayRotationDeg(d);
            s->_displayScaleMilli = readCurrentEffectiveScaleMilli(d);
            s->_cfg.displayRotation = (uint8_t)((s->_displayRotDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s syncDisplayStateToUnlockDaemon];
            [s postOrientationDidChange];
            [s notifyStateChanged];
            if (s.onOrientationHUD) {
                s.onOrientationHUD(s->_displayRotDeg, s->_cfg.rotationLocked, NO);
            }
        }
    };
    void (^finish)(void) = ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !s->_rotationInFlight || generation != s->_rotationGeneration) return;
        const int32_t next = s->_pendingManualRotation;
        s->_pendingManualRotation = -1;
        s->_rotationInFlight = NO;
        if (next >= 0 && s->_bridgeRunning && !s->_keyboardAsleep &&
            panel == OPDPanelDisplayID() && isSessionOnConsole()) {
            [s setDisplayRotationDeg:next fromUser:YES];
        }
    };

    if (animated && self.onRotationWillChange) {
        self.onRotationWillChange(norm, commit, finish);
    } else {
        commit();
        finish();
    }
}

- (void)setAutoRotateEnableValue:(BOOL)v {
    _cfg.autoRotateEnable = v;
    [self updateOrientationTimer];
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (v && !_cfg.rotationLocked && _imuOrient >= 0 && _imuOrient <= 3 && tbReadQuarterTurn() == _imuOrient) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) {
            [self setDisplayRotationDeg:targetDeg fromUser:NO];
        }
    }
}

- (void)setRotationLockedValue:(BOOL)v {
    if (_cfg.rotationLocked == v) return;
    _cfg.rotationLocked = v;
    [self updateOrientationTimer];
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (self.onOrientationHUD) {
        self.onOrientationHUD(_displayRotDeg, v, YES);
    }
    if (!v && _cfg.autoRotateEnable && _imuOrient >= 0 && _imuOrient <= 3 && tbReadQuarterTurn() == _imuOrient) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) {
            [self setDisplayRotationDeg:targetDeg fromUser:NO];
        }
    }
}

- (void)toggleRotationLock {
    [self setRotationLockedValue:!_cfg.rotationLocked];
}

- (void)setDynamicVolumeKeysValue:(BOOL)v {
    _cfg.dynamicVolumeKeys = v;
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
}

- (void)setRotationAnimationValue:(BOOL)v {
    _rotationAnimation = v;
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)requestDirectTouchRectWithRetries:(unsigned)retries {
    if (!_bridgeRunning || !self.keyboardInputAvailable || !self.onDirectTouchRectRequested) return;
    // A retry always asks the panel again. A cached pre-sleep rectangle can
    // cover unrelated controls if the user hid or moved the keyboard.
    ++_rectRecoverySeq;
    _rectRetries = retries;
    self.onDirectTouchRectRequested();
    _rectRetries = 0;
}

- (void)onDirectTouchSleep:(NSNotification *)note {
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ [self onDirectTouchSleep:note]; });
        return;
    }
    if (!_bridgeRunning) return;
    // Even a duplicate sleep cancels a wake that arrived too early.
    _awaitingConsoleWake = NO;
    [self cancelPendingRotation];
    if (_keyboardAsleep) {
        [self reconcileDeviceTimers];
        return;
    }
    ++_rectRecoverySeq;
    if (_hidConnected) {
        [self clearAllKeys];
        [self clearDirectTouchRect];
    }
    _keyboardAsleep = YES;
    [self reconcileDeviceTimers];
    _tapContact = {};
    if (self.onTouchScreenCancel) self.onTouchScreenCancel();
    if (self.onKeyboardInputInterrupted) self.onKeyboardInputInterrupted();
}

- (void)onDirectTouchWake:(NSNotification *)note {
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ [self onDirectTouchWake:note]; });
        return;
    }
    if (!_bridgeRunning) return;
    // The unlock notification can precede the console dictionary update.
    // Reconcile on the existing poll, without adding a timer or treating
    // an ordinary screen-off session as an unlock.
    if (!isSessionOnConsole()) {
        _awaitingConsoleWake = _keyboardAsleep;
        [self reconcileDeviceTimers];
        return;
    }
    [self resumeDesktopInput];
}

- (void)resumeDesktopInput {
    const BOOL resume = _keyboardAsleep;
    _awaitingConsoleWake = NO;
    _keyboardAsleep = NO;
    [self reconcileDeviceTimers];
    if (resume) [self seedGestureActionSequence];
    // A control device can rematch during sleep. Reset once, in wire order,
    // before enabling the panel again. A second wake must not drop new keys.
    if (resume && _hidConnected) {
        [self clearAllKeys];
        [self clearDirectTouchRect];
    }
    if (_hidConnected) [self requestDirectTouchRectWithRetries:2];
    else [self reconnectIOKitIfNeeded]; // attach will request the rect after clearing both zones
}

- (void)onSessionDidBecomeActive:(NSNotification *)note {
    [self onDirectTouchWake:note];
    [self cancelPendingRotation];
    _stableSamples = 0;
    [self seedGestureActionSequence];
    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(160 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !s->_bridgeRunning || !isSessionOnConsole()) return;
        [s reconnectIOKitIfNeeded];
        CGDirectDisplayID panel = OPDPanelDisplayID();
        if (!panel) return;
        int32_t nowDeg = readCurrentDisplayRotationDeg(panel);
        if (nowDeg != s->_displayRotDeg) {
            s->_displayRotDeg = nowDeg;
            s->_cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s postOrientationDidChange];
            [s notifyStateChanged];
        }
        // Reconcile locked/fixed desktop orientation first, then live IMU without a blur curtain
        [s reconcileDisplayStateFromUnlockDaemon];
        s->_displayScaleMilli = readCurrentEffectiveScaleMilli(panel);
    });
}

- (void)onScreenParametersChanged:(NSNotification *)note {
    (void)note;
    if (!isSessionOnConsole()) return;
    CGDirectDisplayID panel = OPDPanelDisplayID();
    int32_t nowDeg = panel ? readCurrentDisplayRotationDeg(panel) : _displayRotDeg;
    uint32_t nowScale = readCurrentEffectiveScaleMilli(panel);
    BOOL changed = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (changed) {
        [self syncDisplayStateToUnlockDaemon];
    }
}

- (void)syncDisplayStateToUnlockDaemon {
    if (!isSessionOnConsole() || !_displaySyncQueue) return;
    ++_displayGeneration;
    CGDirectDisplayID panel = OPDPanelDisplayID();
    if (!panel) return;
    int32_t liveDeg = readCurrentDisplayRotationDeg(panel);
    uint32_t rotDeg = opd_unlock::normalizeDisplayRotationDeg((int)liveDeg);
    uint32_t scaleMilli = readCurrentEffectiveScaleMilli(panel);
    if (scaleMilli == 0u) scaleMilli = _displayScaleMilli;
    BOOL autoRot = _cfg.autoRotateEnable;
    BOOL locked  = _cfg.rotationLocked;
    BOOL dynVol  = _cfg.dynamicVolumeKeys;

    dispatch_async(_displaySyncQueue, ^{
        std::string req = "{\"cmd\":\"sync_display_state\",\"rotationDeg\":" + std::to_string(rotDeg) +
                          ",\"scaleMilli\":" + std::to_string(scaleMilli) +
                          ",\"autoRotateEnable\":" + (autoRot ? "true" : "false") +
                          ",\"rotationLocked\":" + (locked ? "true" : "false") +
                          ",\"dynamicVolumeKeys\":" + (dynVol ? "true" : "false") + "}";
        std::string resp;
        (void)unlockDaemonRpc(req, resp);
    });
}

- (void)reconcileDisplayStateFromUnlockDaemon {
    if (!isSessionOnConsole() || !_displaySyncQueue) return;
    const uint64_t generation = ++_displayGeneration;
    __weak OPDTouchBridge *weakSelf = self;
    dispatch_async(_displaySyncQueue, ^{
        std::string resp;
        bool present = false;
        opd_unlock::DisplayAlignState saved{};
        const bool valid = unlockDaemonRpc("{\"cmd\":\"get_display_state\"}", resp) &&
            opd_unlock::json_detail::findJsonBool(resp, "present", present) && present &&
            opd_unlock::parseDisplayStateJson(resp, saved);
        dispatch_async(dispatch_get_main_queue(), ^{
            OPDTouchBridge *s = weakSelf;
            if (!s || generation != s->_displayGeneration || !isSessionOnConsole()) return;
            if (valid) [s applySavedDisplay:saved];
            if (!s->_rotationInFlight) [s syncDisplayStateToUnlockDaemon];
        });
    });
}

- (void)applySavedDisplay:(opd_unlock::DisplayAlignState)saved {
    // Respect desktop's authoritative user defaults for lock/autoRotate while honoring saved rotationDeg
    saved.autoRotateEnable  = _cfg.autoRotateEnable ? true : false;
    saved.rotationLocked    = _cfg.rotationLocked ? true : false;
    saved.dynamicVolumeKeys = _cfg.dynamicVolumeKeys ? true : false;

    CGDirectDisplayID d = OPDPanelDisplayID();
    if (!d) return;
    int32_t curDeg = readCurrentDisplayRotationDeg(d);
    if (opd_unlock::shouldReconcileDesktopOnResume(saved, curDeg)) {
        [self setDisplayRotationDeg:(int32_t)saved.rotationDeg fromUser:NO animated:NO];
    }
    if (saved.scaleMilli >= 1000u) {
        uint32_t curScale = readCurrentEffectiveScaleMilli(d);
        int32_t diff = (int32_t)curScale - (int32_t)saved.scaleMilli;
        if (curScale > 0u && (diff > 25 || diff < -25)) {
            preserveHiDPIScale(d, (double)saved.scaleMilli / 1000.0);
        }
    }
}

- (void)postOrientationDidChange {
    NSString *degStr = [NSString stringWithFormat:@"%d", _displayRotDeg];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kNotifOrientDidChg
                      object:degStr
                    userInfo:@{ @"rotation": @(_displayRotDeg), @"locked": @(_cfg.rotationLocked) }
          deliverImmediately:YES];
}

- (void)writeSharedRotationState {
    NSString *txt = [NSString stringWithFormat:@"%d %d %d %d %d\n",
                     _displayRotDeg,
                     _cfg.autoRotateEnable ? 1 : 0,
                     _cfg.rotationLocked ? 1 : 0,
                     _cfg.dynamicVolumeKeys ? 1 : 0,
                     _imuOrient];
    [txt writeToFile:kRotStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj {
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:notificationName object:obj userInfo:nil deliverImmediately:YES];
}

static void onTouchScreenReport(void * _Nullable ctx, IOReturn result, void * _Nullable sender,
                                IOHIDReportType type, uint32_t reportID,
                                uint8_t * _Nullable report, CFIndex length) {
    (void)result; (void)sender; (void)type;
    if (!report || result != kIOReturnSuccess || type != kIOHIDReportTypeInput) return;
    if (reportID == 3u && length == 61) {
        uint8_t full[62] = {3};
        memcpy(full + 1, report, 61);
        [(__bridge OPDTouchBridge *)ctx handleRawTouchReport:full length:sizeof(full)];
        return;
    }
    if (!((reportID == 3u && length == 62) ||
          (reportID == 1u && length == (CFIndex)opd2515_touch::kTouchReportLen)) ||
        report[0] != reportID) return;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self handleRawTouchReport:report length:(size_t)length];
}

// -----------------------------------------------------------------------------
// IOKit HID Feature Report (0x27c6:0x9969 Vendor 0xFF00) & Interest Notification
// -----------------------------------------------------------------------------
- (void)handleRawTouchReport:(const uint8_t *)report length:(size_t)length {
    if (_keyboardAsleep) return;
    uint8_t firstID = 0;
    uint32_t mask = 0u;
    int32_t firstX = 0, firstY = 0;
    BOOL haveFirst = NO, cancelled = NO;
    BOOL isTb710fu = (report[0] == 3u && length >= 62u);
    if (isTb710fu) {
        // TB710FU Touchscreen (0x17ef:0x0001): Report ID 3, 10 slots x 6 bytes [flags, id, x_lo, x_hi, y_lo, y_hi], 0..32767.
        for (uint32_t i = 0u; i < 10u; ++i) {
            const uint8_t *slot = report + 1u + i * 6u;
            // NT36532 IDs are 1..10. A zero ID is padding. A real ID
            // with both Tip and TouchValid clear means cancellation, not up.
            if (slot[1] != 0 && (slot[0] & 0x03u) == 0) cancelled = YES;
            if ((slot[0] & 0x01u) != 0u) {
                mask |= (1u << i);
                if (!haveFirst) {
                    firstID = slot[1];
                    firstX = (int32_t)((uint16_t)slot[2] | ((uint16_t)slot[3] << 8));
                    firstY = (int32_t)((uint16_t)slot[4] | ((uint16_t)slot[5] << 8));
                    haveFirst = YES;
                }
            }
        }
    } else {
        for (uint32_t i = 0u; i < opd2515_touch::kMaxContacts; ++i) {
            const uint8_t *slot = report + 1u + i * opd2515_touch::kTouchSlotBytes;
            const uint8_t flags = slot[0];
            if ((flags & opd2515_touch::kFlagTip) != 0u) {
                mask |= (1u << i);
                if (!haveFirst) {
                    firstID = slot[1];
                    firstX = (int32_t)((uint16_t)slot[2] | ((uint16_t)slot[3] << 8));
                    firstY = (int32_t)((uint16_t)slot[4] | ((uint16_t)slot[5] << 8));
                    haveFirst = YES;
                }
            }
        }
    }
    using Edge = TBTapContact::Edge;
    const auto edge = _tapContact.update(mask, firstID, cancelled);
    if (edge == Edge::cancel) {
        if (self.onTouchScreenCancel) self.onTouchScreenCancel();
    } else if (edge == Edge::down) {
        tbLogicalTouchPoint(firstX, firstY, isTb710fu, _cfg.displayRotation,
                            _lastTouchNormX, _lastTouchNormY);
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(YES, _lastTouchNormX, _lastTouchNormY);
    } else if (edge == Edge::up) {
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(NO, _lastTouchNormX, _lastTouchNormY);
    }
}

- (void)setupIOKitBridge {
    if (!_touchMgr && (_touchMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone))) {
        NSArray *tMatches = @[
            @{ @(kIOHIDVendorIDKey): @(0x17ef), @(kIOHIDProductIDKey): @(0x0001) },
            @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9966) },
        ];
        IOHIDManagerSetDeviceMatchingMultiple(_touchMgr, (__bridge CFArrayRef)tMatches);
        IOHIDManagerRegisterInputReportCallback(_touchMgr, onTouchScreenReport, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_touchMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        if (IOHIDManagerOpen(_touchMgr, kIOHIDOptionsTypeNone) != kIOReturnSuccess)
            closeHIDManager(_touchMgr, kCFRunLoopCommonModes);
    }
    if (!_hidMgr && (_hidMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone))) {
        NSDictionary *match = @{
            @(kIOHIDVendorIDKey):  @(0x27c6),
            @(kIOHIDProductIDKey): @(0x9969),
        };
        IOHIDManagerSetDeviceMatching(_hidMgr, (__bridge CFDictionaryRef)match);
        IOHIDManagerRegisterDeviceMatchingCallback(_hidMgr, onHidDeviceMatched, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_hidMgr, onHidDeviceRemoved, (__bridge void *)self);
        // Match the touchscreen's run-loop modes so a menu or drag cannot
        // deliver its first touch while control-device matching is stalled.
        IOHIDManagerScheduleWithRunLoop(_hidMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        if (IOHIDManagerOpen(_hidMgr, kIOHIDOptionsTypeNone) != kIOReturnSuccess) {
            [self detachControlDevice];
            closeHIDManager(_hidMgr, kCFRunLoopCommonModes);
        }
    }
}

- (void)attachControlDevice:(IOHIDDeviceRef)dev {
    if (!_bridgeRunning || !dev || _ctrlDev) return;
    if (_hidClosing) {
        _rematchAfterClose = YES;
        return;
    }
    // Exclusive access belongs to another client. Leave the slot empty so
    // the next timer tick can try again without waiting for a hotplug.
    if (IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone) != kIOReturnSuccess) return;
    CFRetain(dev);
    _ctrlDev = dev;
    ++_hidGeneration;
    [self pullFromKernelNotify:NO];
    if (!_ctrlDev || ![self pushConfigToKernelWithMode:0]) return;
    _hidConnected = YES;
    _keyboardError = kIOReturnSuccess;
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [self requestDirectTouchRectWithRetries:2];
    [self notifyStateChanged];
}

- (void)detachControlDevice {
    IOHIDDeviceRef dev = _ctrlDev;
    if (!dev) return;
    const uint64_t generation = ++_hidGeneration;
    const BOOL wasConnected = _hidConnected;
    _ctrlDev = NULL;
    _hidConnected = NO;
    _hidClosing = YES;
    if (wasConnected && self.onKeyboardInputInterrupted) self.onKeyboardInputInterrupted();
    // This close is ordered after writes to the old device. A matching
    // callback for the same IOHIDDevice must not reopen it until then.
    dispatch_async(_hidIoQueue, ^{
        self->_lastQueuedError = kIOReturnSuccess;
        IOHIDDeviceClose(dev, kIOHIDOptionsTypeNone);
        CFRelease(dev);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != self->_hidGeneration) return;
            self->_hidClosing = NO;
            // A match can race the serial close. Re-enumerate only when a
            // match/wake was deferred, never in a loop on a failing Report 6.
            if (self->_rematchAfterClose) {
                self->_rematchAfterClose = NO;
                if (self->_bridgeRunning && isSessionOnConsole()) [self reconnectIOKitIfNeeded];
            }
        });
    });
    if (wasConnected && _bridgeRunning) [self notifyStateChanged];
}

- (void)detachIORegistryInterest {
    ++_interestGeneration;
    const BOOL hadWatcher = _interestNotif != 0;
    if (_interestNotif) { IOObjectRelease(_interestNotif); _interestNotif = 0; }
    if (_notifyPort) {
        CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(_notifyPort);
        if (source) CFRunLoopRemoveSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        IONotificationPortDestroy(_notifyPort);
        _notifyPort = NULL;
    }
    if (_ctrlService) { IOObjectRelease(_ctrlService); _ctrlService = 0; }
    if (hadWatcher && _bridgeRunning) [self notifyStateChanged];
}

- (void)seedGestureActionSequence {
    // Do not replay gestures that predate this service or console session.
    if (!_ctrlService) return;
    CFTypeRef seq = IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
    if (seq && CFGetTypeID(seq) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)seq, kCFNumberSInt32Type, &_lastActionSeq);
    if (seq) CFRelease(seq);
}

- (void)attachIORegistryInterest {
    if (_interestNotif) return;
    const char *classes[2] = { "Tb710fuHidDevice", "Opd2515TouchHid" };
    for (int ci = 0; ci < 2 && !_ctrlService; ++ci) {
        CFMutableDictionaryRef matching = IOServiceMatching(classes[ci]);
        if (!matching) continue;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) continue;
        io_service_t svc = 0;
        while ((svc = IOIteratorNext(iter)) != 0) {
            CFNumberRef pid = (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("ProductID"), kCFAllocatorDefault, 0);
            int pidVal = 0;
            if (pid && CFGetTypeID(pid) == CFNumberGetTypeID()) {
                CFNumberGetValue(pid, kCFNumberIntType, &pidVal);
            }
            if (pid) CFRelease(pid);
            if (pidVal == 0x9969) {
                _ctrlService = svc;
                _lastActionSeq = 0;
                [self seedGestureActionSequence];
                break;
            }
            IOObjectRelease(svc);
        }
        IOObjectRelease(iter);
    }

    if (!_ctrlService) return;
    // Retain the matched service for poll fallback even if the notification
    // port cannot be created yet. Seed the gesture sequence only on a new match.
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return;
    CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(port);
    io_object_t token = 0;
    if (!source || IOServiceAddInterestNotification(port, _ctrlService, kIOGeneralInterest,
            onServiceInterest, (__bridge void *)self, &token) != KERN_SUCCESS || !token) {
        if (token) IOObjectRelease(token);
        IONotificationPortDestroy(port);
        return;
    }
    _notifyPort = port;
    _interestNotif = token;
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    if (_bridgeRunning) [self notifyStateChanged];
}

- (void)reconnectIOKitIfNeeded {
    if (!_bridgeRunning) return;
    if (_hidClosing) {
        _rematchAfterClose = YES;
        return;
    }
    if (!_touchMgr || !_hidMgr) [self setupIOKitBridge];
    // The control HID, its registry service and interest token can all
    // arrive separately. A healthy Report 6 does not imply a working watcher.
    if (!_interestNotif) [self attachIORegistryInterest];
    if (!_hidMgr || _ctrlDev || _hidClosing) return;
    CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
    if (!devs) return;
    const CFIndex count = CFSetGetCount(devs);
    if (count > 0) {
        std::vector<IOHIDDeviceRef> devices((size_t)count);
        CFSetGetValues(devs, (const void **)devices.data());
        for (IOHIDDeviceRef device : devices) {
            [self attachControlDevice:device];
            if (_ctrlDev || _hidClosing) break;
        }
    }
    CFRelease(devs);
}

- (BOOL)readKernelModeFromIORegistry:(uint32_t * _Nullable)outMode seq:(uint32_t * _Nullable)outSeq {
    if (!_ctrlService) return NO;
    CFNumberRef mRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchMode"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchModeSeq"), kCFAllocatorDefault, 0);
    if (!mRef && !sRef) [self detachIORegistryInterest];
    BOOL ok = NO;
    if (mRef && CFGetTypeID(mRef) == CFNumberGetTypeID()) {
        uint32_t m = 0, s = 0;
        CFNumberGetValue(mRef, kCFNumberSInt32Type, &m);
        if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(sRef, kCFNumberSInt32Type, &s);
        }
        if (outMode) *outMode = m;
        if (outSeq)  *outSeq = s;
        ok = (m >= 1 && m <= 4);
    }
    if (mRef) CFRelease(mRef);
    if (sRef) CFRelease(sRef);
    return ok;
}

- (void)checkKernelGestureAction {
    if (_keyboardAsleep || !_ctrlService) return;
    CFNumberRef aRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureAction"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
    if (aRef && sRef && CFGetTypeID(aRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        uint32_t act = 0, seq = 0;
        CFNumberGetValue(aRef, kCFNumberSInt32Type, &act);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        if (seq != 0u && seq != _lastActionSeq) {
            _lastActionSeq = seq;
            if (act == opd2515_touch::kGestKeyNotifCenter) {
                toggleNotificationCenter();
            } else if (act == opd2515_touch::kGestKeyShowDesktop) {
                sendCoreDockNotification(CFSTR("com.apple.showdesktop.awake"));
            } else if (act == opd2515_touch::kGestKeyLaunchpad) {
                sendCoreDockNotification(CFSTR("com.apple.launchpad.toggle"));
            } else if (act == opd2515_touch::kGestKeyToggleKeyboard) {
                if (self.onToggleKeyboardRequested) self.onToggleKeyboardRequested();
            } else if (act == opd2515_touch::kGestKeyControlCenter) {
                if (self.onTogglePanelRequested) self.onTogglePanelRequested();
            } else if (act == opd2515_touch::kGestKeyLockScreen) {
                if (self.onLockScreenRequested) self.onLockScreenRequested();
            }
        }
    }
    if (aRef) CFRelease(aRef);
    if (sRef) CFRelease(sRef);
}

- (void)updateOrientationTimer {
    const bool enabled = geteuid() >= 500 && _cfg.autoRotateEnable && !_cfg.rotationLocked;
    if (!_bridgeRunning || _keyboardAsleep || !enabled) {
        [_orientationTimer invalidate];
        _orientationTimer = nil;
        if (!enabled) _manualTurn = -1;
        _stableSamples = 0;
        return;
    }
    if (_orientationTimer) return;
    __weak __typeof__(self) weakSelf = self;
    _orientationTimer = [NSTimer scheduledTimerWithTimeInterval:0.3 repeats:YES block:^(NSTimer *t) {
        (void)t;
        [weakSelf checkKernelOrientProperty];
    }];
    _orientationTimer.tolerance = 0.04;
}

- (void)checkKernelOrientProperty {
    [self checkKernelOrientPropertyAnimated:_rotationAnimation];
}

- (void)checkKernelOrientPropertyAnimated:(BOOL)animated {
    if (_keyboardAsleep || geteuid() < 500 || !isSessionOnConsole() || _rotationInFlight) {
        _stableSamples = 0;
        return;
    }
    const int turn = tbReadQuarterTurn();
    if (_candidateTurn != turn) { _candidateTurn = turn; _stableSamples = 0; }
    if (_stableSamples < 3) ++_stableSamples;
    if (_stableSamples < 3) return;
    if (turn >= 0 && turn != _manualTurn) _manualTurn = -1;
    if (_imuOrient != turn) {
        _imuOrient = turn;
        ++_imuOrientSeq;
        _cfg.imuValid = turn >= 0;
        _cfg.imuOrient = turn >= 0 ? (uint8_t)turn : 0;
        [self writeSharedRotationState];
        [self notifyStateChanged];
    }
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    if (turn >= 0 && turn != _manualTurn && _cfg.autoRotateEnable && !_cfg.rotationLocked &&
        turn * 90 != _displayRotDeg && now - _lastRotation >= 2.0) {
        _lastRotation = now;
        [self setDisplayRotationDeg:turn * 90 fromUser:NO animated:animated];
    }
}

- (void)handleKernelModePropertyChange {
    [self checkKernelGestureAction];
    [self syncPublishedMode];
}

- (void)acceptMode:(uint32_t)mode seq:(uint32_t)seq notify:(BOOL)notify {
    const BOOL switched = mode != _mode;
    const BOOL changed = switched || seq != _modeSeq;
    _mode = mode;
    _modeSeq = seq;
    if (switched || !notify) [self writeSharedModeState];
    if (notify && changed) [self notifyStateChanged];
    if (notify && switched) [self notifyModeSwitched:mode];
}

- (void)syncPublishedMode {
    uint32_t m = _mode, s = _modeSeq;
    const BOOL published = [self readKernelModeFromIORegistry:&m seq:&s];
    if (published && m == _mode && s == _modeSeq) return;
    // The IORegistry worker publishes asynchronously. Report 6 already
    // contains the latest request, even during two back-to-back switches.
    if (_ctrlDev) [self pullFromKernelNotify:YES];
    else if (published) [self acceptMode:m seq:s notify:YES];
}

- (BOOL)pullFromKernelNotify:(BOOL)shouldNotify {
    if (_ctrlDev) {
        uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {0};
        CFIndex len = sizeof(buf);
        IOReturn rc = IOHIDDeviceGetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                           opd2515_touch::kTouchCtrlReportId, buf, &len);
        if (rc == kIOReturnSuccess) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
            if (len >= (CFIndex)sizeof(pkt)) {
                memcpy(pkt, buf, sizeof(pkt));
            } else if (len == (CFIndex)(sizeof(pkt) - 1)) {
                pkt[0] = opd2515_touch::kTouchCtrlReportId;
                memcpy(pkt + 1, buf, sizeof(pkt) - 1);
            }
            opd2515_touch::TouchControlDecoded dec = {};
            if (opd2515_touch::decodeTouchControlReport(pkt, _cfg, dec)) {
                [self acceptMode:dec.mode seq:dec.modeSeq notify:shouldNotify];
                return YES;
            }
        }
        // A mode property is a read-only fallback. It must not turn a broken
        // Feature Report path into a successful connection.
        [self detachControlDevice];
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        [self acceptMode:m seq:s notify:shouldNotify];
        return YES;
    }
    return NO;
}

- (BOOL)pushConfigToKernelWithMode:(uint32_t)newMode {
    if (!_ctrlDev) return NO;
    uint8_t mask = opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation;
    uint32_t targetMode = _mode;
    if (newMode >= 1u && newMode <= 4u) {
        mask |= opd2515_touch::kCtrlApplyMode;
        targetMode = newMode;
    }
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
    opd2515_touch::encodeTouchControlReport(targetMode, _modeSeq, _cfg, mask, pkt);
    IOReturn rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                       opd2515_touch::kTouchCtrlReportId, pkt, sizeof(pkt));
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                  opd2515_touch::kTouchCtrlReportId, pkt + 1, sizeof(pkt) - 1);
    }
    if (rc != kIOReturnSuccess) {
        [self detachControlDevice];
        return NO;
    }
    if (mask & opd2515_touch::kCtrlApplyMode)
        return [self pullFromKernelNotify:YES] && _mode == newMode;
    return YES;
}

// -----------------------------------------------------------------------------
// Virtual Keyboard Feature Report ID 7. The public BOOL reflects queue
// acceptance. A write failure is reported asynchronously on the main thread.
// -----------------------------------------------------------------------------
- (BOOL)sendKbdInjectPacket:(const uint8_t * _Nonnull)pkt {
    IOHIDDeviceRef dev = _ctrlDev;
    if (!dev || !self.keyboardInputAvailable) return NO;
    const uint64_t generation = _hidGeneration;
    const uint64_t recovery = _rectRecoverySeq;
    const unsigned retries = (pkt[1] & 0x0fu) == opd2515_kbd::kKbdOpSetDirectRect ? _rectRetries : 0;
    NSData *payload = [NSData dataWithBytes:pkt length:opd2515_kbd::kKbdInjectReportLen];
    // detachControlDevice closes and releases dev on this same serial queue.
    dispatch_async(_hidIoQueue, ^{
        const uint8_t *bytes = (const uint8_t *)payload.bytes;
        IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                           opd2515_kbd::kKbdInjectReportId,
                                           bytes, opd2515_kbd::kKbdInjectReportLen);
        if (rc != kIOReturnSuccess) {
            rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                      opd2515_kbd::kKbdInjectReportId,
                                      bytes + 1, opd2515_kbd::kKbdInjectReportLen - 1);
        }
        // A workspace wake can precede the input worker's resume. Retry
        // geometry only, never a key. The first retry supersedes its sibling
        // if both halves of a split keyboard were rejected.
        if (retries && rc == kIOReturnNotReady) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                if (generation != self->_hidGeneration || recovery != self->_rectRecoverySeq ||
                    !self->_bridgeRunning || !isSessionOnConsole()) return;
                [self requestDirectTouchRectWithRetries:retries - 1];
            });
        }
        if (self->_lastQueuedError == rc) return;
        self->_lastQueuedError = rc;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != self->_hidGeneration || !self->_bridgeRunning) return;
            self->_keyboardError = rc;
            // Queue pressure and screen-off are temporary. Neither is a
            // reason to tear down a functioning touch controller.
            if (rc == kIOReturnNotOpen || rc == kIOReturnNoDevice || rc == kIOReturnOffline ||
                rc == kIOReturnNotAttached || rc == kIOReturnExclusiveAccess ||
                rc == kIOReturnNotResponding || rc == kIOReturnTimeout) {
                [self detachControlDevice];
            } else {
                [self notifyStateChanged];
            }
        });
    });
    return YES;
}

- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetKeyState(mods, keys, count, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)sendConsumerTap:(uint16_t)usage {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdConsumerTap(usage, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)clearAllKeys {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdClearAll(pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::KbdDirectRect r = { x0, y0, x1, y1 };
    opd2515_kbd::encodeKbdSetDirectRect(r, flags, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self clearDirectTouchRect];
    }
    // Convert AppKit bottom-left origin coordinates to Quartz/GT9966 top-down normalized [0..1]
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;

    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90);
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:opd2515_kbd::kKbdRectFlagSecondary];
    }
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;
    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90) | opd2515_kbd::kKbdRectFlagSecondary;
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)clearDirectTouchRect {
    return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:0];
}

// -----------------------------------------------------------------------------
// External Physical Keyboard Monitor (excludes self 0x0627:0x0001, zero polling)
// -----------------------------------------------------------------------------
- (void)setupExternalKeyboardMonitor {
    _extKbdMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_extKbdMgr) return;
    NSDictionary *match = @{
        @(kIOHIDDeviceUsagePageKey): @(0x01), // Generic Desktop
        @(kIOHIDDeviceUsageKey):     @(0x06), // Keyboard
    };
    IOHIDManagerSetDeviceMatching(_extKbdMgr, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(_extKbdMgr, onExtKbdMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_extKbdMgr, onExtKbdRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDManagerOpen(_extKbdMgr, kIOHIDOptionsTypeNone);

    CFSetRef devs = IOHIDManagerCopyDevices(_extKbdMgr);
    if (devs) {
        CFIndex cnt = CFSetGetCount(devs);
        if (cnt > 0) {
            std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
            CFSetGetValues(devs, (const void **)arr.data());
            for (IOHIDDeviceRef d : arr) {
                if (d && !isSelfVirtualKeyboard(d)) {
                    [_extKbdSet addObject:[NSValue valueWithPointer:d]];
                }
            }
        }
        CFRelease(devs);
    }
    [self refreshHardwareKeyboard];
}

- (void)handleExternalKeyboardDevice:(IOHIDDeviceRef)dev added:(BOOL)added {
    NSValue *key = [NSValue valueWithPointer:dev];
    if (added) [_extKbdSet addObject:key];
    else       [_extKbdSet removeObject:key];
    [self refreshHardwareKeyboard];
}

- (void)refreshHardwareKeyboard {
    int attached = 0, enabled = 0;
    size_t n = sizeof(attached);
    BOOL pogo = !sysctlbyname("kern.tb710fu_pogo_attached", &attached, &n, nullptr, 0) && attached == 1;
    n = sizeof(enabled);
    pogo = pogo && !sysctlbyname("kern.tb710fu_pogo", &enabled, &n, nullptr, 0) && enabled == 1;
    BOOL nowHas = pogo || _extKbdSet.count > 0;
    if (nowHas != _hasExternalHardwareKeyboard) {
        _hasExternalHardwareKeyboard = nowHas;
        if (self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(nowHas);
        [self notifyStateChanged];
    }
}

// -----------------------------------------------------------------------------
// Bidirectional Sync with macOS System Settings -> Trackpad Preferences
// -----------------------------------------------------------------------------
// Restrict the poll to the keys the gesture bridge understands. A null
// batch can occur when a preferences service is unavailable. Keep the
// original per-key read in that case. Do not retry keys absent from a
// successful snapshot: a missing key intentionally selects a default.
static NSDictionary *copyPreferenceValues(CFStringRef domain, NSArray<NSString *> *keys) {
    CFDictionaryRef values = CFPreferencesCopyMultiple((__bridge CFArrayRef)keys, domain,
        kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (values) return CFBridgingRelease(values);
    NSMutableDictionary *fallback = [NSMutableDictionary dictionaryWithCapacity:keys.count];
    for (NSString *key in keys) {
        id value = CFBridgingRelease(CFPreferencesCopyValue((__bridge CFStringRef)key, domain,
            kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
        if (value) fallback[key] = value;
    }
    return fallback;
}

static BOOL readCFBoolPref(CFPropertyListRef v, BOOL fallback) {
    if (!v) return fallback;
    BOOL res = fallback;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
    else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &iv)) res = (iv != 0);
    }
    return res;
}

static int readCFIntPref(CFPropertyListRef v, int fallback) {
    if (!v) return fallback;
    int res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &res);
    else if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
    return res;
}

static double readCFDoublePref(CFPropertyListRef v, double fallback) {
    if (!v) return fallback;
    double res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &res);
    return res;
}

// A deliberate write must read the current four/five-finger layout.
static int readCurrentIntPref(CFStringRef key, CFStringRef domain, int fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    const int result = readCFIntPref(v, fallback);
    if (v) CFRelease(v);
    return result;
}

- (BOOL)loadMacOSTrackpadPreferencesIntoCfg {
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainMultitouch, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    static NSArray<NSString *> *const globalKeys = @[
        @"com.apple.swipescrolldirection", @"com.apple.trackpad.scaling",
        @"com.apple.trackpad.scrolling", @"AppleEnableSwipeNavigateWithScrolls"
    ];
    static NSArray<NSString *> *const mtKeys = @[
        @"TrackpadRightClick", @"DragLock", @"TrackpadMomentumScroll",
        @"TrackpadThreeFingerVertSwipeGesture", @"TrackpadThreeFingerHorizSwipeGesture",
        @"TrackpadThreeFingerDrag", @"TrackpadThreeFingerTapGesture", @"TrackpadPinch",
        @"TrackpadCornerSecondaryClick", @"TrackpadFourFingerVertSwipeGesture",
        @"TrackpadFourFingerHorizSwipeGesture", @"TrackpadTwoFingerFromRightEdgeSwipeGesture",
        @"TrackpadFiveFingerPinchGesture", @"TrackpadFourFingerPinchGesture",
        @"TrackpadTwoFingerDoubleTapGesture"
    ];
    static NSArray<NSString *> *const appKeys = @[
        @"VirtualTrackpadTapDrag", @"FourFingerDoubleTapToggle", @"FourFingerToggleSingleTap",
        @"EdgePalmRejection", @"AutoRotateEnable", @"RotationLocked", @"DynamicVolumeKeys",
        @"RotationAnimation"
    ];
    NSDictionary *global = copyPreferenceValues(kCFPreferencesAnyApplication, globalKeys);
    NSDictionary *mt = copyPreferenceValues((__bridge CFStringRef)kDomainMultitouch, mtKeys);
    NSDictionary *app = copyPreferenceValues((__bridge CFStringRef)kDomainApp, appKeys);

    opd2515_touch::GestureConfig next = _cfg;
    next.naturalScroll = readCFBoolPref((__bridge CFPropertyListRef)global[@"com.apple.swipescrolldirection"], YES);

    double scaling = readCFDoublePref((__bridge CFPropertyListRef)global[@"com.apple.trackpad.scaling"], 0.875);
    next.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    next.gainDen = 16;

    double scrollSpd = readCFDoublePref((__bridge CFPropertyListRef)global[@"com.apple.trackpad.scrolling"], 0.45);
    next.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrollSpd);

    // Physical trackpad defaults can disable both Clicking and Dragging.
    // The virtual trackpad has only touch input and needs its own policy.
    next.enableTapToClick          = true;
    next.enableTwoFingerRightClick = readCFBoolPref((__bridge CFPropertyListRef)mt[@"TrackpadRightClick"], YES);
    next.enableTapDrag             = readCFBoolPref((__bridge CFPropertyListRef)app[@"VirtualTrackpadTapDrag"], YES);
    next.enableDragLock            = readCFBoolPref((__bridge CFPropertyListRef)mt[@"DragLock"], NO);
    next.enableInertiaScroll       = readCFBoolPref((__bridge CFPropertyListRef)mt[@"TrackpadMomentumScroll"], YES);
    next.enableThreeFingerVert     = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadThreeFingerVertSwipeGesture"], 2) != 0);
    next.enableThreeFingerHoriz    = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadThreeFingerHorizSwipeGesture"], 2) != 0);
    next.enableThreeFingerDrag     = readCFBoolPref((__bridge CFPropertyListRef)mt[@"TrackpadThreeFingerDrag"], NO);
    next.enableThreeFingerLookup   = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadThreeFingerTapGesture"], 2) != 0);
    next.enableTwoFingerPinch      = readCFBoolPref((__bridge CFPropertyListRef)mt[@"TrackpadPinch"], YES);
    int corner                     = readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadCornerSecondaryClick"], 0);
    next.cornerSecondaryClick      = (corner >= 0 && corner <= 2) ? (uint8_t)corner : 0u;
    next.enableSwipeNav            = readCFBoolPref((__bridge CFPropertyListRef)global[@"AppleEnableSwipeNavigateWithScrolls"], YES);
    next.enableFourFingerVert      = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadFourFingerVertSwipeGesture"], 2) != 0);
    next.enableFourFingerHoriz     = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadFourFingerHorizSwipeGesture"], 2) != 0);
    next.enableRightEdgeNotif      = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadTwoFingerFromRightEdgeSwipeGesture"], 3) != 0);
    // Report 6 has a single pinch flag. Only combine keys that are actually
    // present. One explicit zero must win over a missing sibling's default.
    const int pinch5 = readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadFiveFingerPinchGesture"], -1);
    const int pinch4 = readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadFourFingerPinchGesture"], -1);
    next.enableShowDesktopPinch    = (pinch4 < 0 && pinch5 < 0) || pinch4 > 0 || pinch5 > 0;
    next.enableSmartZoom           = (readCFIntPref((__bridge CFPropertyListRef)mt[@"TrackpadTwoFingerDoubleTapGesture"], 1) != 0);

    next.enableFourFingerToggle    = readCFBoolPref((__bridge CFPropertyListRef)app[@"FourFingerDoubleTapToggle"], YES);
    next.fourFingerSingleTapToggle = readCFBoolPref((__bridge CFPropertyListRef)app[@"FourFingerToggleSingleTap"], NO);
    next.enableEdgeFilter          = readCFBoolPref((__bridge CFPropertyListRef)app[@"EdgePalmRejection"], YES);
    next.autoRotateEnable          = readCFBoolPref((__bridge CFPropertyListRef)app[@"AutoRotateEnable"], YES);
    next.rotationLocked            = readCFBoolPref((__bridge CFPropertyListRef)app[@"RotationLocked"], NO);
    next.dynamicVolumeKeys         = readCFBoolPref((__bridge CFPropertyListRef)app[@"DynamicVolumeKeys"], YES);
    _rotationAnimation             = readCFBoolPref((__bridge CFPropertyListRef)app[@"RotationAnimation"], YES);
    next.enableThreeFinger         = (next.enableThreeFingerVert || next.enableThreeFingerHoriz);

    BOOL changed = memcmp(&next, &_cfg, sizeof(next)) != 0 || _rotationAnimation != _savedPrefAnimation;
    _cfg = next;
    _savedPrefCfg = next;
    _savedPrefAnimation = _rotationAnimation;
    return changed;
}

- (void)postTrackpadPreferenceNotification:(NSString *)name {
    [[NSDistributedNotificationCenter defaultCenter] postNotificationName:name object:nil
                                                                userInfo:nil deliverImmediately:YES];
}

- (void)saveCfgToMacOSTrackpadPreferences {
    const auto &old = _savedPrefCfg;
    CFStringRef mt  = (__bridge CFStringRef)kDomainMultitouch;
    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    CFStringRef global = kCFPreferencesAnyApplication;
    bool wroteMT = false, wroteGlobal = false, wroteApp = false;

    // Explicitly compare individual fields. Display orientation, IMU samples
    // and unrelated preference refreshes must not round-trip through the
    // lower-precision gesture ABI and rewrite the user's macOS settings.
    auto write = [&](CFStringRef domain, CFStringRef key, CFPropertyListRef value) {
        CFPreferencesSetValue(key, value, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        if (domain == mt) wroteMT = true;
        else if (domain == global) wroteGlobal = true;
        else wroteApp = true;
    };
    auto flag = [&](CFStringRef domain, CFStringRef key, bool before, bool after) {
        if (before != after) write(domain, key, after ? kCFBooleanTrue : kCFBooleanFalse);
    };
    auto gesture = [&](CFStringRef key, bool before, bool after, int enabledValue) {
        if (before != after) write(mt, key, (__bridge CFNumberRef)@(after ? enabledValue : 0));
    };

    flag(global, CFSTR("com.apple.swipescrolldirection"), old.naturalScroll, _cfg.naturalScroll);
    flag(global, CFSTR("AppleEnableSwipeNavigateWithScrolls"), old.enableSwipeNav, _cfg.enableSwipeNav);
    const bool tracking = old.gainNum != _cfg.gainNum || old.gainDen != _cfg.gainDen;
    const bool scrolling = old.scrollStepPx != _cfg.scrollStepPx;
    if (tracking) {
        double scale = opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg));
        write(global, CFSTR("com.apple.trackpad.scaling"), (__bridge CFNumberRef)@(scale));
    }
    if (scrolling) {
        double scale = opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx);
        write(global, CFSTR("com.apple.trackpad.scrolling"), (__bridge CFNumberRef)@(scale));
    }

    flag(mt, CFSTR("TrackpadRightClick"), old.enableTwoFingerRightClick, _cfg.enableTwoFingerRightClick);
    flag(app, CFSTR("VirtualTrackpadTapDrag"), old.enableTapDrag, _cfg.enableTapDrag);
    flag(mt, CFSTR("DragLock"), old.enableDragLock, _cfg.enableDragLock);
    flag(mt, CFSTR("TrackpadMomentumScroll"), old.enableInertiaScroll, _cfg.enableInertiaScroll);
    flag(mt, CFSTR("TrackpadThreeFingerDrag"), old.enableThreeFingerDrag, _cfg.enableThreeFingerDrag);
    flag(mt, CFSTR("TrackpadPinch"), old.enableTwoFingerPinch, _cfg.enableTwoFingerPinch);
    gesture(CFSTR("TrackpadThreeFingerTapGesture"), old.enableThreeFingerLookup, _cfg.enableThreeFingerLookup, 2);
    if (old.cornerSecondaryClick != _cfg.cornerSecondaryClick) {
        write(mt, CFSTR("TrackpadCornerSecondaryClick"), (__bridge CFNumberRef)@((int)_cfg.cornerSecondaryClick));
    }
    gesture(CFSTR("TrackpadThreeFingerVertSwipeGesture"), old.enableThreeFingerVert, _cfg.enableThreeFingerVert, 2);
    gesture(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), old.enableThreeFingerHoriz, _cfg.enableThreeFingerHoriz, 2);
    gesture(CFSTR("TrackpadFourFingerVertSwipeGesture"), old.enableFourFingerVert, _cfg.enableFourFingerVert, 2);
    gesture(CFSTR("TrackpadFourFingerHorizSwipeGesture"), old.enableFourFingerHoriz, _cfg.enableFourFingerHoriz, 2);
    gesture(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), old.enableRightEdgeNotif, _cfg.enableRightEdgeNotif, 3);
    gesture(CFSTR("TrackpadTwoFingerDoubleTapGesture"), old.enableSmartZoom, _cfg.enableSmartZoom, 1);
    if (old.enableShowDesktopPinch != _cfg.enableShowDesktopPinch) {
        // Preserve the machine's four/five-finger preference layout. When
        // neither key exists, use the four-finger key for the first edit.
        CFStringRef key4 = CFSTR("TrackpadFourFingerPinchGesture");
        CFStringRef key5 = CFSTR("TrackpadFiveFingerPinchGesture");
        const int v4 = readCurrentIntPref(key4, mt, -1);
        const int v5 = readCurrentIntPref(key5, mt, -1);
        if (v4 >= 0 || v5 < 0) gesture(key4, v4 < 0 || v4 > 0, _cfg.enableShowDesktopPinch, 2);
        if (v5 >= 0) gesture(key5, v5 > 0, _cfg.enableShowDesktopPinch, 2);
    }

    flag(app, CFSTR("FourFingerDoubleTapToggle"), old.enableFourFingerToggle, _cfg.enableFourFingerToggle);
    flag(app, CFSTR("FourFingerToggleSingleTap"), old.fourFingerSingleTapToggle, _cfg.fourFingerSingleTapToggle);
    flag(app, CFSTR("EdgePalmRejection"), old.enableEdgeFilter, _cfg.enableEdgeFilter);
    flag(app, CFSTR("AutoRotateEnable"), old.autoRotateEnable, _cfg.autoRotateEnable);
    flag(app, CFSTR("RotationLocked"), old.rotationLocked, _cfg.rotationLocked);
    flag(app, CFSTR("DynamicVolumeKeys"), old.dynamicVolumeKeys, _cfg.dynamicVolumeKeys);
    flag(app, CFSTR("RotationAnimation"), _savedPrefAnimation, _rotationAnimation);

    if (wroteApp) CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (wroteMT) CFPreferencesSynchronize(mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (wroteGlobal) CFPreferencesSynchronize(global, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (wroteMT || wroteGlobal) {
        _suppressPrefLoop = YES;
        if (old.naturalScroll != _cfg.naturalScroll) [self postTrackpadPreferenceNotification:@"SwipeScrollDirectionDidChangeNotification"];
        if (tracking || scrolling) [self postTrackpadPreferenceNotification:@"TrackingDidChangeNotification"];
        if (old.enableSwipeNav != _cfg.enableSwipeNav) [self postTrackpadPreferenceNotification:@"AppleEnableSwipeNavigateWithScrollsDidChangeNotification"];
        if (old.enableTwoFingerRightClick != _cfg.enableTwoFingerRightClick ||
            old.enableDragLock != _cfg.enableDragLock || old.cornerSecondaryClick != _cfg.cornerSecondaryClick)
            [self postTrackpadPreferenceNotification:@"TapBehaviorDidChangeNotification"];
        if (old.enableThreeFingerVert != _cfg.enableThreeFingerVert) [self postTrackpadPreferenceNotification:@"3FVertSwipeDidChangeNotification"];
        if (old.enableThreeFingerHoriz != _cfg.enableThreeFingerHoriz) [self postTrackpadPreferenceNotification:@"3FHorizSwipeDidChangeNotification"];
        if (old.enableFourFingerVert != _cfg.enableFourFingerVert) [self postTrackpadPreferenceNotification:@"4FVertSwipeDidChangeNotification"];
        if (old.enableFourFingerHoriz != _cfg.enableFourFingerHoriz) [self postTrackpadPreferenceNotification:@"4FHorizSwipeDidChangeNotification"];
        if (wroteMT) [self postTrackpadPreferenceNotification:@"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification"];
        _suppressPrefLoop = NO;
    }
    _savedPrefCfg = _cfg;
    _savedPrefAnimation = _rotationAnimation;
}

- (void)setupDistributedNotifications {
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    NSArray<NSString *> *sysNotifs = @[
        @"TrackingDidChangeNotification",
        @"SwipeScrollDirectionDidChangeNotification",
        @"TapBehaviorDidChangeNotification",
        @"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification",
        @"3FVertSwipeDidChangeNotification",
        @"3FHorizSwipeDidChangeNotification",
        @"4FVertSwipeDidChangeNotification",
        @"4FHorizSwipeDidChangeNotification",
        @"AppleEnableSwipeNavigateWithScrollsDidChangeNotification",
        @"MomentumScrollAvailabilityDidChangeNotification",
        @"UniversalAccessDomainMouseSettingsDidChangeNotification",
    ];
    for (NSString *name in sysNotifs) {
        [dnc addObserver:self selector:@selector(onMacOSTrackpadPrefChanged:) name:name object:nil];
    }
    [dnc addObserver:self selector:@selector(onDirectTouchSleep:) name:@"com.apple.screenIsLocked" object:nil];
    [dnc addObserver:self selector:@selector(onDirectTouchWake:) name:@"com.apple.screenIsUnlocked" object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetMode:) name:kNotifSetMode object:nil];
    [dnc addObserver:self selector:@selector(onExternalTogglePanel:) name:kNotifTogglePanel object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotation:) name:kNotifSetRotation object:nil];
    [dnc addObserver:self selector:@selector(onExternalToggleRotLock:) name:kNotifToggleRotLock object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetAutoRotate:) name:kNotifSetAutoRotate object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetDynVol:) name:kNotifSetDynVol object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotAnim:) name:kNotifSetRotAnim object:nil];
    [dnc addObserver:self selector:@selector(onExternalControlAction:) name:kNotifControlAction object:nil];
}

- (void)onMacOSTrackpadPrefChanged:(NSNotification *)note {
    (void)note;
    if (_suppressPrefLoop) return;
    if ([self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)onExternalSetMode:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    uint32_t target = 0;
    if ([obj isEqualToString:@"trackpad"] || [obj isEqualToString:@"4"]) target = opd2515_touch::kModeTrackpad;
    else if ([obj isEqualToString:@"touch"] || [obj isEqualToString:@"1"]) target = opd2515_touch::kModeTouch;
    else if ([obj isEqualToString:@"mouse"] || [obj isEqualToString:@"2"]) target = opd2515_touch::kModeMouse;
    else if ([obj isEqualToString:@"toggle"]) [self toggleTouchTrackpadMode];
    if (target) [self setTouchMode:target];
}

- (void)onExternalTogglePanel:(NSNotification *)note {
    (void)note;
    if (self.onTogglePanelRequested) self.onTogglePanelRequested();
}

- (void)onExternalSetRotation:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    int32_t deg = (int32_t)[obj intValue];
    [self setDisplayRotationDeg:deg fromUser:YES];
}

- (void)onExternalToggleRotLock:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if ([obj isEqualToString:@"1"]) [self setRotationLockedValue:YES];
    else if ([obj isEqualToString:@"0"]) [self setRotationLockedValue:NO];
    else [self toggleRotationLock];
}

- (void)onExternalSetAutoRotate:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setAutoRotateEnableValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetDynVol:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setDynamicVolumeKeysValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetRotAnim:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setRotationAnimationValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalControlAction:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj || geteuid() < 500 || !isSessionOnConsole()) return;
    NSRange eq = [obj rangeOfString:@"="];
    if (eq.location == NSNotFound) return;
    NSString *action = [obj substringToIndex:eq.location];
    NSString *val = [obj substringFromIndex:eq.location + 1];
    if ([action isEqualToString:@"touch_mode"]) {
        if ([val isEqualToString:@"trackpad"]) [self setTouchMode:opd2515_touch::kModeTrackpad];
        else if ([val isEqualToString:@"mouse"]) [self setTouchMode:opd2515_touch::kModeMouse];
        else if ([val isEqualToString:@"touch"]) [self setTouchMode:opd2515_touch::kModeTouch];
        else return;
    } else if ([action isEqualToString:@"rotation_lock"]) {
        [self setRotationLockedValue:[val isEqualToString:@"1"]];
    } else if ([action isEqualToString:@"auto_rotate"]) {
        if ([val isEqualToString:@"1"]) [self setRotationLockedValue:NO];
        [self setAutoRotateEnableValue:[val isEqualToString:@"1"]];
    }
    if (self.onControlAction) {
        self.onControlAction(action, val);
    }
}

- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                        alsEnable:(BOOL)als
                                            torch:(BOOL)torch
                                        doubleTap:(BOOL)doubleTap
                                              pen:(BOOL)pen
                                        keepAwake:(BOOL)awake
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct {
    static NSString *sLastJson = nil;
    NSDictionary *dict = @{
        @"publisherPID": @(getpid()),
        @"hidConnected": @(_hidConnected),
        @"gestureNotifications": @(_interestNotif != 0),
        @"keyboardReportError": @(_keyboardError),
        @"touchMode": touchModeName(_mode),
        @"keyboardVisible": @(kbdVis),
        @"rotationLocked": @(_cfg.rotationLocked),
        @"rotationDeg": @(_displayRotDeg),
        @"autoRotate": @(_cfg.autoRotateEnable && !_cfg.rotationLocked),
        @"alsEnable": @(als),
        @"torch": @(torch),
        @"doubleTap": @(doubleTap),
        @"pen": @(pen),
        @"keepAwake": @(awake),
        @"chargeLimitOn": @(chgOn),
        @"chargeLimitPct": @(chgPct > 0 ? chgPct : 80),
    };
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingSortedKeys error:nil];
    if (!data) return;
    NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (sLastJson && [sLastJson isEqualToString:json]) return;
    if (![data writeToFile:kControlStatePath options:NSDataWritingAtomic error:nil]) return;
    sLastJson = json;
    opd_reload_control_center();
}

- (BOOL)desktopInputReadyForPoll {
    if (!_bridgeRunning || !isSessionOnConsole()) return NO;
    if (_awaitingConsoleWake) [self resumeDesktopInput];
    return !_keyboardAsleep;
}

- (void)pollKernelModeAndPrefsLight {
    if (![self desktopInputReadyForPoll]) return;
    [self reconnectIOKitIfNeeded];
    [self updateOrientationTimer];
    [self refreshHardwareKeyboard];
    [self checkKernelGestureAction];
    CGDirectDisplayID panel = OPDPanelDisplayID();
    int32_t nowDeg = panel ? readCurrentDisplayRotationDeg(panel) : _displayRotDeg;
    uint32_t nowScale = readCurrentEffectiveScaleMilli(panel);
    BOOL dispChanged = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (dispChanged) {
        [self syncDisplayStateToUnlockDaemon];
    }
    [self syncPublishedMode];
    if (!_suppressPrefLoop && [self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)writeSharedModeState {
    NSString *name = touchModeName(_mode);
    [name writeToFile:kStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    CFPreferencesSetValue(CFSTR("CurrentMode"), (__bridge CFStringRef)name,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int isTp = (_mode == opd2515_touch::kModeTrackpad) ? 1 : 0;
    CFNumberRef isTpNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &isTp);
    CFPreferencesSetValue(CFSTR("IsTrackpadMode"), isTpNum,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(isTpNum);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

@end

NS_ASSUME_NONNULL_END
