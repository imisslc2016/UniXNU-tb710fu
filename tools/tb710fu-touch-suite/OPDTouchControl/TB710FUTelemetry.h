// SPDX-License-Identifier: BSD-2-Clause-Patent
// Small, host-testable translators for the TB710FU sysctl and power contracts.
#pragma once
#import "OPDTelemetryBridge.h"
#import "../TB710FUPower.h"
#include <mach/processor_info.h>

struct TBCpuTicks {
    uint64_t busy, total;
};

// Mach provides 32-bit counters in an integer_t array. Compute each
// delta modulo 2^32 and only then widen for the per-core and total sums.
static inline TBCpuTicks tbCpuTicks(const integer_t *current, const integer_t *previous) {
    const auto elapsed = [&](int state) -> uint64_t {
        const uint32_t start = previous ? static_cast<uint32_t>(previous[state]) : 0;
        return static_cast<uint32_t>(current[state]) - start;
    };
    const uint64_t busy = elapsed(CPU_STATE_USER) + elapsed(CPU_STATE_SYSTEM) + elapsed(CPU_STATE_NICE);
    return {busy, busy + elapsed(CPU_STATE_IDLE)};
}

static void readTbPower(OPDCoreTelemetrySample *s, NSDictionary *d) {
    s.batValid = d[@"CurrentCapacity"] != nil;
    s.socPct = [d[@"CurrentCapacity"] unsignedIntValue];
    s.batTempC = [d[@"Temperature"] doubleValue] / 100.0;
    s.tbBatTempValid = d[@"Temperature"] && s.batTempC > -30 && s.batTempC < 100;
    const TbPowerSample p = tbPowerSample(d);
    s.usbOnline = p.plugged;
    s.vbatMv = p.batteryMv;
    s.ibatMa = p.batteryMa;
    s.batteryPowerValid = p.batteryValid;
    s.powerMw = (int32_t)p.batteryMw;
    s.dischg = p.batteryValid && p.batteryMa < 0;
    s.batteryCharging = p.charging;
    s.vbusMv = p.inputMv;
    s.ibusMa = p.inputMa;
    s.usbInputPowerValid = p.usbValid;
    s.usbBelowBattery = p.usbBelowBattery;
    s.tbUsbMaxMa = p.maxMa;
    s.tbContractValid = p.requestValid;
    s.tbRequestMv = p.requestedMv;
    s.tbRequestMa = p.requestedMa;
    s.tbRequestMw = (int32_t)p.requestedMw;
    if (!p.plugged) {
        s.tbUsbType = p.source ? @"正在对外供电" : (d[@"ExternalConnected"] ? @"未接电源" : @"供电状态未知");
        return;
    }
    if (p.requestValid) {
        s.tbUsbType = p.pps ? @"PD PPS" : @"PD 固定档";
        return;
    }
    int type = [d[@"Tb710fuUsbRealType"] intValue];
    if (type <= 0) type = [d[@"Tb710fuUsbAdapterType"] intValue];
    NSString *name = @{@1:@"SDP", @2:@"DCP", @3:@"CDP", @4:@"ACA", @5:@"USB-C",
                       @6:@"PD", @7:@"PD DRP", @8:@"PD PPS", @9:@"BrickID",
                       @128:@"HVDCP", @129:@"HVDCP 3", @130:@"HVDCP 3.5"}[@(type)];
    s.tbUsbType = name ? [@"固件识别 " stringByAppendingString:name] :
                  (p.connectedPD ? @"已连接 PD，档位未知" : @"协议未知");
}

static NSDictionary<NSString *, NSString *> *tbFields(NSString *line) {
    NSMutableDictionary *fields = [NSMutableDictionary dictionary];
    for (NSString *token in [line componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
        NSRange split = [token rangeOfString:@"="];
        if (split.location == NSNotFound || !split.location || NSMaxRange(split) == token.length) continue;
        fields[[token substringToIndex:split.location]] = [token substringFromIndex:NSMaxRange(split)];
    }
    return fields;
}

static NSString *tbPenSummary(NSString *line) {
    NSDictionary<NSString *, NSString *> *p = tbFields(line);
    if ([p[@"enabled"] isEqual:@"0"]) return @"已关闭";
    if (![p[@"enabled"] isEqual:@"1"]) return @"暂无笔状态";
    if ([p[@"pending"] isEqual:@"1"]) return @"正在等待控制器应答";
    if ([p[@"ack"] isEqual:@"0"]) return [NSString stringWithFormat:@"设置未确认（%@）", p[@"rc"] ?: @"未知"];
    if (![p[@"hid_ready"] isEqual:@"1"]) return @"等待笔 HID 设备";
    NSString *state = [p[@"ack"] isEqual:@"1"] ? @"设置已确认" : @"等待设置确认";
    if (![p[@"in_range"] isEqual:@"1"] || !p[@"age_ms"] || p[@"age_ms"].intValue < 0 ||
        p[@"age_ms"].intValue >= 40)
        return [NSString stringWithFormat:@"%@ · 当前未检测到笔 · %@ 次采样", state, p[@"samples"] ?: @"—"];
    return [NSString stringWithFormat:@"%@ · 侧键 %@", [p[@"tip"] isEqual:@"1"] ? @"落笔" : @"悬停",
            p[@"buttons"] ?: @"—"];
}

static void readTbPerformance(OPDCoreTelemetrySample *s, NSString *line) {
    NSDictionary<NSString *, NSString *> *p = tbFields(line);
    s.tbModeText = @"等待调频数据";
    s.tbDomainVotes = @[];
    if (![p[@"v"] isEqual:@"1"] || !p[@"age_ms"] || p[@"age_ms"].intValue < 0 ||
        p[@"age_ms"].intValue > 2500) return;
    int mode = p[@"mode"].intValue;
    if (p[@"mode"] && mode >= 0 && mode <= 2)
        s.tbModeText = @[@"自动", @"低功耗", @"高性能"][(NSUInteger)mode];
    if (p[@"d0"] && p[@"d1"] && p[@"d2"] && p[@"d3"]) {
        s.freqGovOn = YES;
        s.tbDomainVotes = @[@(p[@"d0"].intValue), @(p[@"d1"].intValue),
                            @(p[@"d2"].intValue), @(p[@"d3"].intValue)];
        s.cpuPerfMhz = p[@"d3"].intValue;
        s.cpuPrimeMhz = p[@"d2"].intValue;
        s.tbL3Mhz = p[@"l3"].intValue;
        s.tbGovernorDeciC = p[@"governor_dc"].intValue;
        s.tbTaperPm = p[@"taper_pm"].intValue;
    }
    const int busy = p[@"gpu_pct"].intValue;
    if ([p[@"gpu_valid"] isEqual:@"1"] && p[@"gpu_mhz"].intValue > 0 && p[@"gpu_pct"] && busy >= 0 && busy <= 100) {
        s.gpuUp = YES;
        s.gpuBusyPct = (uint8_t)busy;
        s.gpuMhz = p[@"gpu_mhz"].intValue;
        s.tbGpuDeciC = p[@"gpu_dc"].intValue;
    }
}
