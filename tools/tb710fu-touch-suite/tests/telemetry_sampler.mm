// SPDX-License-Identifier: BSD-2-Clause-Patent
// Measure our own Mach name only. Run in a separate process with no timers.
#import "../OPDTouchControl/OPDTelemetryBridge.h"
#include <mach/mach.h>
#include <cassert>
#include <cmath>
#include <cstdio>

@interface OPDTelemetryBridge (SamplerTest)
- (NSArray<NSNumber *> *)sampleCpuUsageWithTotal:(double *)outTotal;
- (void)onSleepOrResign:(NSNotification *)note;
@end

static mach_port_urefs_t refs(host_t host) {
    mach_port_urefs_t count = 0;
    assert(mach_port_get_refs(mach_task_self(), host, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS);
    return count;
}

static void sample(OPDTelemetryBridge *bridge) {
    @autoreleasepool {
        double total = -1;
        NSArray<NSNumber *> *usage = [bridge sampleCpuUsageWithTotal:&total];
        assert(usage.count && std::isfinite(total) && total >= 0 && total <= 1);
        for (NSNumber *x in usage)
            assert(std::isfinite(x.doubleValue) && x.doubleValue >= 0 && x.doubleValue <= 1);
    }
}

int main() {
    @autoreleasepool {
        host_t host = mach_host_self();
        assert(MACH_PORT_VALID(host));
        @autoreleasepool { sample([OPDTelemetryBridge new]); } // warm AppKit
        const auto baseline = refs(host);
        for (int pass = 0; pass < 3; ++pass) {
            @autoreleasepool {
                OPDTelemetryBridge *bridge = [OPDTelemetryBridge new];
                for (int j = 0; j < 512; ++j) sample(bridge);
                assert(refs(host) == baseline + 1);
                [bridge stopPolling];
                [bridge stopPolling];
                assert(refs(host) == baseline);
                sample(bridge);
                [bridge onSleepOrResign:[NSNotification notificationWithName:@"sleep" object:nil]];
                assert(refs(host) == baseline);
                sample(bridge); // dealloc releases the last remaining right
            }
            assert(refs(host) == baseline);
        }
        assert(mach_port_deallocate(mach_task_self(), host) == KERN_SUCCESS);
        puts("PASS CPU sampler: one host reference during polling, none after stop, sleep or teardown");
    }
}
