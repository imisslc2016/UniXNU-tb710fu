"""Replay the SSC worker and QRTR reports with an offline transport."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SENS = ROOT / "package/Tb710fuSensors"
ADSP = ROOT / "package/Tb710fuAdsp"

HEAD = r"""
// The bridge includes Darwin sysctl types. Some host runners request only
// POSIX names for unrelated fixtures in the same compiler environment.
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "QcomQrtr.h"
#include "SensorsSsc.h"
constexpr uint32_t kQrtrSscPort = 10;
constexpr uint32_t kEvQrtrUp = 2, kEvQrtrRx = 1;
static void wakeVar(volatile uint32_t *, uint32_t) {}
static uint64_t clockMs = 100;
static bool dark, failSend;
static unsigned sends, hellos, announcements, refuseOnce;
static uint64_t nowMs() { return clockMs; }
static bool tb710fu_backlight_is_off() { return dark; }
static unsigned rawCount;
static uint32_t rawLux;
static void tb710fu_backlight_auto_lux(uint32_t x) { ++rawCount; rawLux=x; }
static bool tb710fu_hid_accel_ready() { return false; }
static uint32_t gAlsReady, gAlsLastMlux, gAlsReportIntervalMs=200;
static int obj, *gAlsDevice=&obj, *gAlsReport=&obj, *gSensorHidLock=&obj;
struct Buf { int alsVtable; };
static Buf buf, *gBuf=&buf;
static int lockDepth;
static void IOLockLock(int *) { assert(!lockDepth++); }
static void IOLockUnlock(int *) { assert(!--lockDepth); }
static unsigned pushed, pushAttempts;
static bool failHid;
static uint32_t sentLux;
constexpr int kIOReturnSuccess = 0;
static int submit_report(int *, int, int *, uint8_t *pkt, size_t n) {
    assert(lockDepth==1 && !dark && n==4);
    ++pushAttempts;
    if (failHid) return 1;
    sentLux=pkt[0] | (uint32_t(pkt[1])<<8) | (uint32_t(pkt[2])<<16) | (uint32_t(pkt[3])<<24);
    assert(gAlsLastMlux==sentLux);
    ++pushed;
    return kIOReturnSuccess;
}
static void tb710fu_hid_accel_report(int, int, int) {}
struct Tb710fuPowerLink {};
static int tb710fu_power_link_send(Tb710fuPowerLink *, const uint8_t *packet, uint32_t) {
    ++sends;
    if (packet[4] == QCOM_QRTR_HELLO) ++hellos;
    if (packet[4] == QCOM_QRTR_NEW_SERVER) ++announcements;
    return failSend || sends == refuseOnce ? -1 : 0;
}
"""

SYSCTL = r"""
static bool readVector(const char *name, char *buf, size_t n) {
    assert(!strcmp(name, "kern.tb710fu_gravity") || !strcmp(name, "kern.tb710fu_accel"));
    int32_t v[3];
    int rc = strstr(name, "gravity") ? tb710fu_gravity_get_mms2(v) : tb710fu_accel_get_mms2(v);
    if (rc) snprintf(buf, n, "unavailable");
    else snprintf(buf, n, "%d,%d,%d", v[0], v[1], v[2]);
    return true;
}
#if defined(__APPLE__)
#include <sys/sysctl.h>
static int sensorSysctl(const char *name, void *data, size_t *size, void *write, size_t length) {
    assert(!write && !length && data && size && *size);
    return readVector(name, static_cast<char *>(data), *size) ? 0 : -1;
}
// Exercise the Darwin adapter itself without querying any host device.
#define sysctlbyname sensorSysctl
#endif
"""

CHECKS = r"""
#if defined(__APPLE__)
#undef sysctlbyname
#endif
static void control(uint32_t type, uint32_t port = 7) {
    const uint32_t packet[] = {1, type, 2, QCOM_QRTR_PORT_CTRL, 0, 20, 1, QCOM_QRTR_PORT_CTRL,
                               type, SSC_QMI_SERVICE, 0, 2, port};
    qrtrLinkReceive(nullptr, (const uint8_t *)packet, sizeof(packet));
}

static void report(SscSuid id, uint32_t x, uint32_t y, uint32_t node = 2, uint32_t port = 7,
                   const char *discovery = nullptr, uint32_t z = 0, bool defer = false) {
    // QRTR DATA with a QMI report containing a real protobuf sensor sample.
    uint32_t packet[64] = {1, QCOM_QRTR_DATA, node, port, 0, 0, 1, kQrtrSscPort};
    auto *qmi = (uint8_t *)(packet + 8);
    SpbOut out;
    spb_out(&out, qmi + 12, 200);
    auto suid = spb_open(&out, 1);
    auto src = discovery ? ssc_suid_lookup : id;
    spb_put_fixed64(&out, 1, src.low); spb_put_fixed64(&out, 2, src.high);
    spb_close(&out, suid);
    auto ev = spb_open(&out, 2);
    spb_put_fixed32(&out, 1, discovery ? SSC_MSG_SUID_EVENT : SSC_MSG_SENSOR_EVENT);
    spb_put_fixed64(&out, 2, 19);
    auto sample = spb_open(&out, 3);
    if (discovery) {
        spb_put_string(&out, 1, discovery);
        auto target = spb_open(&out, 2);
        spb_put_fixed64(&out, 1, id.low); spb_put_fixed64(&out, 2, id.high);
        spb_close(&out, target);
    } else {
        for (auto value : {x, y, z}) spb_put_fixed32(&out, 1, value);
    }
    spb_close(&out, sample); spb_close(&out, ev);
    unsigned n = spb_done(&out); assert(n && n < 200);
    qmi[0] = SSC_QMI_INDICATION; qmi[3] = SSC_QMI_REPORT; qmi[5] = n + 5;
    qmi[7] = 2; qmi[8] = n + 2; qmi[10] = n;
    packet[5] = n + 12;
    qrtrLinkReceive(nullptr, (const uint8_t *)packet, 32 + packet[5]);
    if (!defer) serviceSensorQrtr();
}
static void reply(uint16_t id, uint8_t result, uint8_t status, uint32_t port = 8) {
    uint32_t packet[14] = {1, QCOM_QRTR_DATA, 2, port, 0, 21, 1, kQrtrSscPort};
    const uint8_t qmi[] = {SSC_QMI_RESPONSE, uint8_t(id), uint8_t(id >> 8), SSC_QMI_REQ, 0, 14, 0,
        2, 4, 0, result, 0, 0, 0, 0x11, 4, 0, status, 0, 0, 0};
    memcpy(packet + 8, qmi, sizeof(qmi));
    qrtrLinkReceive(nullptr, (const uint8_t *)packet, sizeof(packet));
    serviceSensorQrtr();
}
int main() {
#if !defined(__APPLE__)
    auto tbReadQuarterTurn = [] { return tbReadQuarterTurnWith(readVector); };
#endif
    auto &q = gSens.qrtr;
    static QrtrPkt ring[kQrtrRingSlots];
    static Tb710fuPowerLink link;
    gSens.qrtrRing = ring;
    gSens.qrtrLink = &link;
    qcom_qrtr_init(&q, 1, qrtrSendPacket, nullptr);
    assert(!qcom_qrtr_add_service(&q, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, 1, nullptr, nullptr));
    assert(!qcom_qrtr_add_client(&q, kQrtrSscPort, onSscReceive, nullptr));
    qrtrLinkState(nullptr, 1);
    failSend = true; step();
    assert(!q.hello_sent && hellos == 1 && q.tx_refused == 1);
    failSend = false; clockMs += 2999; step(); assert(hellos == 1);
    ++clockMs; step(); assert(hellos == 2 && q.hello_sent && !q.hello_received);
    clockMs += 6000; step(); assert(hellos == 2 && !gSens.snsUp);
    control(QCOM_QRTR_HELLO); control(QCOM_QRTR_NEW_SERVER); step();
    assert(hellos == 2 && announcements == 1 && q.hello_received && gSens.snsUp);
    const SscSuid accel{1, 2}, gravity{3, 4};
    const uint32_t nine = 0x41100000u;
    auto discover = [&] {
        report(accel, 0, 0, 2, q.remote[0].port, "accel");
        report(gravity, 0, 0, 2, q.remote[0].port, "gravity");
        gSens.suidFound = gSens.subSent = true; gSens.alsEvents = 1; gSens.alsLastMlux = 1;
        step();
    };
    discover();
    report(gravity, nine, 0); report(accel, 0, nine);
    assert(tbReadQuarterTurn() == 0 && tb710fu_orientation_get_deg() == 90);
    assert(sscWaitMs(false, false) == 250 && sscWaitMs(false, true) == 100);
    assert(!gSscDarkLong && !gSscDarkRetry);
    gSens.alsSuid = {40, 41};
    report(gSens.alsSuid, nine, 0, 3, 7);
    assert(gSens.alsEvents == 1);
    report(gSens.alsSuid, nine, 0);
    assert(gSens.alsEvents == 2 && gSens.alsLastMlux == 9000);
    dark = true;
    assert(sscWaitMs(true, true) == 1000);
    report(gSens.alsSuid, 0, 0); // Before the worker can disable the stream.
    report(gravity, 0, nine);
    step();
    assert(sscWaitMs(true, false) == 5000);
    q.resume_owed = 1;
    assert(sscWaitMs(true, false) == 1000);
    assert(gSscDarkLong == 1 && gSscDarkRetry == 2);
    q.resume_owed = 0;
    report(gSens.alsSuid, 0, 0);
    assert(gSens.alsEvents == 2 && gSens.alsLastMlux == 9000);
    report(gravity, 0, nine); report(accel, nine, 0);
    assert(tbReadQuarterTurn() == -1 && tb710fu_orientation_get_deg() == -1);
    assert(gSens.gravEvents == 1 && gSens.accelEvents == 1);
    failSend = true; dark = false; step();
    assert(!gSens.gravSubSent && !gSens.accelSubSent && !gSens.subSent);
    report(gSens.alsSuid, 0, 0); assert(gSens.alsEvents == 2);
    report(gravity, nine, 0); assert(!gSens.gravValid);
    failSend = false;
    unsigned before = sends;
    clockMs += 2999; step(); assert(sends == before);
    clockMs++; step(); assert(sends == before + 3 && gSens.subSent);
    report(gSens.alsSuid, 0, 0); assert(gSens.alsEvents == 3 && gSens.alsLastMlux == 0);
    report(accel, 0, nine);
    assert(tbReadQuarterTurn() == 1 && tb710fu_orientation_get_deg() == 0);
    // Gravity alone has not produced a first sample. A failed retry
    // doesn't invalidate the successful request already in flight.
    failSend = true; clockMs += 3000; report(accel, 0, nine);
    step(); assert(sends == before + 4);
    report(gravity, nine, 0); assert(tbReadQuarterTurn() == 0);
    failSend = false; clockMs += 2999; step(); assert(sends == before + 4);
    control(QCOM_QRTR_NEW_SERVER, 8); control(QCOM_QRTR_DEL_SERVER); step();
    assert(tbReadQuarterTurn() == -1 && gSens.snsPort == 8);
    discover();
    report(gravity, nine, 0); report(accel, nine, 0, 3, 8);
    assert(tbReadQuarterTurn() == -1);
    report(accel, 0, nine, 2, 8); assert(tbReadQuarterTurn() == 1);
    control(QCOM_QRTR_DEL_SERVER, 8); step();
    assert(!gSens.snsUp && tbReadQuarterTurn() == -1);
    control(QCOM_QRTR_NEW_SERVER, 8); step(); discover();
    report(gravity, nine, 0, 2, 8); assert(tbReadQuarterTurn() == 0);
    q.resume_owed = 1;
    qrtrLinkState(nullptr, 0); before = sends; step(); report(gravity, nine, 0, 2, 8);
    assert(tbReadQuarterTurn() == -1 && !gSens.gravSubSent && !gSens.accelSubSent);
    assert(!q.remote_count && !q.hello_sent && !q.hello_received && !q.resume_owed);
    assert(!gSens.snsUp && sends == before && q.remote_node == QCOM_QRTR_NODE_BROADCAST);
    control(QCOM_QRTR_NEW_SERVER, 9); step(); assert(!gSens.snsUp);
    qrtrLinkState(nullptr, 1); failSend = true; step();
    assert(!q.hello_sent && hellos == 3 && !gSens.snsUp);
    // The peer's HELLO triggers the router's own successful reply before retry time.
    failSend = false; control(QCOM_QRTR_HELLO); step();
    assert(q.hello_sent && q.hello_received && announcements == 2 && hellos == 4);
    clockMs += 3000; step(); assert(hellos == 4 && !gSens.snsUp);
    control(QCOM_QRTR_NEW_SERVER, 8); step(); discover();
    report(accel, 0, nine, 2, 8); assert(tbReadQuarterTurn() == 1);
    assert(gSens.accelEvents == 5 && gSens.gravEvents == 3);
    report(gravity, nine, 0, 2, 8);
    before = sends;
    discover(); assert(sends == before && tbReadQuarterTurn() == 0);
    const SscSuid nextGravity{5, 6}, nextAccel{7, 8};
    report(nextGravity, 0, 0, 2, 7, "gravity"); // previous service
    assert(gSens.gravValid && tbReadQuarterTurn() == 0);
    report(nextGravity, 0, 0, 2, 8, "gravity");
    assert(!gSens.gravValid && gSens.accelValid && tbReadQuarterTurn() == 1);
    assert(gSens.gravStop.pending && ssc_suid_equal(&gSens.gravStop.id, &gravity));
    step(); assert(sends == before + 2 && !stopsPending());
    report(gravity, nine, 0, 2, 8); assert(!gSens.gravValid);
    report(nextGravity, nine, 0, 2, 8); assert(tbReadQuarterTurn() == 0);
    report(nextAccel, 0, 0, 2, 8, "accel");
    assert(!gSens.accelValid && gSens.gravValid && tbReadQuarterTurn() == 0);
    step(); assert(sends == before + 4 && !stopsPending());
    report(nextAccel, 0, nine, 2, 8); assert(gSens.accelValid);

    // No service change. Keep both streams alive beyond the config timeout.
    auto portrait = [&] { report(nextAccel, 0, nine, 2, 8); };
    auto landscape = [&] { report(nextGravity, nine, 0, 2, 8); };
    before = sends;
    for (int i = 1; i <= 80; ++i) {
        clockMs += 50; portrait();
        if (i % 2 == 0) landscape();
        step(); assert(sends == before && tbReadQuarterTurn() == 0);
    }
    // A silent gravity stream must stop masking live portrait acceleration.
    for (int i = 1; i < 60; ++i) {
        clockMs += 50; portrait(); step();
        assert(sends == before && tbReadQuarterTurn() == (i < 20 ? 0 : 1));
    }
    clockMs += 49;
    report(nextGravity, 0x7fc00000u, 0, 2, 8); // NaN is not a sample
    step(); assert(sends == before && tbReadQuarterTurn() == 1);
    failSend = true; ++clockMs; portrait(); step();
    assert(tbReadQuarterTurn() == 1 && tb710fu_orientation_get_deg() == 0);
    assert(!gSens.gravValid && gSens.accelValid && sends == before + 1);
    failSend = false;
    clockMs += 2999; step(); assert(sends == before + 1);
    // Both sources are now silent. One gravity retry and one accel retry.
    ++clockMs; step();
    assert(sends == before + 3 && !gSens.accelValid && !gSens.gravValid);
    assert(tbReadQuarterTurn() == -1 && tb710fu_orientation_get_deg() == -1);
    landscape(); step();
    assert(tbReadQuarterTurn() == 0 && tb710fu_orientation_get_deg() == 90);
    clockMs += 3000; landscape(); step();
    assert(sends == before + 4 && gSens.gravValid && !gSens.accelValid);
    portrait(); step();
    assert(gSens.accelValid && gSens.gravValid && tbReadQuarterTurn() == 0);
    // Accel alone expires without disturbing live gravity or resending it.
    clockMs += 3000; landscape(); step();
    assert(sends == before + 5 && !gSens.accelValid && gSens.gravValid);
    assert(tbReadQuarterTurn() == 0 && tb710fu_orientation_get_deg() == 90);
    const auto accelEvents = gSens.accelEvents, gravEvents = gSens.gravEvents;
    dark = true; step(); before = sends;
    clockMs += 6000; landscape(); portrait(); step();
    assert(sends == before && tbReadQuarterTurn() == -1 && tb710fu_orientation_get_deg() == -1);
    assert(gSens.accelEvents == accelEvents && gSens.gravEvents == gravEvents);
    dark = false; step(); assert(tbReadQuarterTurn() == -1);
    portrait(); step(); assert(tbReadQuarterTurn() == 1 && tb710fu_orientation_get_deg() == 0);

    // Reject only the accelerometer disable. Keep the original target,
    // invalidate motion immediately and retry without resending accepted stops.
    before = sends;
    refuseOnce = before + 2;
    dark = true; step();
    assert(sends == before + 3 && tbReadQuarterTurn() == -1);
    assert(gSens.accelStop.pending && ssc_suid_equal(&gSens.accelStop.id, &gSens.accelSuid));
    assert(!gSens.alsStop.pending && !gSens.gravStop.pending && !gSens.gyroStop.pending);
    assert(sscWaitMs(true, false) == 1000);
    clockMs += 2999; step(); assert(sends == before + 3);
    ++clockMs; failSend = true; step(); assert(sends == before + 4);
    failSend = false;
    clockMs += 2999; step(); assert(sends == before + 4);
    ++clockMs; step(); assert(sends == before + 5);
    clockMs += 6000; step(); assert(sends == before + 5);
    dark = false; step();
    portrait(); step(); assert(tbReadQuarterTurn() == 1);

    // A wake at the retry deadline must only reconfigure the live streams.
    failSend = true; dark = true; step(); before = sends;
    failSend = false; clockMs += 3000; dark = false; step();
    assert(sends == before + 3);
    portrait(); step(); assert(tbReadQuarterTurn() == 1);
    assert(!stopsPending());
    gSens.gyroSuidFound = gSens.gyroSubSent = true;
    const SscSuid oldGyro{55, 66};
    gSens.gyroSuid = oldGyro;
    report(oldGyro, nine, 0, 2, 8);
    assert(gSens.gyroValid);
    failSend = true; dark = true; step();
    report(oldGyro, nine, 0, 2, 8);
    assert(!gSens.gyroValid);
    auto allPending = [] { return gSens.alsStop.pending && gSens.accelStop.pending &&
                                  gSens.gravStop.pending && gSens.gyroStop.pending; };
    assert(allPending());
    report({77, 88}, 0, 0, 2, 8, "gyro");
    assert(gSens.gyroSuid.low == 77);
    clockMs += 3000; step(); failSend = false;
    assert(allPending() && ssc_suid_equal(&gSens.gyroStop.id, &oldGyro));
    before = sends; clockMs += 3000;
    // Same-address withdrawal and return in a single drain must lose the old subscription.
    control(QCOM_QRTR_DEL_SERVER, 8); control(QCOM_QRTR_NEW_SERVER, 8); step();
    assert(sends == before && !stopsPending());
    dark = false; step();
    assert(gSens.snsUp && !gSens.accelSuidFound && !gSens.gravSuidFound);
    assert(!gSens.accelSubSent && !gSens.gravSubSent && tbReadQuarterTurn() == -1);
    discover(); report(accel, 0, nine, 2, 8); assert(tbReadQuarterTurn() == 1);
    // Down/up coalesced between worker turns. Keep only the new link's first announcement.
    const auto priorRx = q.rx_packets;
    control(QCOM_QRTR_NEW_SERVER, 9);
    qrtrLinkState(nullptr, 0); qrtrLinkState(nullptr, 1);
    before = sends;
    assert(qcom_qrtr_send_data(&q, kQrtrSscPort, 2, 8, nullptr, 0) && sends == before);
    control(QCOM_QRTR_HELLO); control(QCOM_QRTR_NEW_SERVER, 8); step();
    assert(q.rx_packets == priorRx + 2 && q.remote_count == 1 && q.remote[0].port == 8);
    assert(gSens.snsUp && gSens.snsPort == 8 && !gSens.accelSubSent && tbReadQuarterTurn() == -1);
    assert(q.local_count == 2 && announcements == 3 && hellos == 5 && q.tx_refused >= 2);
    discover(); report(gravity, nine, 0, 2, 8); assert(tbReadQuarterTurn() == 0);

    // A coherent vector expires at 1 s, independently of the worker.
    int32_t v[3] = {};
    assert(!tb710fu_gravity_get_mms2(v) && v[0] == 9000 && v[1] == 0 && v[2] == 0);
    ++gSens.gravSample.sequence;
    assert(tb710fu_gravity_get_mms2(v) == -1);
    ++gSens.gravSample.sequence;
    clockMs += 999; assert(tb710fu_orientation_get_deg() == 90);
    ++clockMs; assert(tb710fu_orientation_get_deg() == -1);
    const auto delivered = gSens.gravEvents;
    report(gravity, nine, 0, 2, 8, nullptr, 0, true);
    clockMs += 1000; step();
    assert(gSens.gravEvents == delivered && tbReadQuarterTurn() == -1);
    report(accel, 0, nine, 2, 8);
    report(gravity, nine, 0, 2, 8, nullptr, nine);
    assert(tb710fu_orientation_get_deg() == -1 && tbReadQuarterTurn() == -1);
    report(gravity, nine | 0x80000000u, 0, 2, 8); assert(tb710fu_orientation_get_deg() == 270);
    report(gravity, 0, nine | 0x80000000u, 2, 8); assert(tb710fu_orientation_get_deg() == 180);

    // A refused automatic HELLO reply also starts the retry interval.
    qrtrLinkState(nullptr, 0); qrtrLinkState(nullptr, 1);
    assert(tb710fu_orientation_get_deg() == -1); // no worker pass since the link changed
    failSend = true; control(QCOM_QRTR_HELLO); step();
    assert(hellos == 6 && !q.hello_sent && q.hello_received && !gSens.snsUp);
    failSend = false; clockMs += 2999; step(); assert(hellos == 6);
    ++clockMs; step(); assert(hellos == 7 && q.hello_sent);
    qrtrLinkState(nullptr, 1); clockMs += 6000; step(); assert(hellos == 7);

    // An unaccepted ALS discovery at high uptime must not spin on every
    // QRTR event. A separate working transport must not postpone it either.
    control(QCOM_QRTR_NEW_SERVER, 8);
    failSend = true; before = sends; step();
    assert(gSens.snsUp && sends == before + 3);
    ++clockMs; step(); assert(sends == before + 3);
    failSend = false; clockMs += 2998; step(); assert(sends == before + 3);
    assert(sendSscRequest(&accel, SSC_MSG_DISABLE_REQ, nullptr, 0));
    ++clockMs; step(); assert(sends == before + 7);
    discover();
    gSens.gyroEnabled = true;
    report(oldGyro, 0, 0, 2, 8, "gyro"); step();
    report(oldGyro, nine, 0, 2, 8); assert(gSens.gyroValid);
    dark = true; step(); assert(!gSens.gyroValid);
    dark = false; refuseOnce = sends + 4; step();
    assert(gSens.subSent && gSens.accelSubSent && gSens.gravSubSent && !gSens.gyroSubSent);
    reply(gSens.alsTxn, 0, 0); assert(gSens.subAcked); // Only the gyro needs to retry.
    report(oldGyro, nine, 0, 2, 8); assert(!gSens.gyroValid);
    before = sends; clockMs += 2999; step(); assert(sends == before);
    report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8);
    ++clockMs; step(); assert(sends == before + 1 && gSens.gyroSubSent);
    report(oldGyro, nine, 0, 2, 8); assert(gSens.gyroValid);

    // Replace live defaults, including a refused disable on just one stream.
    const SscSuid nextAls{90, 91}, newGyro{92, 93}, lastAls{94, 95}, oldAls = gSens.alsSuid;
    report(nextAls, 0, 0, 2, 8, "ambient_light");
    report(newGyro, 0, 0, 2, 8, "gyro");
    assert(!gSens.subSent && !gSens.gyroValid && gSens.alsLastMlux == -1);
    assert(ssc_suid_equal(&gSens.alsStop.id, &oldAls));
    before = sends; refuseOnce = sends + 1; step();
    assert(sends == before + 3 && gSens.alsStop.pending && gSens.gyroSubSent && !gSens.subSent);
    report(oldGyro, nine, 0, 2, 8); report(oldAls, nine, 0, 2, 8);
    assert(!gSens.gyroValid && gSens.alsLastMlux == -1);
    report(newGyro, nine, 0, 2, 8); assert(gSens.gyroValid);
    report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8);
    clockMs += 2999; step(); assert(sends == before + 3);
    report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8);
    ++clockMs; step(); assert(sends == before + 5 && !stopsPending() && gSens.subSent);
    report(nextAls, nine, 0, 2, 8);
    report(nextAls, 0, 0, 2, 8, "ambient_light");
    report(newGyro, 0, 0, 2, 8, "gyro"); step();
    assert(gSens.alsLastMlux == 9000 && gSens.gyroValid && sends == before + 5);

    // A new default arrives while the original stop is pending in the dark.
    dark = true; failSend = true; step(); assert(allPending());
    report(lastAls, 0, 0, 2, 8, "ambient_light");
    assert(ssc_suid_equal(&gSens.alsStop.id, &nextAls) && gSens.alsLastMlux == -1);
    dark = false; failSend = false; before = sends; step();
    assert(sends == before + 3 && !gSens.subSent && gSens.alsStop.pending);
    assert(gSens.gravSubSent && gSens.accelSubSent && gSens.gyroSubSent);
    report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8);
    report(newGyro, nine, 0, 2, 8);
    clockMs += 2999; step(); assert(sends == before + 3);
    report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8);
    ++clockMs; step(); assert(sends == before + 5 && !stopsPending() && gSens.subSent);
    report(lastAls, nine, 0, 2, 8); assert(gSens.alsLastMlux == 9000);

    // A refused disable followed by a refused wake configuration leaves
    // the old stream live. Another blank or a new ID must still retire it.
    before = sends;
    dark = true; failSend = true; step(); assert(allPending() && sends == before + 4);
    dark = false; ++clockMs; step();
    assert(sends == before + 8 && allPending());
    assert(!gSens.subSent && !gSens.accelSubSent && !gSens.gravSubSent && !gSens.gyroSubSent);
    report(oldGyro, 0, 0, 2, 8, "gyro");
    failSend = false; ++clockMs; step();
    assert(sends == before + 8 && allPending() && ssc_suid_equal(&gSens.gyroStop.id, &newGyro));
    dark = true; clockMs += 2997; step();
    assert(allPending() && sscWaitMs(true, false) == 1000 && sends == before + 8);
    ++clockMs; step();
    assert(!stopsPending() && sscWaitMs(true, false) == 5000 && sends == before + 12);
    dark = false; ++clockMs; step();
    assert(sends == before + 16 && gSens.subSent && gSens.accelSubSent && gSens.gravSubSent && gSens.gyroSubSent);
    report(newGyro, nine, 0, 2, 8); assert(!gSens.gyroValid);
    report(oldGyro, nine, 0, 2, 8); assert(gSens.gyroValid);

    // An unrelated success cannot ACK a rejected ALS restart, even when
    // the previous lux value was available. Use real QRTR/QMI responses.
    report(lastAls, nine, 0, 2, 8); assert(gSens.alsLastMlux == 9000);
    dark = true; step();
    gSens.qmiTxn = 0xffff;
    dark = false; step(); assert(gSens.subSent && !gSens.subAcked);
    reply(0, 0, 0);
    reply(0xffff, 0, 0, 7);
    assert(!gSens.subAcked);
    reply(0xffff, 0, 1);
    assert(!gSens.subSent && !gSens.subAcked && gSens.alsLastMlux == -1);
    auto otherReports = [&] {
        report(accel, 0, nine, 2, 8); report(gravity, nine, 0, 2, 8); report(oldGyro, nine, 0, 2, 8);
    };
    before = sends; clockMs += 2999; otherReports(); step(); assert(sends == before);
    const uint16_t retry = gSens.qmiTxn;
    ++clockMs; step(); assert(sends == before + 1 && gSens.subSent);
    reply(0xffff, 0, 0); assert(!gSens.subAcked);
    reply(retry, 1, 0); assert(!gSens.subSent);
    clockMs += 3000; otherReports(); step(); assert(sends == before + 2 && gSens.subSent);
    reply(retry + 1, 0, 0); assert(gSens.subAcked);
    reply(retry + 1, 1, 1); assert(gSens.subAcked);
    report(lastAls, 0, 0, 2, 8);
    clockMs += 3000; otherReports(); step(); assert(gSens.alsLastMlux == 0 && sends == before + 2);

    // Late attach, an unchanging stream, a final on-change sample and a
    // return to the anchor. Exercise the real HID cache, payload and lock.
    assert(!pushed && gSens.alsHidPending);
    gAlsReady=1; step();
    assert(pushed==1 && !sentLux && !gSens.alsHidPending);
    const uint32_t nineHalf=0x41180000u, ten=0x41200000u;
    auto light=[&](uint32_t x) { report(lastAls,x,0,2,8); };
    light(nine); assert(pushed==2 && sentLux==9000);
    ++clockMs; light(nineHalf);
    assert(gSens.alsHidPending && sentLux==9000 && rawLux==9500 && gAlsLastMlux==9500);
    clockMs+=198; step(); assert(pushed==2);
    ++clockMs; step(); assert(pushed==3 && sentLux==9500 && !gSens.alsHidPending);
    light(nine); light(nineHalf); clockMs+=200; step();
    assert(!gSens.alsHidPending && pushed==3);
    light(nine); light(ten); assert(pushed==5 && sentLux==10000); // 1 lux
    light(0x40800000u); light(0x40900000u); // 4 -> 4.5 lux, exactly 12.5%
    assert(pushed==7 && sentLux==4500);
    light(0); light(0x3f000000u); assert(pushed==9 && sentLux==500);
    light(nine);
    gAlsReportIntervalMs=20;
    clockMs+=19; light(nineHalf); assert(pushed==10 && sentLux==9000);
    ++clockMs; step(); assert(pushed==11 && sentLux==9500);
    gAlsReportIntervalMs=65535;
    light(nine); clockMs+=200; step(); assert(pushed==12 && sentLux==9000);
    --clockMs; light(nineHalf); assert(pushed==13 && sentLux==9500);

    // A failed send is never an anchor. One retry of a final sample,
    // then no work until the sensor actually changes again.
    failHid=true;
    light(0); assert(pushAttempts==14 && !gSens.alsHidSeeded);
    clockMs+=199; step(); assert(pushAttempts==14);
    ++clockMs; step(); assert(pushAttempts==15 && !gSens.alsHidPending);
    clockMs+=500; step(); assert(pushAttempts==15 && gSens.alsHidErrors==2);
    failHid=false; light(nine); assert(pushed==14 && sentLux==9000);
    gAlsReportIntervalMs=200;
    light(nineHalf); assert(gSens.alsHidPending);
    dark=true; step();
    assert(!gSens.alsHidPending && !gSens.alsHidSeeded);
    clockMs+=500; dark=false; step();
    assert(gSens.subSent && gSens.alsLastMlux==-1 && pushed==14);
    before=sends;
    clockMs+=2999; otherReports(); step(); assert(sends==before);
    uint16_t ack=gSens.qmiTxn;
    ++clockMs; otherReports(); step(); assert(sends==before+1);
    reply(ack,0,0); assert(gSens.subAcked);
    clockMs+=3000; otherReports(); step(); assert(sends==before+1 && pushed==14);
    light(nineHalf); assert(pushed==15 && sentLux==9500);

    // 9 Hz synthetic quiet trace using the measured arrival cadence.
    auto raw0=rawCount, sent0=pushed;
    for(unsigned i=0;i<540;++i) {
        clockMs+=111;
        light(i%2?nineHalf:nine);
        step();
    }
    assert(rawCount-raw0==540 && pushed-sent0==270 && sentLux==9500);
    assert(!lockDepth && gSens.alsHidPushes==pushed);
    printf("PASS ALS quiet raw=%u hid=%u, immediate steps and awake-only final sample\n",
           rawCount-raw0,pushed-sent0);
}
"""


class MotionSubscription(unittest.TestCase):
    def test_motion(self):
        source = (SENS / "Tb710fuSensors.cpp").read_text()
        motion = (ROOT / "tools/tb710fu-touch-suite/OPDTouchControl/TB710FUMotion.h").read_text()

        def part(start, end):
            i = source.index(start)
            return source[i:source.index(end, i)]

        hid = (ROOT / "package/Tb710fuInput/Tb710fuInputProbe.cpp").read_text()
        parts = [
            HEAD, "#include <initializer_list>",
            hid[hid.index('extern "C" bool tb710fu_hid_als_ready('):hid.index('extern "C" bool tb710fu_hid_accel_ready(')],
            part("struct QrtrPkt {", "struct SensorsState {"), "struct SensorsState {",
            part("Tb710fuPowerLink *qrtrLink", "static inline void dsb()"),
            part("static bool floatBitsToMilliLux(", "// Apps SMMU"),
            part("static void qrtrLinkState(", "static void onServlocReceive("),
            part("static bool sendSscRequest(", "static void sscWorker("),
            "static void step() {", part("serviceSensorQrtr();", "ramping = !screenOffNow"), "}",
            part('extern "C" int tb710fu_accel_get_mms2(', 'extern "C" int tb710fu_gyro_get_mrads('),
            part('extern "C" int32_t tb710fu_orientation_get_deg(', 'extern "C" size_t tb710fu_sensors_report('),
            SYSCTL, motion[motion.index("static inline int tbQuarterTurn("):], CHECKS,
        ]
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "motion.cpp"
            cpp.write_text("\n".join(parts))
            exe = cpp.with_suffix(".exe")
            cmd = shlex.split(os.environ.get("CXX", "c++")) + shlex.split(os.environ.get("CXXFLAGS", ""))
            objects = []
            for src in (SENS / "SensorsSsc.c", SENS / "SensorsPb.c", ADSP / "QcomQrtr.c"):
                obj = Path(tmp) / (src.stem + ".o")
                subprocess.run([*cmd, "-x", "c", "-c", str(src), "-o", str(obj)], check=True)
                objects.append(str(obj))
            subprocess.run([*cmd, "-std=c++17", "-I", str(SENS), "-I", str(ADSP),
                            str(cpp), *objects, "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
