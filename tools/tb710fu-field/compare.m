// SPDX-License-Identifier: BSD-2-Clause-Patent
// No daemon, privileged operation, UI automation or system configuration.
#import <Foundation/Foundation.h>
#import <mach-o/dyld.h>
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static NSDictionary *object(NSData *bytes) {
    if (!bytes || bytes.length > 65536) return nil;
    id root = [NSJSONSerialization JSONObjectWithData:bytes options:0 error:NULL];
    return [root isKindOfClass:NSDictionary.class] ? root : nil;
}

static NSDictionary *readJSON(NSString *name) {
    if (!name.length) return nil;
    NSNumber *n = [NSFileManager.defaultManager attributesOfItemAtPath:name error:NULL][NSFileSize];
    if (!n || n.unsignedLongLongValue > 65536 || ![[NSFileManager.defaultManager attributesOfItemAtPath:name error:NULL][NSFileType] isEqual:NSFileTypeRegular]) return nil;
    return object([NSData dataWithContentsOfFile:name]);
}

static NSData *execute(NSString *dir, NSString *name) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:name]];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    if (![task launchAndReturnError:NULL]) return nil;
    NSData *out = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus != 0 || out.length > 65536) return nil;
    return out;
}

static NSString *checkedUUID(id value) {
    if (![value isKindOfClass:NSString.class]) return nil;
    NSUUID *u = [[NSUUID alloc] initWithUUIDString:value];
    if ([u.UUIDString isEqual:@"00000000-0000-0000-0000-000000000000"]) return nil;
    return u.UUIDString;
}

static NSNumber *unsignedField(NSDictionary *d, NSString *path, uint64_t maximum) {
    id node = d;
    for (NSString *key in [path componentsSeparatedByString:@"."]) {
        if (![node isKindOfClass:NSDictionary.class]) return nil;
        node = node[key];
    }
    if (![node isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)node) == CFBooleanGetTypeID() ||
        [node doubleValue] < 0 || [node doubleValue] > maximum ||
        [node doubleValue] != [node unsignedLongLongValue]) return nil;
    return node;
}

static NSNumber *counter(NSDictionary *d, NSString *path) {
    return unsignedField(d, path, UINT32_MAX);
}

static NSDictionary *batteryEndpoint(NSDictionary *sample) {
    NSArray *rows = sample[@"power"];
    if (![counter(sample, @"schema") isEqual:@1] ||
        sample[@"boardEvidence"] != (__bridge id)kCFBooleanTrue ||
        ![sample[@"timestamp"] isKindOfClass:NSString.class] ||
        ![rows isKindOfClass:NSArray.class] || rows.count != 1 ||
        ![rows[0] isKindOfClass:NSDictionary.class]) return nil;
    NSDictionary *p = rows[0];
    for (NSString *key in @[@"ExternalConnected", @"AppleRawExternalConnected", @"IsCharging"])
        if (p[key] != (__bridge id)kCFBooleanFalse) return nil;
    id net = p[@"batteryNetMw"];
    if ([net isKindOfClass:NSNumber.class] && [net doubleValue] > 0) return nil;
    NSNumber *usb = counter(p, @"Tb710fuUsbInputStatus");
    id role = p[@"powerRole"];
    if (role && role != NSNull.null && ![role isEqual:@"disconnected"]) return nil;
    // Offline GET, or an unknown GET with independent UCSI disconnect evidence.
    if (![usb isEqual:@1] && !([usb isEqual:@0] && [role isEqual:@"disconnected"])) return nil;
    if (!counter(p, @"Tb710fuPowerCycle").unsignedIntValue ||
        !counter(p, @"Tb710fuNotifyUsbCount")) return nil;
    return p;
}

static NSNumber *increment(NSDictionary *x, NSDictionary *y, NSString *key) {
    NSNumber *a = counter(x, key), *b = counter(y, key);
    if (!a || !b || a.unsignedIntValue > b.unsignedIntValue) return nil;
    return @(b.unsignedIntValue - a.unsignedIntValue);
}

// Isolate guard evidence from the actual platform entry and sleep clocks.
// Do not silently count a mid-run toggle or a missed close as a success.
static NSDictionary *penInterval(NSDictionary *x, NSDictionary *y) {
    if (![counter(x, @"v") isEqual:@1] || ![counter(y, @"v") isEqual:@1] ||
        ![counter(x, @"changes") isEqual:counter(y, @"changes")]) return nil;
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"enabled", @"ready", @"pen", @"active", @"pending"]) {
        NSNumber *left = unsignedField(x,key,1), *right = unsignedField(y,key,1);
        if (!left || !right) return nil;
        out[[key stringByAppendingString:@"_start"]] = left;
        out[[key stringByAppendingString:@"_end"]] = right;
    }
    if (![x[@"enabled"] isEqual:y[@"enabled"]]) return nil;
    for (NSString *key in @[@"starts", @"attempts", @"missing", @"rejected", @"busy",
                            @"acquired", @"released", @"expired", @"tickles"]) {
        NSNumber *delta = increment(x,y,key);
        if (!delta) return nil;
        out[key] = delta;
    }
    const BOOL settled = ![x[@"active"] boolValue] && ![y[@"active"] boolValue] &&
        ![x[@"pending"] boolValue] && ![y[@"pending"] boolValue] &&
        [out[@"acquired"] isEqual:out[@"released"]];
    out[@"settled"] = settled ? @YES : @NO;
    if ([out[@"attempts"] unsignedIntValue]) {
        out[@"last"] = counter(y, @"last") ?: NSNull.null;
        out[@"latency_us"] = counter(y, @"latency_us") ?: NSNull.null;
    }
    return out;
}

// Driver uptime and physical backlight transitions. The two snapshots are
// read separately, so use the driver's own clock for the lit/dark split.
// Missing panel evidence does not invalidate a battery measurement.
static NSDictionary *standbyInterval(NSDictionary *x, NSDictionary *y, double start, double end) {
    const uint64_t exact = (1ull << 53) - 1;
    if (![counter(x, @"v") isEqual:@1] || ![counter(y, @"v") isEqual:@1] ||
        ![counter(x, @"failures") isEqual:counter(y, @"failures")]) return nil;
    NSNumber *a = unsignedField(x, @"awake_ms", exact), *b = unsignedField(y, @"awake_ms", exact);
    NSNumber *c = unsignedField(x, @"dark_ms", exact), *d = unsignedField(y, @"dark_ms", exact);
    if (!a || !b || !c || !d || fabs(a.doubleValue-start) > 250 || fabs(b.doubleValue-end) > 250 ||
        c.doubleValue > a.doubleValue || d.doubleValue > b.doubleValue) return nil;
    const double awakeMs = b.doubleValue - a.doubleValue;
    double darkMs = d.doubleValue - c.doubleValue;
    if (awakeMs < 0 || darkMs < 0 || darkMs > awakeMs + 1) return nil;
    if (darkMs > awakeMs) darkMs = awakeMs;
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"edges", @"keep_changes", @"requests", @"will", @"cancel",
                              @"entries", @"restores", @"powered"]) {
        NSNumber *left = counter(x, key), *right = counter(y, key);
        if (!left || !right || left.unsignedIntValue > right.unsignedIntValue) return nil;
        out[key] = @(right.unsignedIntValue - left.unsignedIntValue);
    }
    for (NSString *key in @[@"off", @"keep", @"ready"]) {
        NSNumber *left = unsignedField(x,key,1), *right = unsignedField(y,key,1);
        if (!left || !right) return nil;
        out[[key stringByAppendingString:@"_start"]] = left;
        out[[key stringByAppendingString:@"_end"]] = right;
    }
    if (([out[@"edges"] unsignedIntValue] & 1) != ([x[@"off"] unsignedIntValue] ^ [y[@"off"] unsignedIntValue]) ||
        ([out[@"keep_changes"] unsignedIntValue] & 1) != ([x[@"keep"] unsignedIntValue] ^ [y[@"keep"] unsignedIntValue])) return nil;
    if (![out[@"edges"] unsignedIntValue] && fabs(darkMs - ([x[@"off"] boolValue] ? awakeMs : 0)) > 1) return nil;
    out[@"pogo_dark_waits"] = increment(x,y,@"pogo_dark_waits") ?: NSNull.null;
    out[@"dark_awake_seconds"] = @(darkMs / 1000.);
    out[@"lit_awake_seconds"] = @((awakeMs - darkMs) / 1000.);
    return out;
}

// Cumulative masked-wait residency from kern.tb710fu_lpm_stats.
// Missing channels never invalidate the remaining battery results.
static NSDictionary *sleepResidencyInterval(NSDictionary *x, NSDictionary *y,
                                            NSDictionary *standbyA, NSDictionary *standbyB,
                                            NSDictionary *standby, uint64_t elapsedMs) {
    const uint64_t exact = (1ull << 53) - 1;
    if (!standby || ![counter(x, @"res_v") isEqual:@1] || ![counter(y, @"res_v") isEqual:@1]) return nil;
    NSNumber *c0 = counter(x, @"res_cycles"), *c1 = counter(y, @"res_cycles");
    NSNumber *a0 = counter(x, @"res_armed"), *a1 = counter(y, @"res_armed");
    NSNumber *v0 = counter(x, @"res_valid"), *v1 = counter(y, @"res_valid");
    NSNumber *m0 = unsignedField(x, @"res_ms", exact), *m1 = unsignedField(y, @"res_ms", exact);
    NSNumber *cycles = increment(x, y, @"res_cycles");
    NSNumber *armed = increment(x, y, @"res_armed");
    NSNumber *valid = increment(x, y, @"res_valid");
    if (!cycles.unsignedIntValue || !armed || ![valid isEqual:cycles] || !m0 || !m1 ||
        a0.unsignedIntValue > c0.unsignedIntValue || a1.unsignedIntValue > c1.unsignedIntValue ||
        v0.unsignedIntValue > c0.unsignedIntValue || v1.unsignedIntValue > c1.unsignedIntValue ||
        armed.unsignedIntValue > cycles.unsignedIntValue ||
        ![c0 isEqual:counter(standbyA, @"entries")] || ![c1 isEqual:counter(standbyB, @"entries")] ||
        ![c0 isEqual:counter(standbyA, @"restores")] || ![c1 isEqual:counter(standbyB, @"restores")] ||
        m1.unsignedLongLongValue <= m0.unsignedLongLongValue) return nil;
    const uint64_t windowMs = m1.unsignedLongLongValue - m0.unsignedLongLongValue;
    if (windowMs > elapsedMs) return nil;
    NSMutableDictionary *out = [@{@"cycles":cycles, @"armed":armed, @"window_ms":@(windowMs)} mutableCopy];
    // A reset-vector return and an inline return both finish one attempt.
    // An inline E3 can be successful. Count errors separately.
    NSNumber *attempts = increment(x,y,@"psci.att"), *resets = increment(x,y,@"psci.pd");
    NSNumber *inlines = increment(x,y,@"psci.inl"), *errors = increment(x,y,@"psci.err");
    NSNumber *refused = increment(x,y,@"psci.tickref");
    if (attempts && resets && inlines && errors && refused &&
        resets.unsignedLongLongValue + inlines.unsignedLongLongValue == attempts.unsignedLongLongValue &&
        errors.unsignedIntValue <= inlines.unsignedIntValue && refused.unsignedIntValue <= cycles.unsignedIntValue)
        out[@"psci"] = @{@"attempts":attempts, @"reset_wakes":resets, @"inline_returns":inlines,
                         @"errors":errors, @"tick_refused":refused};
    else
        out[@"psci"] = NSNull.null;
    for (NSString *name in @[@"apss", @"adsp", @"aosd", @"cxsd", @"ddr"]) {
        NSString *okKey = [name stringByAppendingString:@"_ok"];
        NSString *msKey = [name stringByAppendingString:@"_ms"];
        NSNumber *ok0 = counter(x, okKey), *ok1 = counter(y, okKey), *ok = increment(x, y, okKey);
        NSNumber *ch0 = unsignedField(x, msKey, exact), *ch1 = unsignedField(y, msKey, exact);
        if ([ok isEqual:cycles] &&
            ok0.unsignedIntValue <= v0.unsignedIntValue && ok1.unsignedIntValue <= v1.unsignedIntValue &&
            ch0 && ch1 && ch1.unsignedLongLongValue >= ch0.unsignedLongLongValue &&
            ch0.unsignedLongLongValue <= m0.unsignedLongLongValue && ch1.unsignedLongLongValue <= m1.unsignedLongLongValue &&
            ch1.unsignedLongLongValue - ch0.unsignedLongLongValue <= windowMs + 1)
            out[msKey] = @(ch1.unsignedLongLongValue - ch0.unsignedLongLongValue);
        else
            out[msKey] = NSNull.null;
    }
    return out;
}

// Each version has its own required set. Never combine different policies
// or discard independent battery and backlight observations on failure.
static NSDictionary *idleCounters(NSDictionary *a, NSDictionary *b) {
    NSNumber *version = counter(a, @"v");
    if (![version isEqual:counter(b, @"v")]) return nil;
    NSArray *wide, *small;
    if ([version isEqual:@2]) {
        wide = @[@"csw"];
        small = @[@"fast_up0", @"fast_up1", @"fast_up2", @"fast_up3", @"cpu_dark_long", @"cpu_dark_short",
                  @"gpu_dark", @"burst_waits", @"quiet_waits", @"wifi_dark", @"ssc_dark"];
    } else if ([version isEqual:@1]) {
        wide = @[@"csw", @"idle_filtered", @"quantum_up", @"initiated_rises"];
        small = @[@"lit_quiet_waits", @"short_frame_tails", @"cpu_dark_long", @"cpu_dark_short",
                  @"sparse_samples", @"display_rises", @"gpu_dark", @"burst_waits", @"quiet_waits",
                  @"wifi_dark", @"ssc_dark_long", @"ssc_dark_retry"];
    } else {
        return nil;
    }
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    for (NSString *key in [wide arrayByAddingObjectsFromArray:small]) {
        const uint64_t max = [wide containsObject:key] ? (1ull << 53) - 1 : UINT32_MAX;
        NSNumber *left = unsignedField(a, key, max), *right = unsignedField(b, key, max);
        if (!left || !right || left.unsignedLongLongValue > right.unsignedLongLongValue) return nil;
        d[key] = @(right.unsignedLongLongValue - left.unsignedLongLongValue);
    }
    if (a[@"cdc_dark_waits"] || b[@"cdc_dark_waits"])
        d[@"cdc_dark_waits"] = increment(a,b,@"cdc_dark_waits") ?: NSNull.null;
    return d;
}

// Two --power endpoints only. Never monitor from inside a sleep window.
// Rates use the whole interval, including the awake time at either end.
static NSDictionary *idleInterval(NSDictionary *a, NSDictionary *b) {
    NSDictionary *x = batteryEndpoint(a), *y = batteryEndpoint(b);
    NSString *kernel = checkedUUID(a[@"kernel"]), *boot = checkedUUID(a[@"boot"]);
    NSNumber *mode = unsignedField(a, @"powerMode", 2);
    if (!x || !y || ![kernel isEqual:checkedUUID(b[@"kernel"])] ||
        ![boot isEqual:checkedUUID(b[@"boot"])] || ![mode isEqual:counter(b, @"powerMode")] ||
        [y[@"Tb710fuPowerCycle"] unsignedIntValue] <= [x[@"Tb710fuPowerCycle"] unsignedIntValue] ||
        ![x[@"Tb710fuNotifyUsbCount"] isEqual:y[@"Tb710fuNotifyUsbCount"]]) return nil;
    NSISO8601DateFormatter *fmt = [NSISO8601DateFormatter new];
    fmt.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
    NSDate *start = [fmt dateFromString:a[@"timestamp"]], *end = [fmt dateFromString:b[@"timestamp"]];
    if (!start || !end || [end compare:start] != NSOrderedDescending) return nil;
    const uint64_t exact = (1ull << 53) - 1;
    NSNumber *c0 = unsignedField(a, @"clocks.continuousMs", exact), *c1 = unsignedField(b, @"clocks.continuousMs", exact);
    NSNumber *u0 = unsignedField(a, @"clocks.awakeMs", exact), *u1 = unsignedField(b, @"clocks.awakeMs", exact);
    if (!c0 || !c1 || !u0 || !u1) return nil;
    double elapsed = (c1.doubleValue - c0.doubleValue) / 1000.0;
    double awake = (u1.doubleValue - u0.doubleValue) / 1000.0;
    const double wall = [end timeIntervalSinceDate:start];
    if (elapsed <= 0 || awake < 0 || awake > elapsed + 0.002 || fabs(wall - elapsed) > 2.) return nil;
    if (awake > elapsed) awake = elapsed; // paired clock rounding
    // Older kernels do not stamp the completed publication. Accept two
    // legacy endpoints, never a partial stamp or a pair of mixed vintages.
    NSNumber *age0 = nil, *age1 = nil;
    double gaugeSeconds = elapsed;
    NSString *seal = @"Tb710fuPowerSampleContinuousMs", *up = @"Tb710fuPowerSampleAwakeMs";
    if (x[seal] || x[up] || y[seal] || y[up]) {
        NSNumber *s0 = unsignedField(x, seal, exact), *s1 = unsignedField(y, seal, exact);
        NSNumber *w0 = unsignedField(x, up, exact), *w1 = unsignedField(y, up, exact);
        if (!s0.unsignedLongLongValue || !s1.unsignedLongLongValue || !w0 || !w1 ||
            s1.doubleValue <= s0.doubleValue || w1.doubleValue < w0.doubleValue) return nil;
        double d0 = c0.doubleValue - s0.doubleValue, d1 = c1.doubleValue - s1.doubleValue;
        double v0 = u0.doubleValue - w0.doubleValue, v1 = u1.doubleValue - w1.doubleValue;
        // A fresh cycle can still predate the latest wake. Require both
        // clocks to have advanced equally since publication (2 ms rounding).
        if (d0 < 0 || d1 < 0 || v0 < 0 || v1 < 0 || d0 > 90000 || d1 > 90000 ||
            fabs(d0 - v0) > 2 || fabs(d1 - v1) > 2) return nil;
        age0 = @((uint64_t)d0);
        age1 = @((uint64_t)d1);
        gaugeSeconds = (s1.doubleValue - s0.doubleValue) / 1000.0;
    }
    NSNumber *r0 = counter(x, @"gauge.RemainingCapacity"), *r1 = counter(y, @"gauge.RemainingCapacity");
    NSNumber *f0 = counter(x, @"gauge.FullChargeCapacity"), *f1 = counter(y, @"gauge.FullChargeCapacity");
    NSNumber *p0 = unsignedField(x, @"gauge.StateOfCharge", 100), *p1 = unsignedField(y, @"gauge.StateOfCharge", 100);
    NSNumber *loss = nil, *rate = nil, *points = nil;
    if (r0 && r1 && f0.unsignedIntValue && f1.unsignedIntValue &&
        r0.unsignedIntValue <= f0.unsignedIntValue && r1.unsignedIntValue <= f1.unsignedIntValue) {
        loss = @(r0.longLongValue - r1.longLongValue);
        if (loss.longLongValue > 0) rate = @(loss.doubleValue * 3600.0 / gaugeSeconds);
    }
    if (p0 && p1) points = @(p0.intValue - p1.intValue);
    if (!loss && !points) return nil;
    NSDictionary *standby = standbyInterval(a[@"standby"], b[@"standby"], u0.doubleValue, u1.doubleValue);
    NSDictionary *residency = sleepResidencyInterval(a[@"sleepResidency"], b[@"sleepResidency"],
                                                     a[@"standby"], b[@"standby"], standby,
                                                     c1.unsignedLongLongValue - c0.unsignedLongLongValue);
    return @{@"schema":@1, @"type":@"battery-interval", @"kernel":kernel, @"powerMode":mode,
             @"standby":standby ?: NSNull.null,
             @"sleepResidency":residency ?: NSNull.null,
             @"penSleep":penInterval(a[@"penSleep"], b[@"penSleep"]) ?: NSNull.null,
             @"idleStats":idleCounters(a[@"idleStats"], b[@"idleStats"]) ?: NSNull.null,
             @"seconds":@(elapsed), @"awake_seconds":@(awake), @"reported_sleep_seconds":@(elapsed - awake),
             @"gauge_seconds":@(gaugeSeconds),
             @"wall_seconds":@(wall), @"gauge_loss_mah":loss ?: NSNull.null,
             @"sample_age_start_ms":age0 ?: NSNull.null, @"sample_age_end_ms":age1 ?: NSNull.null,
             @"interval_mah_per_hour":rate ?: NSNull.null, @"gauge_loss_points":points ?: NSNull.null,
             @"system_percent_start":unsignedField(x, @"systemPercent", 100) ?: NSNull.null,
             @"system_percent_end":unsignedField(y, @"systemPercent", 100) ?: NSNull.null};
}

// Compare allowlisted, monotonically increasing counters within ONE boot.
// Never compute a delta across a new display generation or stale counter.
static NSDictionary *delta(NSDictionary *a, NSDictionary *b) {
    NSString *kernel = checkedUUID(a[@"kernel"]), *boot = checkedUUID(a[@"boot"]);
    if (![counter(a, @"schema") isEqual:@1] || ![counter(b, @"schema") isEqual:@1] ||
        a[@"boardEvidence"] != (__bridge id)kCFBooleanTrue || b[@"boardEvidence"] != (__bridge id)kCFBooleanTrue ||
        ![kernel isEqual:checkedUUID(b[@"kernel"])] || ![boot isEqual:checkedUUID(b[@"boot"])]) return nil;
    NSISO8601DateFormatter *fmt = [NSISO8601DateFormatter new];
    if (![a[@"timestamp"] isKindOfClass:NSString.class] || ![b[@"timestamp"] isKindOfClass:NSString.class]) return nil;
    NSDate *start = [fmt dateFromString:a[@"timestamp"]], *end = [fmt dateFromString:b[@"timestamp"]];
    if (!start || !end || [end compare:start] != NSOrderedDescending) return nil;
    NSDictionary *allow = @{
        @"touch":@"frames contacts delivered cancelled hid_failures pad_failures pad_releases toggles pointer_reports pointer_failures",
        @"stylus":@"samples frames mode_frames metadata invalid tails hid_errors touch_errors tip_down tip_up light_down "
                   @"raw_64 raw_128 raw_256 raw_512 raw_8191 raw_over first_64 first_128 first_256 first_512 first_8191 first_over peak_64 peak_128 peak_256 peak_512 peak_8191 peak_over zero_active zero_buttons pointer_down pointer_up",
        @"camera.stats":@"rear_frames front_frames rear_resumes front_resumes stop_errors focus_errors",
        @"camera.uvcErrors":@"open grab short worker close",
        @"dp":@"frames done",
        @"awdl":@"tx_data rx_data tx_psf rx_psf tx_mif rx_mif rx_dropped tx_direct tx_linearized tx_refused tx_down ctrl_ok starts rx_delivered rx_refused action_drops",
        @"panel":@"direct ubwc linear rotated partial scaled cpu8 cpu16 gpu8 gpu16 handoffs format_refused mapfail retired missed8 inset_requests",
        @"h4":@"opens rx_dropped paced restored faults",
    };
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    for (NSString *section in allow) {
        NSMutableDictionary *fields = [NSMutableDictionary dictionary];
        BOOL changed = [section isEqual:@"dp"] && ![counter(a, @"dp.gen") isEqual:counter(b, @"dp.gen")];
        BOOL newH4 = [section isEqual:@"h4"] && (![counter(a, @"h4.opens") isEqual:counter(b, @"h4.opens")] ||
            ![counter(a, @"h4.open") isEqual:@1] || ![counter(b, @"h4.open") isEqual:@1] ||
            ![counter(a, @"h4.boot") isEqual:@0] || ![counter(b, @"h4.boot") isEqual:@0]);
        for (NSString *key in [allow[section] componentsSeparatedByString:@" "]) {
            NSString *path = [section stringByAppendingFormat:@".%@", key];
            NSNumber *x = counter(a, path), *y = counter(b, path);
            BOOL switched = [section isEqual:@"dp"] && [key isEqual:@"done"] &&
                (![counter(a, @"dp.route") isEqual:counter(b, @"dp.route")] ||
                 ![counter(a, @"dp.ctrl") isEqual:@1] || ![counter(b, @"dp.ctrl") isEqual:@1]);
            BOOL reset = newH4 && ![key isEqual:@"opens"] && ![key isEqual:@"rx_dropped"];
            if (!changed && !switched && !reset && x && y && y.unsignedIntValue >= x.unsignedIntValue)
                fields[key] = @(y.unsignedIntValue - x.unsignedIntValue);
            else fields[key] = NSNull.null;
        }
        values[section] = fields;
    }
    values[@"idleStats"] = idleCounters(a[@"idleStats"], b[@"idleStats"]) ?: NSNull.null;
    values[@"penSleep"] = penInterval(a[@"penSleep"], b[@"penSleep"]) ?: NSNull.null;
    return @{@"schema":@1, @"kernel":kernel, @"seconds":@([end timeIntervalSinceDate:start]),
             @"delta":values, @"type":@"same-boot-counters"};
}

static NSArray *names(void) {
    return @[@"nv12_padded", @"nv12_tile", @"nv12_p010", @"p010_nv12", @"nv12_p010_pad",
             @"p010_nv12_pad", @"nv12_p010_hd", @"p010_nv12_hd",
             @"nv12_p010_pitch866", @"p010_nv12_pitch866", @"nv12_p010_mix",
             @"p010_nv12_mix", @"nv12_p010_odd", @"p010_nv12_odd"];
}

static NSDictionary *row(uint64_t before, uint64_t after) {
    return @{@"baseline_ns":@(before), @"current_ns":@(after),
             @"time_saved_percent":@((1.0 - (double)after/before) * 100.0)};
}

static BOOL ingest(NSData *bytes, BOOL camera, NSString *variant, NSMutableDictionary *pairs) {
    if (!bytes) return NO;
    NSString *text = [[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
    NSString *pattern = camera ? @"^(front|rear) source=(?:2080x1170|2104x1560) baseline_ns=([1-9][0-9]{0,12}) new_ns=([1-9][0-9]{0,12})$" :
        @"^([a-z0-9_]+) ([1-9][0-9]{0,12}) ns check ([a-f0-9]{1,16})$";
    NSRegularExpression *regex = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:NULL];
    NSMutableSet *seen = [NSMutableSet set];
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        if (!line.length) continue;
        NSTextCheckingResult *m = [regex firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
        if (!m) return NO;
        NSString *key = [line substringWithRange:[m rangeAtIndex:1]];
        if ([seen containsObject:key] || (!camera && ![names() containsObject:key])) return NO;
        [seen addObject:key];
        long long ns = [[line substringWithRange:[m rangeAtIndex:2]] longLongValue];
        NSString *token = [line substringWithRange:[m rangeAtIndex:3]];
        if (camera) {
            if (([key isEqual:@"front"] && ![line containsString:@"source=2104x1560 "]) ||
                ([key isEqual:@"rear"] && ![line containsString:@"source=2080x1170 "])) return NO;
            pairs[key] = row(ns, token.longLongValue);
        } else {
            if (!pairs[key]) pairs[key] = @{@"before":[NSMutableArray array], @"after":[NSMutableArray array], @"check":token};
            if (![pairs[key][@"check"] isEqual:token]) return NO;
            [pairs[key][variant] addObject:@(ns)];
        }
    }
    return seen.count == (camera ? 2 : names().count);
}

static NSDictionary *bench(void) {
    char exe[PATH_MAX];
    uint32_t len = sizeof(exe);
    if (_NSGetExecutablePath(exe, &len) != 0) return nil;
    NSString *dir = [NSString stringWithUTF8String:exe].stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent;
    if (!dir.length) return nil;
    NSDictionary *a = object(execute(dir, @"tb710fu-check"));
    fprintf(stderr, "Verifying RAW10 and Iris conversion results...\n");
    if (!a || !execute(dir, @"libexec/camera-check") || !execute(dir, @"libexec/iris-check")) return nil;
    NSMutableDictionary *camera = [NSMutableDictionary dictionary], *pairs = [NSMutableDictionary dictionary];
    if (!ingest(execute(dir, @"libexec/camera"), YES, nil, camera)) return nil;
    for (unsigned i = 0; i < 5; ++i) {
        fprintf(stderr, "Iris paired round %u of 5\n", i+1);
        for (unsigned j = 0; j < 2; j++) {
            NSString *v = (i+j) & 1 ? @"after" : @"before";
            if (!ingest(execute(dir, [@"libexec/iris-" stringByAppendingString:v]), NO, v, pairs)) return nil;
        }
    }
    NSMutableDictionary *iris = [NSMutableDictionary dictionary];
    for (NSString *key in names()) {
        NSDictionary *sample = pairs[key];
        NSArray *x = sample[@"before"], *y = sample[@"after"];
        if (x.count != 5 || y.count != 5) return nil;
        NSNumber *base = [x sortedArrayUsingSelector:@selector(compare:)][2];
        NSNumber *candidate = [y sortedArrayUsingSelector:@selector(compare:)][2];
        NSMutableDictionary *result = row(base.unsignedLongLongValue, candidate.unsignedLongLongValue).mutableCopy;
        result[@"rounds"] = sample;
        iris[key] = result;
    }
    NSDictionary *b = object(execute(dir, @"tb710fu-check"));
    if (!b) return nil;
    BOOL board = (delta(a,b) != nil);
    return @{@"schema":@1, @"type":@"synthetic-media-conversion", @"boardEvidence":@(board),
        @"kernel":a[@"kernel"] ?: NSNull.null, @"system":a[@"system"] ?: NSNull.null,
        @"start":a[@"timestamp"] ?: NSNull.null, @"end":b[@"timestamp"] ?: NSNull.null,
        @"perfBefore":a[@"perf"] ?: NSNull.null, @"perfAfter":b[@"perf"] ?: NSNull.null,
        @"camera":camera, @"iris":iris};
}

static void idleTest(void) {
    NSDictionary *row = @{@"Tb710fuPowerCycle":@20, @"Tb710fuNotifyUsbCount":@3,
        @"ExternalConnected":@NO, @"AppleRawExternalConnected":@NO, @"IsCharging":@NO,
        @"Tb710fuUsbInputStatus":@1, @"powerRole":@"disconnected", @"systemPercent":@80,
        @"gauge":@{@"RemainingCapacity":@4000, @"FullChargeCapacity":@5000, @"StateOfCharge":@80}};
    NSDictionary *a = @{@"schema":@1, @"boardEvidence":@YES, @"boot":NSUUID.UUID.UUIDString,
        @"kernel":NSUUID.UUID.UUIDString, @"power":@[row], @"powerMode":@0,
        @"timestamp":@"2026-01-01T00:00:00.000Z",
        @"clocks":@{@"continuousMs":@5000000000ull, @"awakeMs":@60000}};
    NSMutableDictionary *b = [a mutableCopy], *last = [row mutableCopy];
    b[@"timestamp"] = @"2026-01-01T02:00:00.000Z";
    b[@"clocks"] = @{@"continuousMs":@5007200000ull, @"awakeMs":@80000};
    b[@"power"] = @[last];
    assert(!idleInterval(a, b)); // stale battery cycle
    last[@"Tb710fuPowerCycle"] = @23;
    last[@"systemPercent"] = @77;
    last[@"gauge"] = @{@"RemainingCapacity":@3880, @"FullChargeCapacity":@5000, @"StateOfCharge":@78};
    NSDictionary *out = idleInterval(a, b);
    assert([out[@"reported_sleep_seconds"] isEqual:@7180] && [out[@"awake_seconds"] isEqual:@20]);
    assert(out[@"standby"] == NSNull.null);
    assert(out[@"sleepResidency"] == NSNull.null);
    assert(out[@"idleStats"] == NSNull.null);
    assert(out[@"penSleep"] == NSNull.null);
    NSDictionary *pen0 = @{@"v":@1, @"enabled":@1, @"ready":@1, @"active":@0, @"pending":@0, @"pen":@1,
        @"changes":@3, @"starts":@2, @"attempts":@2, @"missing":@0, @"rejected":@1, @"busy":@0,
        @"acquired":@1, @"released":@1, @"expired":@0, @"tickles":@3, @"last":@5, @"latency_us":@1700};
    NSMutableDictionary *pen1 = [pen0 mutableCopy];
    [pen1 addEntriesFromDictionary:@{@"starts":@3, @"attempts":@3, @"acquired":@2, @"active":@1, @"tickles":@5}];
    assert(penInterval(pen0, pen1)[@"settled"] == (__bridge id)kCFBooleanFalse);
    pen1[@"active"] = @0;
    assert(penInterval(pen0, pen1)[@"settled"] == (__bridge id)kCFBooleanFalse);
    pen1[@"released"] = @2;
    assert(penInterval(pen0, pen1)[@"settled"] == (__bridge id)kCFBooleanTrue &&
           [penInterval(pen0, pen1)[@"tickles"] isEqual:@2]);
    for (NSString *k in @[@"changes", @"enabled", @"ready", @"active", @"acquired", @"released"]) {
        id old = pen1[k];
        pen1[k] = [k isEqual:@"changes"] ? @5 : @YES;
        assert(!penInterval(pen0, pen1));
        pen1[k] = old;
    }
    pen1[@"attempts"] = @0;
    assert(!penInterval(pen0, pen1) && !penInterval(nil,pen1));
    assert(!penInterval(pen0, pen0)[@"last"]);
    puts("PASS pen sleep: matched holds, missed release, toggles, old endpoints and rollback");
    NSDictionary *stats = @{@"v":@1, @"csw":@4294967295ull, @"idle_filtered":@7, @"quantum_up":@0,
        @"initiated_rises":@3, @"lit_quiet_waits":@1, @"short_frame_tails":@6, @"cpu_dark_long":@0,
        @"cpu_dark_short":@0, @"sparse_samples":@12, @"display_rises":@2, @"gpu_dark":@0,
        @"burst_waits":@0, @"quiet_waits":@100, @"wifi_dark":@0, @"ssc_dark_long":@8, @"ssc_dark_retry":@0};
    NSMutableDictionary *left = [a mutableCopy], *next = [stats mutableCopy];
    left[@"idleStats"] = stats;
    next[@"csw"] = @4294967298ull;
    next[@"ssc_dark_long"] = @10;
    b[@"idleStats"] = next;
    NSDictionary *counts = idleInterval(left, b)[@"idleStats"];
    assert([counts[@"csw"] isEqual:@3] && [counts[@"ssc_dark_long"] isEqual:@2] &&
           [counts[@"display_rises"] isEqual:@0] && counts.count == 16);
    next[@"cdc_dark_waits"] = @33;
    assert(idleCounters(stats,next)[@"cdc_dark_waits"] == NSNull.null);
    NSMutableDictionary *usb = [stats mutableCopy];
    usb[@"cdc_dark_waits"] = @12;
    assert([idleCounters(usb,next)[@"cdc_dark_waits"] isEqual:@21]);
    usb[@"cdc_dark_waits"] = @(-1);
    assert(idleCounters(usb,next)[@"cdc_dark_waits"] == NSNull.null);
    for (NSString *name in stats) {
        if ([name isEqual:@"v"]) continue;
        assert([counts[name] unsignedLongLongValue] ==
               [next[name] unsignedLongLongValue] - [stats[name] unsignedLongLongValue]);
        assert(counts[name] != nil);
    }
    for (id invalid in @[@0, @YES, @4294967296ull, NSNull.null]) {
        next[@"quiet_waits"] = invalid;
        NSDictionary *partial = idleInterval(left, b);
        assert(partial[@"idleStats"] == NSNull.null && [partial[@"gauge_loss_mah"] isEqual:@120]);
    }
    NSDictionary *v2 = @{@"v":@2, @"csw":@4294967295ull, @"fast_up0":@0, @"fast_up1":@8,
        @"fast_up2":@2, @"fast_up3":@1, @"cpu_dark_long":@4, @"cpu_dark_short":@3, @"gpu_dark":@6,
        @"burst_waits":@0, @"quiet_waits":@100, @"wifi_dark":@0, @"ssc_dark":@8, @"cdc_dark_waits":@(-1)};
    NSMutableDictionary *later = [v2 mutableCopy];
    later[@"csw"] = @4294967298ull;
    later[@"fast_up2"] = @5;
    later[@"ssc_dark"] = @10;
    NSDictionary *v2Counts = idleCounters(v2, later);
    assert(v2Counts.count == 13 && [v2Counts[@"csw"] isEqual:@3] && [v2Counts[@"fast_up2"] isEqual:@3] &&
           [v2Counts[@"ssc_dark"] isEqual:@2] && v2Counts[@"cdc_dark_waits"] == NSNull.null);
    assert(!idleCounters(v2, stats) && !idleCounters(stats, v2));
    later[@"v"] = @3;
    assert(!idleCounters(later, later));
    later[@"v"] = @2;
    later[@"fast_up2"] = @1;
    assert(!idleCounters(v2, later));
    later[@"fast_up2"] = @4294967296ull;
    assert(!idleCounters(v2, later));
    [later removeObjectForKey:@"fast_up2"];
    assert(!idleCounters(v2, later));
    [b removeObjectForKey:@"idleStats"];
    NSMutableDictionary *p = [@{@"v":@1, @"off":@0, @"edges":@6, @"awake_ms":@60000, @"dark_ms":@9000,
        @"failures":@1, @"keep":@0, @"keep_changes":@4, @"ready":@1, @"requests":@3, @"will":@4,
        @"cancel":@2, @"entries":@1, @"restores":@1, @"powered":@1} mutableCopy];
    NSMutableDictionary *q = [p mutableCopy];
    [q addEntriesFromDictionary:@{@"edges":@8, @"awake_ms":@80000, @"dark_ms":@24000,
        @"requests":@4, @"will":@6, @"cancel":@3, @"entries":@2, @"restores":@2}];
    NSMutableDictionary *withPanel = [a mutableCopy];
    withPanel[@"standby"] = p;
    b[@"standby"] = q;
    NSDictionary *panel = idleInterval(withPanel,b)[@"standby"];
    assert(panel[@"pogo_dark_waits"] == NSNull.null);
    p[@"pogo_dark_waits"] = @4; q[@"pogo_dark_waits"] = @14;
    assert([idleInterval(withPanel,b)[@"standby"][@"pogo_dark_waits"] isEqual:@10]);
    assert([panel[@"dark_awake_seconds"] isEqual:@15] && [panel[@"lit_awake_seconds"] isEqual:@5] &&
           [panel[@"cancel"] isEqual:@1] && [panel[@"will"] isEqual:@2] && [panel[@"entries"] isEqual:@1]);
    NSDictionary *badPanel = @{@"v":@2, @"off":@1, @"edges":@6, @"awake_ms":@90000, @"dark_ms":@30000,
                              @"failures":@2, @"keep":@1, @"ready":@YES, @"restores":@0, @"powered":NSNull.null};
    for (NSString *key in badPanel) {
        id old = q[key];
        q[key] = badPanel[key];
        assert(idleInterval(withPanel, b)[@"standby"] == NSNull.null);
        q[key] = old;
    }
    q[@"entries"] = @4; q[@"restores"] = @4;
    NSMutableDictionary *r0 = [@{@"res_v":@1, @"res_cycles":@1, @"res_armed":@0, @"res_valid":@1,
        @"res_ms":@1000, @"apss_ok":@1, @"apss_ms":@500, @"adsp_ok":@1, @"adsp_ms":@0,
        @"aosd_ok":@0, @"aosd_ms":@0, @"cxsd_ok":@1, @"cxsd_ms":@100, @"ddr_ok":@1, @"ddr_ms":@10} mutableCopy];
    NSMutableDictionary *r1 = [@{@"res_v":@1, @"res_cycles":@4, @"res_armed":@2, @"res_valid":@4,
        @"res_ms":@3601000, @"apss_ok":@4, @"apss_ms":@3600501, @"adsp_ok":@4, @"adsp_ms":@0,
        @"aosd_ok":@3, @"aosd_ms":@0, @"cxsd_ok":@4, @"cxsd_ms":@1800100, @"ddr_ok":@4, @"ddr_ms":@900010} mutableCopy];
    withPanel[@"sleepResidency"] = r0;
    b[@"sleepResidency"] = r1;
    NSDictionary *sr = idleInterval(withPanel, b)[@"sleepResidency"];
    assert(sr.count == 9 && sr[@"psci"] == NSNull.null && [sr[@"cycles"] isEqual:@3] && [sr[@"armed"] isEqual:@2] &&
           [sr[@"window_ms"] isEqual:@3600000] && [sr[@"apss_ms"] isEqual:@3600001] &&
           [sr[@"adsp_ms"] isEqual:@0] && [sr[@"aosd_ms"] isEqual:@0] &&
           [sr[@"cxsd_ms"] isEqual:@1800000] && [sr[@"ddr_ms"] isEqual:@900000]);
    r0[@"psci"] = @{@"att":@0, @"pd":@0, @"inl":@0, @"err":@0, @"tickref":@1};
    r1[@"psci"] = @{@"att":@4, @"pd":@0, @"inl":@4, @"err":@1, @"tickref":@2};
    NSDictionary *psci = idleInterval(withPanel, b)[@"sleepResidency"][@"psci"];
    assert([psci[@"attempts"] isEqual:@4] && [psci[@"inline_returns"] isEqual:@4] &&
           [psci[@"reset_wakes"] isEqual:@0] && [psci[@"errors"] isEqual:@1] && [psci[@"tick_refused"] isEqual:@1]);
    r1[@"psci"] = @{@"att":@4, @"pd":@1, @"inl":@4, @"err":@1, @"tickref":@2};
    assert(idleInterval(withPanel, b)[@"sleepResidency"][@"psci"] == NSNull.null);
    q[@"restores"] = @3;
    assert(idleInterval(withPanel, b)[@"sleepResidency"] == NSNull.null);
    q[@"restores"] = @4;
    r1[@"res_armed"] = @0;
    assert([idleInterval(withPanel, b)[@"sleepResidency"][@"armed"] isEqual:@0]);
    r1[@"res_armed"] = @2;
    NSMutableDictionary *badCh = [r1 mutableCopy];
    [badCh removeObjectForKey:@"ddr_ms"];
    badCh[@"cxsd_ms"] = @50; badCh[@"aosd_ok"] = @2; badCh[@"apss_ms"] = @3600502; badCh[@"adsp_ms"] = @YES;
    b[@"sleepResidency"] = badCh;
    NSDictionary *chOut = idleInterval(withPanel, b);
    assert([chOut[@"gauge_loss_mah"] isEqual:@120] && [chOut[@"sleepResidency"][@"cycles"] isEqual:@3]);
    for (NSString *k in @[@"apss_ms", @"adsp_ms", @"aosd_ms", @"cxsd_ms", @"ddr_ms"])
        assert(chOut[@"sleepResidency"][k] == NSNull.null);
    b[@"sleepResidency"] = r1;
    r0[@"adsp_ok"] = @2; r1[@"adsp_ok"] = @5;
    assert(idleInterval(withPanel, b)[@"sleepResidency"][@"adsp_ms"] == NSNull.null &&
           [idleInterval(withPanel, b)[@"sleepResidency"][@"cxsd_ms"] isEqual:@1800000]);
    r0[@"adsp_ok"] = @1; r1[@"adsp_ok"] = @4;
    NSDictionary *badRes = @{@"res_v":@2, @"res_cycles":@3, @"res_armed":@4, @"res_valid":@3, @"res_ms":@1000};
    for (NSString *key in badRes) {
        id old = r1[key];
        r1[key] = badRes[key];
        NSDictionary *partial = idleInterval(withPanel, b);
        assert(partial[@"sleepResidency"] == NSNull.null && [partial[@"gauge_loss_mah"] isEqual:@120]);
        r1[key] = old;
    }
    for (id badMs in @[@999, @7201001, @YES, @12345.5, NSNull.null]) {
        r1[@"res_ms"] = badMs;
        NSDictionary *partial = idleInterval(withPanel, b);
        assert(partial[@"sleepResidency"] == NSNull.null && [partial[@"gauge_loss_mah"] isEqual:@120]);
    }
    r1[@"res_ms"] = @3601000;
    r0[@"res_cycles"] = @0; r1[@"res_cycles"] = @3; r0[@"res_valid"] = @0; r1[@"res_valid"] = @3;
    assert(idleInterval(withPanel, b)[@"sleepResidency"] == NSNull.null); // misaligned with standby entries
    r0[@"res_cycles"] = @1; r1[@"res_cycles"] = @1; r0[@"res_valid"] = @1; r1[@"res_valid"] = @1;
    r1[@"res_armed"] = @0; q[@"entries"] = @1;
    assert(idleInterval(withPanel, b)[@"sleepResidency"] == NSNull.null); // no completed cycle
    q[@"entries"] = @4; r1[@"res_cycles"] = @4; r1[@"res_valid"] = @4;
    r0[@"res_armed"] = @2; r1[@"res_armed"] = @5;
    assert(idleInterval(withPanel, b)[@"sleepResidency"] == NSNull.null); // endpoint armed > cycles
    r0[@"res_armed"] = @0; r1[@"res_armed"] = @2;
    [b removeObjectForKey:@"sleepResidency"];
    NSDictionary *crossed = idleInterval(withPanel, b);
    assert(crossed[@"sleepResidency"] == NSNull.null && [crossed[@"gauge_loss_mah"] isEqual:@120]);
    b[@"sleepResidency"] = r1;
    [b removeObjectForKey:@"standby"];
    NSDictionary *noStandby = idleInterval(withPanel, b);
    assert(noStandby[@"sleepResidency"] == NSNull.null && [noStandby[@"gauge_loss_mah"] isEqual:@120]);
    [b removeObjectForKey:@"sleepResidency"];
    puts("PASS sleep residency: multi-cycle, zero/rounding, per-channel and whole-group rejection");
    assert([out[@"gauge_loss_mah"] isEqual:@120] && [out[@"seconds"] isEqual:@7200] &&
           [out[@"gauge_seconds"] isEqual:@7200] && [out[@"interval_mah_per_hour"] isEqual:@60]);
    assert([out[@"gauge_loss_points"] isEqual:@2] && [out[@"system_percent_end"] isEqual:@77]);
    assert(out[@"sample_age_start_ms"] == NSNull.null && out[@"sample_age_end_ms"] == NSNull.null);
    NSMutableDictionary *first = [row mutableCopy], *stamped = [a mutableCopy];
    stamped[@"power"] = @[first];
    first[@"Tb710fuPowerSampleContinuousMs"] = @4999995000ull;
    first[@"Tb710fuPowerSampleAwakeMs"] = @55000;
    assert(!idleInterval(stamped, b));
    last[@"Tb710fuPowerSampleContinuousMs"] = @5007196000ull;
    assert(!idleInterval(stamped, b));
    last[@"Tb710fuPowerSampleAwakeMs"] = @76000;
    NSDictionary *fresh = idleInterval(stamped, b);
    assert([fresh[@"sample_age_start_ms"] isEqual:@5000] && [fresh[@"sample_age_end_ms"] isEqual:@4000]);
    assert([fresh[@"seconds"] isEqual:@7200] && [fresh[@"gauge_seconds"] isEqual:@7201]);
    assert(fabs([fresh[@"interval_mah_per_hour"] doubleValue] - 120.0 * 3600.0 / 7201.0) < 1e-9);
    first[@"Tb710fuPowerSampleContinuousMs"] = @4999940000ull;
    first[@"Tb710fuPowerSampleAwakeMs"] = @0;
    last[@"Tb710fuPowerSampleContinuousMs"] = @5007200000ull;
    last[@"Tb710fuPowerSampleAwakeMs"] = @80000;
    NSDictionary *longer = idleInterval(stamped, b);
    assert([longer[@"sample_age_start_ms"] isEqual:@60000] && [longer[@"sample_age_end_ms"] isEqual:@0]);
    assert([longer[@"seconds"] isEqual:@7200] && [longer[@"gauge_seconds"] isEqual:@7260]);
    assert(fabs([longer[@"interval_mah_per_hour"] doubleValue] - 120.0 * 3600.0 / 7260.0) < 1e-9);
    NSMutableDictionary *bLong = [b mutableCopy];
    bLong[@"clocks"] = @{@"continuousMs":@5007200000ull, @"awakeMs":@140000};
    first[@"Tb710fuPowerSampleContinuousMs"] = @5000000000ull;
    first[@"Tb710fuPowerSampleAwakeMs"] = @60000;
    last[@"Tb710fuPowerSampleContinuousMs"] = @5007140000ull;
    last[@"Tb710fuPowerSampleAwakeMs"] = @80000;
    NSDictionary *shorter = idleInterval(stamped, bLong);
    assert([shorter[@"sample_age_start_ms"] isEqual:@0] && [shorter[@"sample_age_end_ms"] isEqual:@60000]);
    assert([shorter[@"seconds"] isEqual:@7200] && [shorter[@"gauge_seconds"] isEqual:@7140]);
    assert(fabs([shorter[@"interval_mah_per_hour"] doubleValue] - 120.0 * 3600.0 / 7140.0) < 1e-9);
    first[@"Tb710fuPowerSampleContinuousMs"] = @4999995000ull;
    first[@"Tb710fuPowerSampleAwakeMs"] = @55000;
    last[@"Tb710fuPowerSampleContinuousMs"] = @5007196000ull;
    last[@"Tb710fuPowerSampleAwakeMs"] = @79000;
    assert(!idleInterval(stamped, b)); // last gauge was published before a short sleep
    last[@"Tb710fuPowerSampleAwakeMs"] = @76000;
    for (id bad in @[@0, @5007200001ull, @5007000000ull, @YES, NSNull.null]) {
        last[@"Tb710fuPowerSampleContinuousMs"] = bad;
        assert(!idleInterval(stamped, b));
    }
    NSMutableDictionary *bShort = [b mutableCopy];
    bShort[@"timestamp"] = @"2026-01-01T00:01:00.000Z";
    bShort[@"clocks"] = @{@"continuousMs":@5000060000ull, @"awakeMs":@120000};
    first[@"Tb710fuPowerSampleContinuousMs"] = @4999990000ull;
    first[@"Tb710fuPowerSampleAwakeMs"] = @50000;
    last[@"Tb710fuPowerSampleContinuousMs"] = @4999990000ull;
    last[@"Tb710fuPowerSampleAwakeMs"] = @50000;
    assert(!idleInterval(stamped, bShort)); // non-advancing stamp (s1 == s0)
    last[@"Tb710fuPowerSampleContinuousMs"] = @4999989000ull;
    last[@"Tb710fuPowerSampleAwakeMs"] = @49000;
    assert(!idleInterval(stamped, bShort)); // reversed stamp (s1 < s0)
    [last removeObjectForKey:@"Tb710fuPowerSampleContinuousMs"];
    [last removeObjectForKey:@"Tb710fuPowerSampleAwakeMs"];
    for (NSString *k in @[@"ExternalConnected", @"AppleRawExternalConnected", @"IsCharging"]) {
        last[k] = @YES;
        assert(!idleInterval(a, b));
        last[k] = @NO;
    }
    last[@"batteryNetMw"] = @1150; assert(!idleInterval(a, b));
    last[@"batteryNetMw"] = @(-250);
    last[@"powerRole"] = @"source"; assert(!idleInterval(a, b));
    last[@"powerRole"] = @"disconnected";
    last[@"Tb710fuNotifyUsbCount"] = @4; assert(!idleInterval(a, b));
    last[@"Tb710fuNotifyUsbCount"] = @3;
    last[@"Tb710fuUsbInputStatus"] = @6; assert(!idleInterval(a, b));
    last[@"Tb710fuUsbInputStatus"] = @0; // UCSI proves a disconnect
    last[@"gauge"] = @{@"StateOfCharge":@0};
    last[@"AppleRawCurrentCapacity"] = @3800;
    out = idleInterval(a, b);
    assert(out[@"gauge_loss_mah"] == NSNull.null && [out[@"gauge_seconds"] isEqual:@7200] &&
           [out[@"gauge_loss_points"] isEqual:@80]);
    last[@"gauge"] = row[@"gauge"];
    assert(idleInterval(a, b)[@"interval_mah_per_hour"] == NSNull.null);
    for (NSString *key in @[@"boot", @"kernel", @"powerMode", @"boardEvidence", @"clocks", @"power"]) {
        NSMutableDictionary *bad = [b mutableCopy];
        bad[key] = NSNull.null;
        assert(!idleInterval(a, bad));
    }
    b[@"clocks"] = @{@"continuousMs":@5007200000ull, @"awakeMs":@7260000};
    assert([idleInterval(a, b)[@"reported_sleep_seconds"] isEqual:@0]);
    b[@"timestamp"] = @"2026-01-01T03:00:00.000Z";
    assert(!idleInterval(a, b));
    puts("PASS same-boot battery intervals, awake time, USB changes, stale readings and clock drift");
}

static void selfTest(void) {
    idleTest();
    NSDictionary *a = @{@"schema":@1, @"boardEvidence":@YES, @"boot":NSUUID.UUID.UUIDString,
        @"kernel":NSUUID.UUID.UUIDString, @"timestamp":@"2026-01-01T00:00:00Z",
        @"touch":@{@"frames":@4, @"contacts":@1, @"cancelled":@UINT32_MAX},
        @"stylus":@{@"first_64":@4, @"raw_64":@42, @"zero_buttons":@2},
        @"panel":@{@"direct":@77, @"rotated":@4},
        @"awdl":@{@"ctrl_ok":@1, @"starts":@2},
        @"dp":@{@"gen":@1, @"frames":@2, @"route":@1, @"ctrl":@1, @"done":@3},
        @"h4":@{@"boot":@0, @"open":@1, @"opens":@3, @"paced":@2}};
    NSMutableDictionary *b = object([NSJSONSerialization dataWithJSONObject:a options:0 error:NULL]).mutableCopy;
    assert(!delta(a,b));
    b[@"timestamp"] = @"2026-01-01T00:00:05Z";
    b[@"touch"] = @{@"frames":@8, @"contacts":@YES, @"cancelled":@1};
    b[@"stylus"] = @{@"first_64":@5, @"raw_64":@48, @"zero_buttons":@0};
    b[@"h4"] = @{@"boot":@0, @"open":@1, @"opens":@4, @"paced":@8};
    b[@"panel"] = @{@"direct":@101, @"rotated":@9, @"partial":@2};
    b[@"awdl"] = @{@"ctrl_ok":@3, @"starts":@2};
    NSDictionary *d = delta(a,b)[@"delta"];
    assert([d[@"panel"][@"direct"] isEqual:@24] && [d[@"panel"][@"rotated"] isEqual:@5]);
    assert(d[@"panel"][@"partial"] == NSNull.null);
    assert([d[@"awdl"][@"ctrl_ok"] isEqual:@2] && [d[@"awdl"][@"starts"] isEqual:@0]);
    assert(!delta(b,a));
    assert([d[@"touch"][@"frames"] isEqual:@4]);
    assert(d[@"touch"][@"contacts"] == NSNull.null && d[@"touch"][@"cancelled"] == NSNull.null);
    assert([d[@"dp"][@"frames"] isEqual:@0] && [d[@"dp"][@"done"] isEqual:@0]);
    assert([d[@"h4"][@"opens"] isEqual:@1] && d[@"h4"][@"paced"] == NSNull.null);
    assert(d[@"stylus"][@"frames"] == NSNull.null);
    assert([d[@"stylus"][@"first_64"] isEqual:@1] && [d[@"stylus"][@"raw_64"] isEqual:@6]);
    assert(d[@"stylus"][@"zero_buttons"] == NSNull.null);
    b[@"dp"] = @{@"gen":@2, @"frames":@4, @"done":@8};
    assert(delta(a,b)[@"delta"][@"dp"][@"frames"] == NSNull.null);
    b[@"dp"] = @{@"gen":@1, @"frames":@4, @"route":@0, @"ctrl":@1, @"done":@8};
    assert(delta(a,b)[@"delta"][@"dp"][@"done"] == NSNull.null);
    for (NSString *key in @[@"boot", @"kernel", @"schema", @"boardEvidence", @"timestamp"]) {
        id orig = b[key];
        b[key] = NSNull.null;
        assert(!delta(a,b));
        b[key] = NSUUID.UUID.UUIDString;
        assert(!delta(a,b));
        b[key] = orig;
    }
    b[@"boardEvidence"] = @1;
    assert(!delta(a,b));
    assert(!counter(@{@"x":@(-1)}, @"x") && !counter(@{@"x":@1.1}, @"x"));
    assert(!counter(@{@"x":@4294967296LL}, @"x"));
    NSMutableDictionary *pairs = [NSMutableDictionary dictionary];
    NSString *img = @"front source=2104x1560 baseline_ns=9000 new_ns=3000\nrear source=2080x1170 baseline_ns=8000 new_ns=2000\n";
    assert(ingest([img dataUsingEncoding:NSUTF8StringEncoding], YES, nil, pairs));
    assert([pairs[@"rear"][@"time_saved_percent"] isEqual:@75]);
    NSString *duplicate = [img stringByAppendingString:img];
    assert(!ingest([duplicate dataUsingEncoding:NSUTF8StringEncoding], YES, nil, pairs));
    assert(!ingest([@"junk" dataUsingEncoding:NSUTF8StringEncoding], YES, nil, pairs));
    NSMutableString *m = [NSMutableString string];
    for (NSString *name in names()) [m appendFormat:@"%@ 123 ns check abcd\n", name];
    NSString *incomplete = [m substringFromIndex:NSMaxRange([m rangeOfString:@"\n"])];
    assert(!ingest([incomplete dataUsingEncoding:NSUTF8StringEncoding], NO, @"before", [NSMutableDictionary dictionary]));
    assert(ingest([m dataUsingEncoding:NSUTF8StringEncoding], NO, @"before", pairs));
    NSString *bad = [m stringByReplacingOccurrencesOfString:@"abcd" withString:@"abcd0"];
    assert(!ingest([bad dataUsingEncoding:NSUTF8StringEncoding], NO, @"after", pairs));
    puts("PASS timestamps, identity, missing data, resets, result groups, checksums");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--self-test")) { selfTest(); return 0; }
        NSDictionary *out = nil;
        if (argc == 2 && !strcmp(argv[1], "--bench")) {
            out = bench();
            if (!out) fprintf(stderr, "Check the helper binaries, validation results and paired checksums.\n");
        } else if (argc == 4 && !strcmp(argv[1], "--delta")) {
            out = delta(readJSON([NSString stringWithUTF8String:argv[2]]),
                        readJSON([NSString stringWithUTF8String:argv[3]]));
            if (!out) fprintf(stderr, "Expected two ordered captures of the same TB710FU boot and kernel.\n");
        } else if (argc == 4 && !strcmp(argv[1], "--idle")) {
            out = idleInterval(readJSON([NSString stringWithUTF8String:argv[2]]),
                               readJSON([NSString stringWithUTF8String:argv[3]]));
            if (!out) fprintf(stderr, "Need two fresh --power samples from one battery-only boot. "
                "Check clocks, power mode, USB events and gauge fields.\n");
        } else {
            fprintf(stderr, "Usage: tb710fu-compare --bench | --delta BEFORE AFTER | --idle BEFORE AFTER | --self-test\n");
            return 2;
        }
        if (!out) return 1;
        NSData *bytes = [NSJSONSerialization dataWithJSONObject:out
            options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL];
        if (!bytes || fwrite(bytes.bytes, 1, bytes.length, stdout) != bytes.length || putchar('\n') == EOF) return 1;
        return 0;
    }
}
