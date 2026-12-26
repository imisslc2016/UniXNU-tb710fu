// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decode one Tb710fuBattery registry snapshot for both UI and field tool.
#pragma once
#import <Foundation/Foundation.h>

typedef struct {
    BOOL plugged, source, sink, connectedPD, requestValid, pps;
    BOOL batteryValid, usbValid, usbBelowBattery, charging;
    int32_t batteryMv, batteryMa, inputMv, inputMa, maxMa, requestedMv, requestedMa;
    int64_t batteryMw, inputMw, requestedMw;
} TbPowerSample;

static inline int32_t tbPositiveReading(NSNumber *n) {
    // Older kernels exported a missing reading as unsigned -1.
    int64_t v = n.longLongValue;
    return v > 0 && v <= INT32_MAX ? (int32_t)v : 0;
}

static inline TbPowerSample tbPowerSample(NSDictionary *d) {
    TbPowerSample p = {};
    p.plugged = [d[@"ExternalConnected"] boolValue];
    p.batteryMv = tbPositiveReading(d[@"Voltage"]);
    NSNumber *battery = d[@"InstantAmperage"] ?: d[@"Amperage"];
    p.batteryMa = (int32_t)battery.unsignedIntValue;
    p.batteryValid = battery && p.batteryMv && [d[@"Tb710fuBatteryPowerValid"] boolValue];
    if (p.batteryValid) p.batteryMw = (int64_t)p.batteryMv * p.batteryMa / 1000;

    uint32_t word = [d[@"Tb710fuUcsiStatus"] unsignedIntValue];
    BOOL valid = d[@"Tb710fuUcsiStatus"] && [d[@"Tb710fuUcsiStatusValid"] boolValue];
    BOOL connected = valid && (word & (1u << 19));
    p.source = connected && (word & (1u << 20));
    p.sink = connected && !p.source;
    p.connectedPD = p.sink && ((word >> 16) & 7u) == 3;
    // An explicit source/disconnect takes precedence over the old reading.
    if (valid && !p.sink) p.plugged = NO;
    p.charging = p.plugged && p.batteryValid && p.batteryMa > 0 && [d[@"IsCharging"] boolValue];
    if (!p.plugged) return p;
    p.inputMv = tbPositiveReading(d[@"Tb710fuUsbInputVoltageMv"]);
    p.inputMa = tbPositiveReading(d[@"Tb710fuUsbInputCurrentMa"]);
    p.maxMa = tbPositiveReading(d[@"Tb710fuUsbCurrentMaxUa"]) / 1000;
    NSNumber *status = d[@"Tb710fuUsbInputStatus"];
    if (p.inputMv && p.inputMa && (!status || status.intValue == 6) &&
        [d[@"Tb710fuUsbInputPowerValid"] boolValue]) {
        // These channels need not be sampled together. During PPS taper we
        // observed 4.118 W over USB alongside +10.638 W into the battery.
        // Keep both raw readings for diagnosis, without claiming total input.
        int64_t mw = (int64_t)p.inputMv * p.inputMa / 1000;
        p.usbBelowBattery = p.batteryValid && p.batteryMw > mw;
        p.usbValid = mw > 0 && !p.usbBelowBattery;
        if (p.usbValid) p.inputMw = mw;
    }

    // Require the raw pair as well as the decoded fields. A stale RDO
    // alone cannot identify the supply or its negotiated current.
    uint32_t rdo = [d[@"Tb710fuUcsiRDO"] unsignedIntValue], pos = rdo >> 28;
    uint32_t pdo = [d[@"Tb710fuUcsiSourcePDO"] unsignedIntValue];
    NSNumber *pps = d[@"Tb710fuUsbPdPps"];
    if (!p.connectedPD || [d[@"Tb710fuUcsiPdoQuarantined"] boolValue] ||
        pos < 1 || pos > 7 || !pdo || !pps) return p;
    int32_t mv, ma;
    if (pps.boolValue && (pdo >> 28) == 12 && !(rdo & ((7u << 20) | (3u << 7)))) {
        mv = ((rdo >> 9) & 0x7ff) * 20;
        ma = (rdo & 0x7f) * 50;
        int32_t minMv = ((pdo >> 8) & 0xff) * 100;
        if (!minMv || mv < minMv || mv > (int32_t)((pdo >> 17) & 0xff) * 100 ||
            ma > (int32_t)(pdo & 0x7f) * 50) return p;
    } else if (!pps.boolValue && !(pdo >> 30)) {
        mv = ((pdo >> 10) & 0x3ff) * 50;
        ma = ((rdo >> 10) & 0x3ff) * 10;
        if (ma > (int32_t)(pdo & 0x3ff) * 10) return p;
    } else return p;

    int64_t mw = (int64_t)mv * ma / 1000;
    if (mv && ma && mw && mv == [d[@"Tb710fuUsbPdRequestMv"] longLongValue] &&
        ma == [d[@"Tb710fuUsbPdRequestMa"] longLongValue] &&
        mw == [d[@"Tb710fuUsbPdRequestMw"] longLongValue]) {
        p.requestValid = YES;
        p.pps = pps.boolValue;
        p.requestedMv = mv;
        p.requestedMa = ma;
        p.requestedMw = mw;
    }
    return p;
}
