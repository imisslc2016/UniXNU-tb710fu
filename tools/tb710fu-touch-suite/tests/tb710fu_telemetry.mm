// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../OPDTouchControl/TB710FUTelemetry.h"
#include <cassert>
#include <cstdio>
@implementation OPDCoreTelemetrySample @end

int main() {
    @autoreleasepool {
        integer_t first[CPU_STATE_MAX] = {}, second[CPU_STATE_MAX] = {};
        first[CPU_STATE_USER] = INT32_MAX;
        first[CPU_STATE_SYSTEM] = -2;
        first[CPU_STATE_IDLE] = -4;
        second[CPU_STATE_USER] = INT32_MIN;
        second[CPU_STATE_SYSTEM] = 1;
        second[CPU_STATE_IDLE] = 2;
        second[CPU_STATE_NICE] = 2;
        const auto absolute = tbCpuTicks(first, nullptr);
        assert(absolute.busy == uint64_t(INT32_MAX) + UINT32_MAX - 1);
        assert(absolute.total == absolute.busy + UINT32_MAX - 3);
        const auto delta = tbCpuTicks(second, first);
        assert(delta.busy == 6 && delta.total == 12);
        assert(tbCpuTicks(second, second).total == 0);
        NSMutableDictionary *d = [@{ @"Voltage":@4000, @"InstantAmperage":@4294966796u,
            @"Tb710fuBatteryPowerValid":@YES, @"ExternalConnected":@YES, @"IsCharging":@YES,
            @"Tb710fuUsbRealType":@8, @"Tb710fuUsbInputVoltageMv":@8900,
            @"Tb710fuUsbInputCurrentMa":@2000, @"Tb710fuUsbInputPowerValid":@YES,
            @"Tb710fuUcsiStatusValid":@YES, @"Tb710fuUcsiStatus":@0x400b0800,
            @"Tb710fuUcsiSourcePDO":@0xc0dc213c, @"Tb710fuUcsiRDO":@0x1003843c,
            @"Tb710fuUsbPdPps":@YES, @"Tb710fuUsbPdRequestMv":@9000,
            @"Tb710fuUsbPdRequestMa":@3000, @"Tb710fuUsbPdRequestMw":@27000 } mutableCopy];
        auto sample = ^OPDCoreTelemetrySample *{
            OPDCoreTelemetrySample *s = [OPDCoreTelemetrySample new];
            readTbPower(s, d);
            return s;
        };
        OPDCoreTelemetrySample *s = sample();
        assert(s.ibatMa == -500 && !s.batteryCharging && s.powerMw == -2000);
        assert(s.usbInputPowerValid && s.vbusMv * s.ibusMa / 1000 == 17800);
        assert(s.tbContractValid && s.tbRequestMw == 27000 && [s.tbUsbType isEqual:@"PD PPS"]);
        NSMutableDictionary *control = [d mutableCopy];
        [d addEntriesFromDictionary:@{@"Voltage":@4427, @"InstantAmperage":@2403, @"Tb710fuUsbInputStatus":@6,
            @"Tb710fuUsbInputVoltageMv":@9276, @"Tb710fuUsbInputCurrentMa":@444}];
        s = sample();
        assert(s.usbBelowBattery && !s.usbInputPowerValid && s.powerMw == 10638 && s.ibusMa == 444);
        assert(s.tbContractValid && s.tbRequestMw == 27000); // separate firmware channel
        d[@"InstantAmperage"] = @0;
        s = sample();
        assert(!s.usbBelowBattery && s.usbInputPowerValid && s.vbusMv * s.ibusMa / 1000 == 4118);
        d[@"Tb710fuUsbInputStatus"] = @5;
        assert(!sample().usbInputPowerValid);
        d[@"Tb710fuUsbInputStatus"] = @6;
        d[@"Tb710fuBatteryPowerValid"] = @NO;
        d[@"InstantAmperage"] = @2403;
        s = sample();
        assert(!s.usbBelowBattery && !s.batteryPowerValid && s.usbInputPowerValid);
        [d setDictionary:control];
        d[@"Tb710fuUcsiPdoQuarantined"] = @YES;
        assert(!sample().tbContractValid);
        d[@"Tb710fuUcsiPdoQuarantined"] = @NO;
        d[@"Tb710fuUcsiStatus"] = @0x401b0800;
        assert(!sample().tbContractValid && !sample().usbInputPowerValid && !sample().usbOnline);
        d[@"Tb710fuUcsiStatus"] = @0x400b0800;
        d[@"Tb710fuUsbPdPps"] = @NO;
        assert(!sample().tbContractValid); // fixed indication with a stale PPS pair
        d[@"Tb710fuUcsiSourcePDO"] = @0x2d12c;
        d[@"Tb710fuUcsiRDO"] = @0x1004b12c;
        d[@"InstantAmperage"] = @1000;
        s = sample();
        assert(s.batteryCharging && s.powerMw == 4000 && [s.tbUsbType isEqual:@"PD 固定档"]);
        d[@"Tb710fuUsbPdRequestMw"] = @15000;
        d[@"Tb710fuUsbInputPowerValid"] = @NO;
        d[@"Tb710fuBatteryPowerValid"] = @NO;
        s = sample();
        assert(!s.tbContractValid && !s.usbInputPowerValid && !s.batteryPowerValid && !s.batteryCharging);
        assert([s.tbUsbType isEqual:@"固件识别 PD PPS"]);
        d[@"Tb710fuUsbRealType"] = @128;
        assert([sample().tbUsbType isEqual:@"固件识别 HVDCP"]);
        d[@"ExternalConnected"] = @NO;
        d[@"Tb710fuUsbPdRequestMw"] = @27000;
        assert(!sample().tbContractValid);
        d[@"ExternalConnected"] = @YES;
        d[@"Tb710fuUsbCurrentMaxUa"] = @3000000;
        d[@"Tb710fuUsbInputCurrentMa"] = @0;
        d[@"Tb710fuUsbInputPowerValid"] = @YES;
        d[@"Tb710fuUcsiRDO"] = @0x6301f43c;
        [d removeObjectForKey:@"Tb710fuUcsiSourcePDO"];
        [d removeObjectForKey:@"Tb710fuUsbRealType"];
        s = sample();
        assert(!s.tbContractValid && !s.usbInputPowerValid && s.tbUsbMaxMa == 3000);
        assert([s.tbUsbType containsString:@"档位未知"]);
        d[@"Tb710fuUsbCurrentMaxUa"] = @4294967295u;
        assert(sample().tbUsbMaxMa == 0);
        NSString *pen = @"enabled=1 ack=1 hid_ready=1 in_range=1 tip=1 age_ms=11 buttons=3 battery_source=nvt battery=87";
        assert([tbPenSummary(pen) containsString:@"落笔"] && ![tbPenSummary(pen) containsString:@"87"]);
        assert([tbPenSummary([pen stringByAppendingString:@" age_ms=40"]) containsString:@"未检测到"]);
        assert([tbPenSummary([pen stringByAppendingString:@" battery=unknown"]) isEqual:tbPenSummary(pen)]);
        assert([tbPenSummary(@"enabled=1 ack=1 hid_ready=1 in_range=0") containsString:@"未检测到"]);
        assert([tbPenSummary(@"enabled=1 pending=1") containsString:@"等待"]);
        NSString *perf = @"v=1 mode=2 age_ms=45 d0=900 d1=1300 d2=2400 d3=1800 gpu_valid=1 gpu_mhz=578 gpu_pct=58 gpu_dc=740";
        readTbPerformance(s, perf);
        assert(s.freqGovOn && s.tbDomainVotes.count == 4 && s.cpuPrimeMhz == 2400);
        assert(s.gpuUp && s.gpuMhz == 578 && s.gpuBusyPct == 58 && s.tbGpuDeciC == 740);
        s = sample();
        readTbPerformance(s, [perf stringByAppendingString:@" age_ms=2501"]);
        assert(!s.gpuUp && !s.freqGovOn);
        puts("PASS: TB710FU power direction, requests, stale samples, stylus and DCVS");
    }
}
