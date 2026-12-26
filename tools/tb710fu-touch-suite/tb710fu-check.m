// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only board evidence. Never starts a camera, opens a microphone, writes
// preferences, collects peripheral names/addresses or changes Remote Login.
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <assert.h>
#import "TB710FUPower.h"

// Keep missing evidence distinct from a legitimate zero reading.
static id value(id obj) { return obj ?: NSNull.null; }

static NSString *sysString(const char *name) {
    char text[16384] = {};
    size_t n = sizeof(text) - 1;
    if (sysctlbyname(name, text, &n, NULL, 0) || !n || n >= sizeof(text)) return nil;
    text[n] = 0;
    return [NSString stringWithUTF8String:text];
}

static NSNumber *sysInt(const char *name) {
    int number = 0;
    size_t n = sizeof(number);
    if (sysctlbyname(name, &number, &n, NULL, 0) || n != sizeof(number)) return nil;
    return @(number);
}

static NSString *validUUID(id text) {
    if (![text isKindOfClass:NSString.class]) return nil;
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:text];
    if ([uuid.UUIDString isEqualToString:@"00000000-0000-0000-0000-000000000000"]) return nil;
    return uuid.UUIDString;
}

static NSDictionary *bootOptions(NSString *args) {
    NSSet *keys = [NSSet setWithArray:@[@"disable-watchdogd", @"tb710fu-dp", @"tb710fu-als",
                     @"awdl", @"tb710fu-cam", @"tb710fu-otg", @"tb710fu-otg-usb3",
                     @"tb710fu-ucsi", @"bt", @"wifi", @"audio", @"fb-gamma",
                     @"sched_preemption_disable_debug_mode", @"interrupt-masked-debug-mode"]];
    NSMutableDictionary *opts = [NSMutableDictionary dictionary];
    for (NSString *arg in [args componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
        NSArray *kv = [arg componentsSeparatedByString:@"="];
        if (kv.count == 2 && [keys containsObject:kv[0]] && [kv[1] length] &&
            [kv[1] rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location == NSNotFound)
            opts[kv[0]] = kv[1];
    }
    return args ? opts : nil;
}

static NSString *sshOverride(NSString *state) {
    NSRegularExpression *r = [NSRegularExpression regularExpressionWithPattern:
        @"(?m)^\\s*\"?com\\.openssh\\.sshd\"?\\s*=>\\s*(enabled|disabled)\\s*[,;]?\\s*$"
        options:0 error:NULL];
    if (!state) return nil;
    NSArray<NSTextCheckingResult *> *matches =
        [r matchesInString:state options:0 range:NSMakeRange(0, state.length)];
    if (matches.count != 1) return nil;
    return [state substringWithRange:[matches.firstObject rangeAtIndex:1]];
}

static NSString *readOverride(void) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/launchctl"];
    task.arguments = @[@"print-disabled", @"system"];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:NULL]) return nil;
    NSData *out = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus != 0) return nil;
    return sshOverride([[NSString alloc] initWithData:out encoding:NSUTF8StringEncoding]);
}

// Require two distinct boots of this board and the requested inner kernel.
// An unset launchd override does not tell us the effective SSH policy.
static NSString *compareSSH(NSDictionary *before, NSDictionary *now, NSString *expected) {
    if (!before) return @"no-previous-capture";
    if (![before[@"schema"] isEqual:@1] || ![now[@"schema"] isEqual:@1]) return @"incompatible-schema";
    if (![before[@"boardEvidence"] isEqual:@YES] || ![now[@"boardEvidence"] isEqual:@YES])
        return @"missing-board-evidence";
    NSString *a = validUUID(before[@"boot"]), *b = validUUID(now[@"boot"]);
    if (!a || !b) return @"missing-boot-uuid";
    if ([a isEqual:b]) return @"same-boot";
    if (!expected) return @"no-expected-kernel";
    if (![validUUID(now[@"kernel"]) isEqual:expected] || ![validUUID(before[@"kernel"]) isEqual:expected])
        return @"kernel-mismatch";
    NSSet *known = [NSSet setWithArray:@[@"enabled", @"disabled"]];
    if (![known containsObject:before[@"remoteLoginOverride"]] || ![known containsObject:now[@"remoteLoginOverride"]])
        return @"unknown-override";
    return [before[@"remoteLoginOverride"] isEqual:now[@"remoteLoginOverride"]] ?
        @"unchanged-override" : @"changed-override";
}

static NSDictionary *interfaces(void) {
    struct ifaddrs *info = NULL;
    if (getifaddrs(&info)) return nil;
    NSMutableDictionary *dict = [@{@"awdl0":@"absent", @"en0":@"absent"} mutableCopy];
    for (struct ifaddrs *it = info; it; it = it->ifa_next) {
        if (!it->ifa_name) continue;
        NSString *key = [NSString stringWithUTF8String:it->ifa_name];
        if (key && dict[key])
            dict[key] = @{@"up":@((it->ifa_flags & IFF_UP) != 0),
                          @"running":@((it->ifa_flags & IFF_RUNNING) != 0)};
    }
    freeifaddrs(info);
    return dict;
}

static id prop(io_service_t service, NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(service,
                       (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
}

// Preserve signed IOKit values. The USB data role is the only allowed string.
static id field(NSString *key, id n) {
    if ([key isEqual:@"Tb710fuOtgRole"])
        return ([n isKindOfClass:NSString.class] && [@[@"host", @"device", @"blocked"] containsObject:n]) ? n : nil;
    if (![n isKindOfClass:NSNumber.class]) return nil;
    if ([key isEqual:@"Amperage"] || [key isEqual:@"InstantAmperage"] || [key isEqual:@"Tb710fuOtgStage"] ||
        [key isEqual:@"Tb710fuNotifySendResult"]) return @([n intValue]);
    if ([key isEqual:@"Tb710fuUcsiStatus"] || [key isEqual:@"Tb710fuOtgUcsiStatus"] ||
        [key isEqual:@"Tb710fuUcsiRDO"] || [key isEqual:@"Tb710fuUcsiSourcePDO"]) return @([n unsignedIntValue]);
    return n;
}

static NSString *direction(NSNumber *valid, NSNumber *word) {
    if (!valid.boolValue || !word) return nil;
    if (!(word.unsignedIntValue & (1u << 19))) return @"disconnected";
    return (word.unsignedIntValue & (1u << 20)) ? @"source" : @"sink";
}

static void describePort(NSMutableDictionary *row) {
    BOOL otg = row[@"Tb710fuOtgUcsiValid"] != nil;
    NSNumber *valid = row[otg ? @"Tb710fuOtgUcsiValid" : @"Tb710fuUcsiStatusValid"];
    NSNumber *status = row[otg ? @"Tb710fuOtgUcsiStatus" : @"Tb710fuUcsiStatus"];
    if (!valid && !status && !row[@"Tb710fuBatteryPowerValid"] && !row[@"Tb710fuPowerCycle"]) return;
    row[@"powerRole"] = value(direction(valid, status));
    if (otg) return;
    // A local enqueue, a firmware reply and a delivered event are separate
    // observations. Preserve missing counters on kernels before PL354.
    NSNumber *attempts = row[@"Tb710fuNotifyAttempts"];
    NSNumber *result = row[@"Tb710fuNotifySendResult"];
    NSNumber *reply = row[@"Tb710fuNotifyReplyType"];
    row[@"notifyQueued"] = attempts.unsignedIntValue && result ? @(result.intValue == 0) : NSNull.null;
    row[@"notifyReplied"] = reply ? @(reply.intValue == 1 || reply.intValue == 2) : NSNull.null;
    const TbPowerSample p = tbPowerSample(row);
    row[@"pdSink"] = value(valid.boolValue && status ? @(p.connectedPD) : nil);
    row[@"pdRequest"] = p.requestValid ? (p.pps ? @"pps" : @"fixed") : NSNull.null;
    row[@"pdRequestMw"] = p.requestValid ? @(p.requestedMw) : NSNull.null;
    row[@"usbInputMw"] = p.usbValid ? @(p.inputMw) : NSNull.null;
    row[@"usbBelowBattery"] = @(p.usbBelowBattery);
    row[@"currentMaxMa"] = p.maxMa ? @(p.maxMa) : NSNull.null;
    row[@"batteryNetMw"] = p.batteryValid ? @(p.batteryMw) : NSNull.null;
    row[@"requestDeltaMv"] = p.inputMv && p.requestValid ? @(abs(p.requestedMv - p.inputMv)) : NSNull.null;
}

static NSArray *services(const char *cls, NSArray<NSString *> *keys) {
    io_iterator_t iterator = IO_OBJECT_NULL;
    CFMutableDictionaryRef match = IOServiceMatching(cls);
    if (!match || IOServiceGetMatchingServices(kIOMainPortDefault, match, &iterator) != KERN_SUCCESS)
        return nil;
    NSMutableArray *rows = [NSMutableArray array];
    io_service_t obj;
    while ((obj = IOIteratorNext(iterator))) {
        NSMutableDictionary *row = [NSMutableDictionary dictionary];
        // Fetch the full battery row once to avoid mixing two notification
        // cycles across dozens of separate registry calls. Export only keys.
        NSDictionary *battery = nil;
        if (!strcmp(cls, "Tb710fuBattery")) {
            CFMutableDictionaryRef all = NULL;
            if (IORegistryEntryCreateCFProperties(obj, &all, kCFAllocatorDefault, 0) != KERN_SUCCESS || !all) {
                IOObjectRelease(obj);
                IOObjectRelease(iterator);
                return nil;
            }
            battery = CFBridgingRelease(all);
        }
        for (NSString *key in keys) {
            id n = field(key, battery ? battery[key] : prop(obj, key));
            if (n) row[key] = n;
        }
        describePort(row);
        [rows addObject:row];
        IOObjectRelease(obj);
    }
    BOOL valid = IOIteratorIsValid(iterator);
    IOObjectRelease(iterator);
    return valid ? rows : nil;
}

static id found(NSArray *rows, NSString *v, NSString *p, int vid, int pid) {
    if (!rows) return NSNull.null;
    BOOL known = YES;
    for (NSDictionary *r in rows) {
        if (!r[v] || !r[p]) { known = NO; continue; }
        if ([r[v] intValue] == vid && [r[p] intValue] == pid) return @YES;
    }
    return known ? @NO : NSNull.null;
}

static NSDictionary *hid(void) {
    NSArray *devices = services("IOHIDDevice", @[@"VendorID", @"ProductID"]);
    return @{@"direct":found(devices, @"VendorID", @"ProductID", 0x17ef, 1),
             @"stylus":found(devices, @"VendorID", @"ProductID", 0x17ef, 7),
             @"virtualKeyboard":found(devices, @"VendorID", @"ProductID", 0x17ef, 8),
             @"absolutePointer":found(devices, @"VendorID", @"ProductID", 0x17ef, 3),
             @"trackpad":found(devices, @"VendorID", @"ProductID", 0x27c6, 0x9968),
             @"control":found(devices, @"VendorID", @"ProductID", 0x27c6, 0x9969)};
}

static NSDictionary *screens(void) {
    CGDirectDisplayID ids[32] = {};
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(32, ids, &count) != kCGErrorSuccess || count >= 32) return nil;
    NSMutableArray *rows = [NSMutableArray array];
    for (uint32_t i = 0; i < count; ++i) {
        CGDirectDisplayID d = ids[i];
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
        const double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
        if (mode) CGDisplayModeRelease(mode);
        [rows addObject:@{@"builtIn":@(CGDisplayIsBuiltin(d) != 0),
                          @"reportedHz":value(hz > 0 && hz <= 1000 ? @(hz) : nil),
                          @"active":@(CGDisplayIsActive(d) != 0),
                          @"mirrored":@(CGDisplayIsInMirrorSet(d) != 0),
                          @"width":@(CGDisplayPixelsWide(d)), @"height":@(CGDisplayPixelsHigh(d)),
                          @"rotation":@(CGDisplayRotation(d))}];
    }
    return @{@"online":@(count), @"displays":rows};
}

static NSString *audioClass(UInt32 type, NSString *uid) {
    if (type == kAudioDeviceTransportTypeUSB) return @"usb";
    if (type == kAudioDeviceTransportTypeBluetooth || type == kAudioDeviceTransportTypeBluetoothLE)
        return @"bluetooth";
    if (type == kAudioDeviceTransportTypeDisplayPort) return @"displayport";
    if (type == kAudioDeviceTransportTypeHDMI) return @"hdmi";
    if ([uid isEqual:@"Tb710fuSpeakersUID"]) return @"board-hal";
    if (!uid || !type) return nil;
    return @"other";
}

static NSString *defaultOutput(void) {
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 n = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &n, &dev) ||
        n != sizeof(dev) || dev == kAudioObjectUnknown) return nil;
    UInt32 type = 0;
    n = sizeof(type);
    a.mSelector = kAudioDevicePropertyTransportType;
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &type) || n != sizeof(type)) return nil;
    a.mSelector = kAudioDevicePropertyDeviceUID;
    CFStringRef uid = NULL;
    n = sizeof(uid);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &uid) || n != sizeof(uid)) return audioClass(type, nil);
    // Never serialize the UID. Speakers and DP share the board HAL.
    return audioClass(type, CFBridgingRelease(uid));
}

static NSDictionary *outputs(void) {
    AudioObjectPropertyAddress address = {kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioDeviceID ids[128];
    UInt32 bytes = sizeof(ids);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &bytes, ids) ||
        bytes > sizeof(ids) || bytes % sizeof(ids[0])) return nil;
    unsigned usb = 0, other = 0, unknown = 0;
    for (unsigned i = 0; i < bytes / sizeof(ids[0]); ++i) {
        UInt32 size = 0;
        address.mScope = kAudioDevicePropertyScopeOutput;
        address.mSelector = kAudioDevicePropertyStreams;
        if (AudioObjectGetPropertyDataSize(ids[i], &address, 0, NULL, &size)) { ++unknown; continue; }
        if (!size) continue;
        UInt32 type = 0;
        size = sizeof(type);
        address.mScope = kAudioObjectPropertyScopeGlobal;
        address.mSelector = kAudioDevicePropertyTransportType;
        if (AudioObjectGetPropertyData(ids[i], &address, 0, NULL, &size, &type) || size != sizeof(type))
            ++unknown;
        else if (type == kAudioDeviceTransportTypeUSB) ++usb;
        else ++other;
    }
    return @{@"defaultOutput":value(defaultOutput()), @"usbOutputs":@(usb), @"otherOutputs":@(other), @"unresolvedDevices":@(unknown)};
}

// Export only specific fields, never raw kernel logs, EDID names, physical
// addresses, window titles, peer identifiers or camera data.
static id capture(NSString *s, NSString *expression) {
    if (!s) return NSNull.null;
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:expression options:0 error:NULL];
    NSTextCheckingResult *m = [re firstMatchInString:s options:0 range:NSMakeRange(0, s.length)];
    return m && m.numberOfRanges > 1 ? [s substringWithRange:[m rangeAtIndex:1]] : NSNull.null;
}

static NSDictionary *numeric(NSString *s, NSString *keys) {
    if (!s) return nil;
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    for (NSString *key in [keys componentsSeparatedByString:@" "]) {
        id v = capture(s, [NSString stringWithFormat:@"(?:^|[ (])%@=(-?\\d+)(?![\\w.])", key]);
        if (v != NSNull.null) d[key] = @([v longLongValue]);
    }
    return d;
}

static NSString *group(NSString *s, NSString *pattern) {
    id r = capture(s, pattern);
    return r == NSNull.null ? nil : r;
}

static NSDictionary *displayPort(NSString *s) {
    if (!s) return nil;
    // EDID names may contain spaces, parentheses and key=value text. Only
    // accept telemetry before the name or in the complete terminal groups.
    NSString *prefix = group(s, @"^(stage=[^\\r\\n]*?) name=");
    NSString *tail = group(s, @" (bist=\\d+ scanout=\\([^()]*\\) audio=\\([^()]*\\))$");
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    if (prefix) [d addEntriesFromDictionary:numeric(prefix, @"stage err orient mux pin hpd irqcnt sink_lpcm48")];
    if (tail) {
        [d addEntriesFromDictionary:numeric(tail, @"bist active frames lm gen ext")];
        NSString *audio = group(tail, @"audio=\\(([^()]*)\\)$");
        if (audio) [d addEntriesFromDictionary:numeric(audio, @"ctrl route done")];
    }
    return d;
}

static NSDictionary *stylus(NSString *s) {
    if (!s) return nil;
    NSMutableDictionary *d = [numeric(s, @"enabled ack rc pending attempts touch_ready fw hid_ready samples frames in_range tip buttons battery age_ms mode_event mode_frames metadata invalid tails hid_errors touch_errors tip_down tip_up light_down hall_mask hall_age_ms "
        @"raw_64 raw_128 raw_256 raw_512 raw_4095 raw_over first_64 first_128 first_256 first_512 first_4095 first_over zero_active zero_buttons") mutableCopy];
    d[@"battery"] = value(d[@"battery"]);
    d[@"battery_source"] = capture(s, @"\\bbattery_source=(nvt|unknown)\\b");
    d[@"charging"] = capture(s, @"\\bcharging=(unknown)\\b");
    return d;
}

static NSDictionary *camera(NSString *s, NSArray *usb) {
    NSString *stream = group(s, @"(?m)^stream: ([^\\r\\n]*)");
    NSString *cap = group(s, @"(?m)^capture: ([^\\r\\n]*)");
    NSString *uvc = group(s, @"(?m)^uvc: ([^\\r\\n]*)");
    NSString *errors = group(uvc, @"\\berr=\\(([^()]*)\\)");
    NSMutableDictionary *stats = [NSMutableDictionary dictionary];
    if (stream) [stats addEntriesFromDictionary:numeric(stream, @"active cam seq ok wr_fail timeouts starting stopping stop_rc stop_errors focus_applied focus_errors")];
    if (uvc) [stats addEntriesFromDictionary:numeric(uvc, @"rear_frames front_frames rear_resumes front_resumes")];
    NSString *stage = group(uvc, @"^stage=(\\d+)\\b");
    NSString *ready = group(uvc, @"\\bready=(0x[0-3]/0x[0-3])\\b");
    id front = found(usb, @"idVendor", @"idProduct", 0x17ef, 0x7100);
    id rear = found(usb, @"idVendor", @"idProduct", 0x17ef, 0x7101);
    NSNumber *both = nil;
    if (ready && stage && front != NSNull.null && rear != NSNull.null)
        both = @([ready isEqual:@"0x3/0x3"] && stage.intValue == 10 && [front boolValue] && [rear boolValue]);
    return @{@"frontUsb":front, @"rearUsb":rear, @"bothEnumerated":value(both),
             @"uvcReady":value(ready), @"uvcStage":value(stage),
             @"readyMask":value(ready ? @([ready characterAtIndex:2] - '0') : nil),
             @"expectedMask":value(ready ? @([ready characterAtIndex:6] - '0') : nil),
             @"stats":value(stats.count ? stats : nil),
             @"capture":value(numeric(cap, @"rc sens wr_fail sof eof bd pkts")),
             @"uvcErrors":value(numeric(errors, @"open grab short worker close"))};
}

static NSDictionary *bluetooth(void) {
    // This board uses bluetoothd's POSIX H4 transport, not IOBluetoothFamily.
    struct stat st;
    int rc = stat("/dev/cu.BLTH", &st);
    NSNumber *tty = rc ? (errno == ENOENT ? @NO : nil) : @(S_ISCHR(st.st_mode));
    NSNumber *radio = nil;
    CFMutableDictionaryRef match = IOServiceNameMatching("bluetooth");
    io_iterator_t it = IO_OBJECT_NULL;
    if (match && IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) == KERN_SUCCESS) {
        io_service_t obj;
        radio = @NO;
        while ((obj = IOIteratorNext(it))) {
            if ([prop(obj, @"compatible") isEqual:@"qcom,wcn7850-bt"]) radio = @YES;
            IOObjectRelease(obj);
        }
        if (!IOIteratorIsValid(it)) radio = nil;
        IOObjectRelease(it);
    }
    return @{@"serialNode":value(tty), @"wcn7850Service":value(radio)};
}

// Compare the public, user-visible percentage with the board gauge. Never
// choose a UPS or peripheral, or mistake unavailable capacity for 0%.
static NSNumber *batteryPercent(NSDictionary *d) {
    if (![d[@kIOPSTypeKey] isEqual:@kIOPSInternalBatteryType] ||
        ![d[@kIOPSIsPresentKey] isEqual:@YES]) return nil;
    NSNumber *cur = d[@kIOPSCurrentCapacityKey], *max = d[@kIOPSMaxCapacityKey];
    if (![cur isKindOfClass:NSNumber.class] || ![max isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)cur) == CFBooleanGetTypeID() ||
        CFGetTypeID((__bridge CFTypeRef)max) == CFBooleanGetTypeID()) return nil;
    const double a = cur.doubleValue, b = max.doubleValue;
    if (!(0 <= a && a <= b && b > 0 && b <= INT_MAX)) return nil;
    return @((int)(a * 100.0 / b + 0.5));
}
static NSNumber *systemBatteryPercent(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return nil;
    NSArray *sources = CFBridgingRelease(IOPSCopyPowerSourcesList(info));
    NSNumber *percent = nil;
    for (id src in sources) {
        NSDictionary *d = (__bridge NSDictionary *)IOPSGetPowerSourceDescription(info, (__bridge CFTypeRef)src);
        NSNumber *candidate = batteryPercent(d);
        if (!candidate) continue;
        if (percent) { percent = nil; break; }
        percent = candidate;
    }
    CFRelease(info);
    return percent;
}

static NSArray *powerRows(void) {
    NSArray *rows = services("Tb710fuBattery", @[
        @"Tb710fuPowerCycle", @"Tb710fuPowerCycleIntervalMs", @"Tb710fuNotifyAttempts",
        @"Tb710fuNotifySendResult", @"Tb710fuNotifyReplyType", @"Tb710fuNotifyCount",
        @"Tb710fuNotifyUsbCount", @"Tb710fuNotifyLastCode", @"Tb710fuNotifyIntervalMs",
        @"Tb710fuUcsiStatusReads", @"Tb710fuUcsiPdoSupported",
        @"Tb710fuUcsiPowerRole", @"Tb710fuUsbInputStatus", @"Tb710fuUsbCurrentMaxUa",
        @"Tb710fuUsbVoltageMaxUv", @"Tb710fuUsbPdVoltageDeltaMv", @"ChargeControlLimit",
        @"InstantAmperage", @"Tb710fuUcsiState", @"Tb710fuUcsiStatusValid", @"Tb710fuUcsiStatus", @"Tb710fuUcsiPdoQuarantined",
        @"Tb710fuUcsiRDO", @"Tb710fuUcsiSourcePDO", @"Tb710fuUsbPdSourceMinMv",
        @"Tb710fuUsbPdSourceMaxMv", @"Tb710fuUsbPdSourceMaxMa",
        @"Tb710fuUsbPdPps", @"Tb710fuUsbPdRequestMa", @"Tb710fuUsbPdRequestMv",
        @"Tb710fuUsbPdRequestMw", @"Tb710fuUsbInputPowerValid", @"Tb710fuUsbInputVoltageMv",
        @"Tb710fuBatteryChargeType",
        @"Tb710fuUsbInputCurrentMa", @"Tb710fuUsbAdapterType", @"Tb710fuUsbRealType",
        @"Tb710fuUsbInputLimitUa", @"Tb710fuBatteryPowerValid", @"ExternalConnected",
        @"AppleRawExternalConnected", @"AppleRawCurrentCapacity", @"AppleRawMaxCapacity",
        @"IsCharging", @"FullyCharged", @"TimeRemaining", @"CurrentCapacity", @"MaxCapacity",
        @"Voltage", @"Amperage", @"Temperature"]);
    if (rows.count != 1) return rows;
    NSMutableDictionary *row = [rows[0] mutableCopy];
    row[@"systemPercent"] = value(systemBatteryPercent());
    return @[row];
}

static NSDictionary *snapshot(void) {
    NSString *args = sysString("kern.bootargs");
    NSString *dp = sysString("kern.tb710fu_dp_status");
    NSString *cam = sysString("kern.tb710fu_cam_status");
    NSString *als = sysString("kern.tb710fu_als_status");
    NSString *perf = sysString("kern.tb710fu_perf_status");
    NSString *pen = sysString("kern.tb710fu_pen_status");
    NSArray *power = powerRows();
    NSArray *otg = services("Tb710fuOtgStatus", @[
        @"Tb710fuOtgRole", @"Tb710fuOtgStage", @"Tb710fuOtgUcsiValid", @"Tb710fuOtgUcsiStatus", @"Tb710fuOtgPdSinkHost",
        @"Tb710fuOtgDevices", @"Tb710fuOtgUsb3PhyReady", @"Tb710fuOtgUsb3Reverse", @"Tb710fuOtgUsb3ReservedForDp",
        @"Tb710fuOtgUsbAudioStreamingInterfaces", @"Tb710fuOtgUsbAudioStreamingBound"]);
    NSArray *usb = services("IOUSBHostDevice", @[@"idVendor", @"idProduct"]);
    NSDictionary *h = hid();
    BOOL board = (power.count || otg.count || (pen && [h[@"stylus"] isEqual:@YES]));
    return @{@"schema":@1, @"boardEvidence":@(board),
        @"timestamp":[[NSISO8601DateFormatter new] stringFromDate:NSDate.date],
        @"system":@{@"version":capture(sysString("kern.osproductversion"), @"^([0-9.]+)$"),
                    @"build":capture(sysString("kern.osversion"), @"^([0-9A-Za-z]+)$")},
        @"kernel":value(validUUID(sysString("kern.uuid"))),
        @"boot":value(validUUID(sysString("kern.bootsessionuuid"))),
        @"bootFlags":value(bootOptions(args)), @"bootArgBytes":value(args ? @(strlen(args.UTF8String)) : nil),
        @"remoteLoginOverride":value(readOverride()), @"interfaces":value(interfaces()),
        @"bluetooth":bluetooth(),
        @"h4":value(numeric(sysString("kern.tb710fu_bt_status"),
                       @"boot open baud opens rx_pending tx_pending rx_dropped paced restored faults")),
        @"awdl":value(numeric(sysString("kern.tb710fu_awdl_status"),
                       @"power enabled sync ch6 peers announced pending drops tx_psf rx_psf tx_mif rx_mif tx_data rx_data rx_dropped "
                       @"tx_direct tx_linearized tx_refused tx_down ctrl_ok starts rx_delivered rx_refused actions action_drops")),
        @"hid":h, @"power":value(power), @"otg":value(otg),
        @"panel":value(numeric(sysString("hw.tb710fu_panel_status"),
                       @"mode flags sw sh dw dh direct ubwc linear rotated partial scaled cpu8 cpu16 gpu8 gpu16 handoffs format_refused mapfail retired missed8 fit inset_requests inset_x inset_y")),
        @"displays":value(screens()), @"coreAudio":value(outputs()),
        @"torchMa":value(sysInt("kern.tb710fu_torch")),
        @"torch":value(numeric(sysString("kern.tb710fu_torch_status"),
                       @"mapped worker_ready suspended stopped retry_off known request_ma target_ma")),
        @"preferDpAudio":value(sysInt("kern.tb710fu_dp_audio")),
        @"orientation":value(sysInt("kern.tb710fu_orientation")),
        @"imu":value(numeric(als, @"started st addon ch sns ind")),
        @"gravity":capture(sysString("kern.tb710fu_gravity"), @"^(-?\\d+,-?\\d+,-?\\d+)$"),
        @"accel":capture(sysString("kern.tb710fu_accel"), @"^(-?\\d+,-?\\d+,-?\\d+)$"),
        @"perf":value(numeric(perf, @"v mode age_ms d0 d1 d2 d3 b0 b1 b2 b3 l3 governor_dc taper_pm gpu_valid gpu_mhz gpu_pct gpu_dc")),
        @"touch":value(numeric(sysString("kern.tb710fu_touch_status"),
                       @"mode seq frames contacts delivered direct_peak key_peak cancelled hid_failures pad_failures pad_releases toggles last_toggle_us pointer_reports pointer_failures")),
        @"stylus":value(stylus(pen)),
        @"dp":value(displayPort(dp)),
        @"camera":camera(cam, usb)};
}

static void selfTest(void) {
    assert([sshOverride(@"disabled services = {\n \"com.openssh.sshd\" => enabled\n}") isEqual:@"enabled"]);
    assert([sshOverride(@" com.openssh.sshd => disabled;") isEqual:@"disabled"]);
    assert(!sshOverride(@"com.openssh.sshd.test => disabled"));
    assert(!sshOverride(@"other => enabled"));
    assert(!sshOverride(@"com.openssh.sshd => enabled\ncom.openssh.sshd => disabled\n"));
    assert(bootOptions(@"awdl=1 other=secret bt=x").count == 1);
    assert([numeric(@"st=0 gen=12 err=-42 name=a", @"st gen err") isEqual:
            (@{@"st":@0, @"gen":@12, @"err":@(-42)})]);
    assert([found(nil, @"v", @"p", 1, 2) isEqual:NSNull.null]);
    assert([found(@[], @"v", @"p", 1, 2) isEqual:@NO]);
    assert([field(@"Tb710fuOtgRole", @"host") isEqual:@"host"]);
    assert(!field(@"Tb710fuOtgRole", @"other") && !field(@"other", @"host"));
    assert([field(@"Tb710fuOtgStage", @0xffffffe1u) isEqual:@(-31)]);
    assert(!direction(@NO, @0x402b0000) && !direction(@YES, nil));
    assert([direction(@YES, @0) isEqual:@"disconnected"]);
    assert([direction(@YES, @0x402b0000) isEqual:@"sink"]);
    assert([direction(@YES, @0x403b0000) isEqual:@"source"]);
    assert([direction(@YES, @0x202b0000) isEqual:@"sink"]);
    NSMutableDictionary *pd = [@{@"Tb710fuUcsiStatusValid":@YES, @"Tb710fuUcsiStatus":@0x402b0000,
        @"Tb710fuUcsiSourcePDO":@0xc0dc213c, @"Tb710fuUcsiRDO":@0x1003843c,
        @"Tb710fuUsbPdPps":@YES, @"Tb710fuUcsiPdoQuarantined":@NO, @"ExternalConnected":@YES,
        @"Tb710fuUsbPdRequestMv":@9000, @"Tb710fuUsbPdRequestMa":@3000, @"Tb710fuUsbPdRequestMw":@27000} mutableCopy];
    describePort(pd);
    assert([pd[@"pdRequest"] isEqual:@"pps"]);
    pd[@"Tb710fuUsbPdPps"] = @NO;
    pd[@"Tb710fuUcsiSourcePDO"] = @0x2d12c;
    pd[@"Tb710fuUcsiRDO"] = @0x1004b12c;
    describePort(pd);
    assert([pd[@"pdRequest"] isEqual:@"fixed"]);
    pd[@"Tb710fuUcsiPdoQuarantined"] = @YES;
    describePort(pd);
    assert(pd[@"pdRequest"] == NSNull.null);
    assert(pd[@"pdRequestMw"] == NSNull.null);
    NSMutableDictionary *old = [@{@"ExternalConnected":@YES, @"Tb710fuPowerCycle":@57,
        @"Tb710fuUcsiStatusValid":@YES, @"Tb710fuUcsiStatus":@0x400b0800, @"Tb710fuUcsiRDO":@0x6301f43c,
        @"Tb710fuUsbCurrentMaxUa":@3000000, @"Tb710fuUsbInputLimitUa":@200000,
        @"Tb710fuUsbInputVoltageMv":@7873, @"Tb710fuUsbInputCurrentMa":@0, @"Tb710fuUsbInputPowerValid":@NO,
        @"Tb710fuBatteryPowerValid":@YES, @"Voltage":@3795, @"Amperage":@3905} mutableCopy];
    describePort(old);
    assert([old[@"currentMaxMa"] isEqual:@3000] && [old[@"batteryNetMw"] isEqual:@14819]);
    assert([old[@"pdSink"] isEqual:@YES] && old[@"pdRequest"] == NSNull.null && old[@"usbInputMw"] == NSNull.null);
    assert(old[@"notifyQueued"] == NSNull.null && old[@"notifyReplied"] == NSNull.null);
    NSMutableDictionary *taper = [old mutableCopy];
    [taper addEntriesFromDictionary:@{@"Voltage":@4427, @"InstantAmperage":@2403,
        @"Tb710fuUsbInputPowerValid":@YES, @"Tb710fuUsbInputStatus":@6,
        @"Tb710fuUsbInputVoltageMv":@9276, @"Tb710fuUsbInputCurrentMa":@444}];
    describePort(taper);
    assert([taper[@"batteryNetMw"] isEqual:@10638] && [taper[@"usbBelowBattery"] isEqual:@YES]);
    assert(taper[@"usbInputMw"] == NSNull.null && [taper[@"Tb710fuUsbInputCurrentMa"] isEqual:@444]);
    taper[@"InstantAmperage"] = @0;
    describePort(taper);
    assert([taper[@"usbInputMw"] isEqual:@4118] && [taper[@"usbBelowBattery"] isEqual:@NO]);
    old[@"Tb710fuNotifyAttempts"] = @1;
    old[@"Tb710fuNotifySendResult"] = field(@"Tb710fuNotifySendResult", @(0xfffffffbU));
    old[@"Tb710fuNotifyReplyType"] = @0;
    describePort(old);
    assert([old[@"Tb710fuNotifySendResult"] intValue] == -5 && [old[@"notifyQueued"] isEqual:@NO]);
    old[@"Tb710fuNotifyAttempts"] = @2;
    old[@"Tb710fuNotifySendResult"] = @0;
    describePort(old);
    assert([old[@"notifyQueued"] isEqual:@YES] && [old[@"notifyReplied"] isEqual:@NO]);
    old[@"Tb710fuNotifyReplyType"] = @2;
    old[@"Tb710fuNotifyCount"] = @0;
    describePort(old);
    assert([old[@"notifyReplied"] isEqual:@YES] && [old[@"Tb710fuNotifyCount"] isEqual:@0]);
    assert([audioClass(kAudioDeviceTransportTypeUSB, nil) isEqual:@"usb"]);
    assert([audioClass(kAudioDeviceTransportTypeBuiltIn, @"Tb710fuSpeakersUID") isEqual:@"board-hal"]);
    NSDictionary *disp = displayPort(@"stage=4 err=0 edid=(ok=1 cta=1 sink_lpcm48=1 name=TV route=2 mode=1920x1080@60 pclk=148500kHz) link=(2x2700Mbps sw=0 pre=0) bist=0 scanout=(en=1 active=1 frames=15 fb=1920x1080 lm=1 gen=12 ext=1) audio=(en=0 ctrl=0 route=0 done=7)");
    assert([disp[@"route"] isEqual:@0] && [disp[@"done"] isEqual:@7] && [disp[@"ext"] isEqual:@1]);
    assert([disp[@"sink_lpcm48"] isEqual:@1] && [disp[@"frames"] isEqual:@15]);
    assert(!displayPort(@"stage=2 err=-1 name=TV active=1 route=2")[@"route"]);
    NSArray *pair = @[@{@"idVendor":@0x17ef, @"idProduct":@0x7100},
                      @{@"idVendor":@0x17ef, @"idProduct":@0x7101}];
    NSDictionary *cam = camera(@"stream: active=0 wr_fail=0\ncapture: rc=-5 wr_fail=3 pa=0xaa\nuvc: stage=10 open=6 close=4 err=(open=1 grab=4 short=2 worker=0 close=3) ready=0x1/0x1 rear_frames=10 front_frames=0\n", pair);
    assert([cam[@"bothEnumerated"] isEqual:@NO] && [cam[@"stats"][@"wr_fail"] isEqual:@0]);
    assert([cam[@"capture"][@"wr_fail"] isEqual:@3] && !cam[@"capture"][@"pa"]);
    assert([cam[@"uvcErrors"][@"close"] isEqual:@3] && [cam[@"uvcErrors"][@"open"] isEqual:@1]);
    assert([camera(@"uvc: stage=10 ready=0x3/0x3", pair)[@"bothEnumerated"] isEqual:@YES]);
    assert(camera(nil, nil)[@"bothEnumerated"] == NSNull.null);
    assert(stylus(@"battery=unknown battery_source=unknown charging=unknown")[@"battery"] == NSNull.null);
    assert([stylus(@"battery=76 battery_source=nvt charging=unknown")[@"battery"] isEqual:@76]);
    NSDictionary *hist = stylus(@"first_64=3 raw_64=7 raw_over=9 zero_active=12 zero_buttons=1 raw_x=43");
    assert([hist[@"first_64"] isEqual:@3] && [hist[@"raw_64"] isEqual:@7] && [hist[@"raw_over"] isEqual:@9]);
    assert([hist[@"zero_active"] isEqual:@12] && [hist[@"zero_buttons"] isEqual:@1] && !hist[@"raw_x"]);
    assert([numeric(@"retry_off=1 target_ma=-1", @"retry_off target_ma")[@"target_ma"] isEqual:@(-1)]);
    NSString *kernel = NSUUID.UUID.UUIDString;
    NSDictionary *a = @{@"schema":@1, @"boardEvidence":@YES, @"kernel":kernel,
                         @"boot":NSUUID.UUID.UUIDString, @"remoteLoginOverride":@"enabled"};
    NSMutableDictionary *b = a.mutableCopy;
    assert([compareSSH(a,b,kernel) isEqual:@"same-boot"]);
    b[@"boot"] = NSUUID.UUID.UUIDString;
    assert([compareSSH(a,b,nil) isEqual:@"no-expected-kernel"]);
    assert([compareSSH(a,b,NSUUID.UUID.UUIDString) isEqual:@"kernel-mismatch"]);
    assert([compareSSH(a,b,kernel) isEqual:@"unchanged-override"]);
    b[@"remoteLoginOverride"] = @"disabled";
    assert([compareSSH(a,b,kernel) isEqual:@"changed-override"]);
    b[@"remoteLoginOverride"] = NSNull.null;
    assert([compareSSH(a,b,kernel) isEqual:@"unknown-override"]);
    b[@"boardEvidence"] = @NO;
    assert([compareSSH(a,b,kernel) isEqual:@"missing-board-evidence"]);
    NSMutableDictionary *cell = [@{@kIOPSTypeKey:@kIOPSInternalBatteryType, @kIOPSIsPresentKey:@YES,
        @kIOPSCurrentCapacityKey:@5404, @kIOPSMaxCapacityKey:@8860} mutableCopy];
    assert([batteryPercent(cell) isEqual:@61]);
    cell[@kIOPSCurrentCapacityKey] = @0;
    assert([batteryPercent(cell) isEqual:@0]);
    cell[@kIOPSCurrentCapacityKey] = @NO;
    assert(!batteryPercent(cell));
    cell[@kIOPSCurrentCapacityKey] = @8861;
    assert(!batteryPercent(cell));
    cell[@kIOPSCurrentCapacityKey] = @47;
    cell[@kIOPSTypeKey] = @"UPS";
    assert(!batteryPercent(cell));
    puts("PASS board evidence, restricted fields, two boots, kernel identity and SSH override comparison");
}

// Power-only mode avoids starting CoreAudio, enumerating displays and
// calling launchctl for every poll. Return a JSON line per changed snapshot.
static int powerLog(unsigned seconds) {
    NSString *kernel = validUUID(sysString("kern.uuid"));
    NSString *boot = validUUID(sysString("kern.bootsessionuuid"));
    NSISO8601DateFormatter *clock = [NSISO8601DateFormatter new];
    clock.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
    NSArray *last = nil;
    NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
    for (;;) {
        @autoreleasepool {
            NSArray *rows = powerRows();
            NSTimeInterval elapsed = NSProcessInfo.processInfo.systemUptime - start;
            if (![last isEqual:rows] || !rows) {
                NSDictionary *frame = @{@"schema":@1, @"boardEvidence":rows.count ? @YES : @NO,
                    @"timestamp":[clock stringFromDate:NSDate.date], @"elapsedMs":@((int64_t)(elapsed * 1000)),
                    @"kernel":value(kernel), @"boot":value(boot), @"power":value(rows)};
                NSData *json = [NSJSONSerialization dataWithJSONObject:frame options:NSJSONWritingSortedKeys error:NULL];
                if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length ||
                    putchar('\n') == EOF || fflush(stdout)) return 1;
                if (!rows.count) return 3;
                last = rows;
            }
            if (elapsed >= seconds) return 0;
            [NSThread sleepForTimeInterval:MIN(1.0, seconds - elapsed)];
        }
    }
}

static int usage(void) {
    fprintf(stderr, "Usage: tb710fu-check [--expected-kernel UUID] [--previous FILE] | --power | --power-watch SECONDS | --self-test\n");
    return 2;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--self-test")) { selfTest(); return 0; }
        if (argc == 2 && !strcmp(argv[1], "--power")) return powerLog(0);
        if (argc == 3 && !strcmp(argv[1], "--power-watch")) {
            size_t n = strlen(argv[2]);
            if (!n || n > 4 || strspn(argv[2], "0123456789") != n) return usage();
            unsigned seconds = (unsigned)strtoul(argv[2], NULL, 10);
            return seconds && seconds <= 3600 ? powerLog(seconds) : usage();
        }
        NSString *expected = nil;
        NSDictionary *previous = nil;
        for (int i = 1; i < argc; i += 2) {
            if (i + 1 >= argc) return usage();
            NSString *arg = [NSString stringWithUTF8String:argv[i+1]];
            if (!strcmp(argv[i], "--expected-kernel") && !expected) {
                if (!(expected = validUUID(arg))) return usage();
            } else if (!strcmp(argv[i], "--previous") && !previous) {
                if (!arg) return usage();
                NSNumber *length = [NSFileManager.defaultManager attributesOfItemAtPath:arg error:NULL][NSFileSize];
                if (!length || length.unsignedLongLongValue > 65536) return usage();
                NSData *d = [NSData dataWithContentsOfFile:arg];
                if (!d || d.length > 65536) return usage();
                id root = [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL];
                if (![root isKindOfClass:NSDictionary.class]) return usage();
                previous = root;
            } else return usage();
        }
        NSMutableDictionary *now = snapshot().mutableCopy;
        NSString *kernel = validUUID(now[@"kernel"]);
        now[@"expectedKernelMatches"] = value(expected && kernel ? @([kernel isEqual:expected]) : nil);
        now[@"overrideComparison"] = compareSSH(previous, now, expected);
        NSData *json = [NSJSONSerialization dataWithJSONObject:now
            options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL];
        if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length || putchar('\n') == EOF) return 1;
        return 0;
    }
}
