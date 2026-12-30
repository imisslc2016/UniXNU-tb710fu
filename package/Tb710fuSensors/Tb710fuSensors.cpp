// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo TB710FU (SM8650Q-AB) ADSP Sensor PD & STK6B9X Ambient Light Driver
//
// Brings up Qualcomm ADSP Sensor PD over existing Tb710fuAdsp GLINK transport:
//   1. FastRPC reverse file server on "fastrpcglink-apps-dsp" serving TB710FU's
//      SSCPACK1 sensor registry/config pack (pre-inflated from NGPUADD2 before
//      native_gpu_addon_release()) with SM8650 apps_std method 36 (fopen_with_env2).
//   2. Apps SMMU (0x15000000) Stage-1 bypass for TB710FU compute-cb@3 streams
//      {0x1003, 0x1083, 0x1043, 0x1063} + 8 MiB arena in unused CDSP carveout 0x9ca00000.
//   3. QRTR v1 router on "IPCRTR" serving QCOM_SERVLOC_SERVICE (0x40, inst 0x101)
//      and connecting to QMI service 400 (0x190, SNS_CLIENT_SVC).
//   4. Discovers STK6B9X "ambient_light" SUID, subscribes on-change (msg 514),
//      converts IEEE-754 float lux -> milli-lux using integer-only math, and feeds
//      Tb710fuBacklightPm smooth logarithmic auto-brightness with user-slider trim.
//
// Gated by boot-arg tb710fu-als=1 (default off). Never starts/stops/restarts ADSP.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "QcomQrtr.h"
#include "SensorsPack.h"
#include "SensorsPb.h"
#include "SensorsRpc.h"
#include "SensorsSsc.h"
#include "Tb710fuPowerLink.h"
#include "Tb710fuInput.h"
#include "Tb710fuSensors.h"
int  tb710fu_fw_open(const char *path, void **handle, uint64_t *size) __attribute__((weak_import));
int  tb710fu_fw_open_addon(const char *name, void **handle, uint64_t *size) __attribute__((weak_import));
int  tb710fu_fw_read(void *handle, uint64_t offset, void *to, size_t length) __attribute__((weak_import));
void tb710fu_fw_close(void *handle) __attribute__((weak_import));
int  tb710fu_adsp_is_ready(void) __attribute__((weak_import));
int  tb710fu_adsp_has_fatal(void) __attribute__((weak_import));
IOLock *tb710fu_apps_smmu_lock(void) __attribute__((weak_import));
}
#include "SmmuStream.h"

namespace {

constexpr uint64_t kSmmuBase      = 0x15000000ULL;
constexpr uint64_t kSmmuSize      = 0x00100000ULL;
constexpr uint64_t kArenaPa       = 0x9ca00000ULL; // Unused cdsp_region@9ca00000 (20 MiB no-map carveout, <4 GiB)
constexpr uint32_t kContextBank   = 3u;            // TB710FU ubuntu-boot-a.dts compute-cb@3 reg = <3>
constexpr uint16_t kSensorSids[4] = {0x1003u, 0x1083u, 0x1043u, 0x1063u};

constexpr uint32_t kQrtrLocalNode   = 1u;
constexpr uint32_t kQrtrLocatorPort = 1u;
constexpr uint32_t kQrtrSscPort     = 10u;

constexpr uint32_t kEvRpcLink = 1u << 0;
constexpr uint32_t kEvRpcRx   = 1u << 1;
constexpr uint32_t kEvQrtrRx  = 1u << 0;
constexpr uint32_t kEvQrtrUp  = 1u << 1;
constexpr uint32_t kEvPanel   = 1u << 2;

constexpr char kPackFallbackPath[] = "/private/var/firmware/qcom/sm8650/xiaoxin/gt/sensors.pack";

// SM8650 protection domain map (matches Linux pd-mapper & UniXNU-sheng/piano)
static const char *const kAudioSvc[] = {"avs/audio", nullptr};
static const char *const kGpsSvc[]   = {"gps/gps_service", nullptr};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd",   74u, kAudioSvc},
    {"msm/adsp/root_pd",    74u, nullptr},
    {"msm/adsp/charger_pd", 74u, nullptr},
    {"msm/adsp/sensor_pd",  74u, nullptr},
    {"msm/cdsp/root_pd",    76u, nullptr},
    {"msm/modem/root_pd",  180u, kGpsSvc},
};

struct QrtrPkt {
    uint64_t arrivalMs;
    uint32_t epoch;
    uint32_t len;
    uint8_t  data[1200];
};
constexpr unsigned kQrtrRingSlots = 64u;
constexpr uint32_t kAccelRate20HzBits = 0x41a00000u; // 20.0f Hz
constexpr uint32_t kGravRate10HzBits  = 0x41200000u; // 10.0f Hz

struct MotionSample {
    uint64_t stampMs = 0;
    uint32_t sequence = 0;
    uint32_t epoch = 0;
    int32_t axes[3]{};
};

// A discovery event may replace the default SUID before the old stream
// was disabled. Keep one outstanding disable per sensor. Do not configure
// a replacement until the transport has accepted the previous disable.
struct SscStop {
    SscSuid id{};
    uint64_t lastMs = 0;
    bool pending = false;
    bool tried = false;

    bool canConfigure(const SscSuid &source) const {
        return !pending || ssc_suid_equal(&id, &source);
    }

    void retire(const SscSuid &source, bool sent) {
        if (sent) {
            id = source;
            pending = true;
            tried = false;
        }
    }
};

struct SensorsState {
    uint32_t started = 0;
    // Pack image pre-inflated from NGPUADD2 in bsd_init()
    uint8_t *packBuf = nullptr;
    uint64_t packSize = 0;
    volatile int32_t packState = -1; // -1 not ready, 0 ok, 1 absent, 2 error
    bool     packFromAddon = false;
    // FastRPC side
    Tb710fuPowerLink *rpcLink = nullptr;
    SsrCore *rpcCore = nullptr;
    IOMemoryMap *arenaMap = nullptr;
    uint8_t *arena = nullptr;
    uint8_t *bounce = nullptr;
    uint8_t *shadow = nullptr;
    volatile uint32_t rpcEvents = 0;
    volatile uint32_t rpcLinkUp = 0;
    uint32_t smmuOkMask = 0;
    char     smmuErr[64]{};
    // QRTR + SSC side
    Tb710fuPowerLink *qrtrLink = nullptr;
    QcomQrtr qrtr{};
    volatile uint32_t qrtrEvents = 0;
    volatile uint32_t qrtrEpoch = 0; // odd while up, even while down
    uint32_t qrtrWorkerEpoch = 0;
    uint64_t qrtrArrivalMs = 0;
    bool qrtrHelloTried = false;
    uint64_t qrtrLastHelloMs = 0;
    volatile uint32_t qrtrRingHead = 0;
    volatile uint32_t qrtrRingTail = 0;
    uint32_t qrtrDropped = 0;
    QrtrPkt *qrtrRing = nullptr;
    uint32_t servlocReqs = 0;
    uint32_t servlocAns = 0;
    // SNS service 400 & ALS / IMU state
    bool     snsUp = false;
    uint32_t snsNode = 0;
    uint32_t snsPort = 0;
    uint16_t qmiTxn = 1;
    // Ambient light (on-change)
    bool     suidSent = false;
    bool     suidFound = false;
    SscSuid  alsSuid{};
    bool     subSent = false;
    bool     alsConfigTried = false;
    uint64_t alsConfigMs = 0;
    uint16_t alsTxn = 0;
    bool     alsReplyPending = false;
    bool     subAcked = false;
    uint64_t alsSuidAttemptMs = 0;
    // Accelerometer ("accel", 20 Hz streaming)
    bool     accelSuidSent = false;
    bool     accelSuidFound = false;
    SscSuid  accelSuid{};
    bool     accelSubSent = false;
    bool     accelConfigTried = false;
    uint64_t accelLastReqMs = 0;
    uint64_t accelLastSampleMs = 0;
    uint32_t accelEvents = 0;
    MotionSample accelSample{};
    volatile uint32_t accelValid = 0;
    // Gravity ("gravity", 10 Hz streaming)
    bool     gravSuidSent = false;
    bool     gravSuidFound = false;
    SscSuid  gravSuid{};
    bool     gravSubSent = false;
    bool     gravConfigTried = false;
    uint64_t gravLastReqMs = 0;
    uint64_t gravLastSampleMs = 0;
    uint32_t gravEvents = 0;
    MotionSample gravSample{};
    volatile uint32_t gravValid = 0;
    // Gyroscope ("gyro", 20 Hz streaming, milli-rad/s; opt-in via tb710fu-gyro=1)
    bool     gyroEnabled = false;
    bool     gyroSuidSent = false;
    bool     gyroSuidFound = false;
    SscSuid  gyroSuid{};
    bool     gyroSubSent = false;
    bool     gyroConfigTried = false;
    uint64_t gyroLastReqMs = 0;
    uint32_t gyroEvents = 0;
    volatile int32_t gyroMrads[3] = {0, 0, 0};
    volatile uint32_t gyroValid = 0;
    bool     screenPaused = false;
    SscStop  alsStop{}, accelStop{}, gravStop{}, gyroStop{};
    // HID bridge sync
    bool     alsHidSeeded = false, alsHidPending = false, alsHidRetry = false;
    uint32_t alsHidAnchor = 0, alsHidDeferred = 0, alsHidErrors = 0, alsHidRequested = 0;
    uint64_t alsHidLastMs = 0;
    uint32_t alsHidPushes = 0;
    uint32_t accelHidPushes = 0;
    uint32_t qmiTx = 0;
    uint32_t qmiRxResp = 0;
    uint32_t qmiRxInd = 0;
    uint32_t alsEvents = 0;
    uint32_t alsLastRawBits = 0;
    volatile int32_t alsLastMlux = -1;
    uint32_t alsLastStatus = 0;
    char     lastNote[128]{};
};

static SensorsState gSens;
static uint32_t gSscDarkLong, gSscDarkRetry;

static inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

static uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void wakeVar(volatile uint32_t *var, uint32_t bits)
{
    __atomic_fetch_or(var, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)var);
}

static uint32_t waitVar(volatile uint32_t *var, uint32_t ms)
{
    uint32_t bits = __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    if (assert_wait_timeout((event_t)var, THREAD_UNINT, ms, kMillisecondScale) != THREAD_WAITING)
        return __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
    bits = __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
}

// Convert IEEE-754 binary32 (lux) -> milli-lux using integer-only math (no FP in kernel).
// Returns false if NaN/Inf/negative.
static bool floatBitsToMilliLux(uint32_t bits, uint32_t *outMlux)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp  = (bits >> 23) & 0xffu;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp == 0xffu) return false; // NaN or Inf
    if (sign) {
        if (exp == 0u && frac == 0u) { *outMlux = 0u; return true; } // -0.0
        return false;
    }
    if (exp == 0u) { *outMlux = 0u; return true; } // 0 or subnormal (< 1e-37 lux)
    const int e = (int)exp - 127;
    if (e < -12) { *outMlux = 0u; return true; }    // < 0.00024 lux
    if (e >= 17) { *outMlux = 100000000u; return true; } // >= 131072 lux -> clamp 100k lux
    const uint64_t sig = (UINT64_C(1) << 23) | frac;
    const uint64_t scaled = sig * 1000ULL; // exact integer * 1000
    const int shift = 23 - e;
    uint64_t mlux = (shift >= 0) ? ((scaled + (UINT64_C(1) << (shift - 1))) >> shift)
                                 : (scaled << (-shift));
    if (mlux > 100000000ULL) mlux = 100000000ULL;
    *outMlux = (uint32_t)mlux;
    return true;
}

// Convert signed IEEE-754 binary32 -> milli-units (e.g. m/s^2 -> milli-m/s^2) using integer-only math.
static bool floatBitsToMilli(uint32_t bits, int32_t *outMilli)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp  = (bits >> 23) & 0xffu;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp == 0xffu) return false; // NaN or Inf
    if (exp == 0u) { *outMilli = 0; return true; }
    const int e = (int)exp - 127;
    if (e < -12) { *outMilli = 0; return true; }
    if (e >= 20) { *outMilli = sign ? -1000000 : 1000000; return true; }
    const uint64_t sig = (UINT64_C(1) << 23) | frac;
    const uint64_t scaled = sig * 1000ULL;
    const int shift = 23 - e;
    uint64_t mag = (shift >= 0) ? ((scaled + (UINT64_C(1) << (shift - 1))) >> shift)
                                : (scaled << (-shift));
    if (mag > 1000000ULL) mag = 1000000ULL;
    *outMilli = sign ? -(int32_t)mag : (int32_t)mag;
    return true;
}

static void publishMotion(MotionSample &sample, uint64_t stampMs, int32_t x, int32_t y, int32_t z)
{
    __atomic_add_fetch(&sample.sequence, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&sample.axes[0], x, __ATOMIC_RELAXED);
    __atomic_store_n(&sample.axes[1], y, __ATOMIC_RELAXED);
    __atomic_store_n(&sample.axes[2], z, __ATOMIC_RELAXED);
    __atomic_store_n(&sample.epoch, gSens.qrtrWorkerEpoch, __ATOMIC_RELAXED);
    __atomic_store_n(&sample.stampMs, stampMs, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sample.sequence, 1u, __ATOMIC_RELEASE);
}

static inline bool tbMotionFresh(uint64_t nowMs, uint64_t sampleMs)
{
    return sampleMs != 0 && nowMs >= sampleMs && nowMs - sampleMs < 1000;
}

// One writer (the SSC worker). Keep the link generation, arrival time
// and all axes together, even across a coalesced down/up transition.
static int readMotion(const MotionSample &sample, int32_t out[3])
{
    if (!out) return -1;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const uint32_t seq = __atomic_load_n(&sample.sequence, __ATOMIC_ACQUIRE);
        if (seq & 1u) continue;
        const uint64_t ms = __atomic_load_n(&sample.stampMs, __ATOMIC_RELAXED);
        const uint32_t epoch = __atomic_load_n(&sample.epoch, __ATOMIC_RELAXED);
        const int32_t x = __atomic_load_n(&sample.axes[0], __ATOMIC_RELAXED);
        const int32_t y = __atomic_load_n(&sample.axes[1], __ATOMIC_RELAXED);
        const int32_t z = __atomic_load_n(&sample.axes[2], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq != __atomic_load_n(&sample.sequence, __ATOMIC_RELAXED)) continue;
        if (!(epoch & 1u) || epoch != __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE) ||
            !tbMotionFresh(nowMs(), ms)) return -1;
        out[0] = x;
        out[1] = y;
        out[2] = z;
        return 0;
    }
    return -1;
}

static int16_t mms2ToMilliG(int32_t mms2)
{
    int64_t mg = ((int64_t)mms2 * 1000LL) / 9807LL;
    if (mg > 32767LL) mg = 32767LL;
    if (mg < -32768LL) mg = -32768LL;
    return (int16_t)mg;
}

// ---------------------------------------------------------------------------
// Apps SMMU Stage-1 bypass for TB710FU compute-cb@3 streams
// ---------------------------------------------------------------------------
static int applySensorSmmu()
{
    IODeviceMemory *mem = IODeviceMemory::withRange(kSmmuBase, kSmmuSize);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!map) {
        strlcpy(gSens.smmuErr, "map failed", sizeof(gSens.smmuErr));
        return -12;
    }
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    auto rd32 = [base](uint32_t off) -> uint32_t {
        uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
        dsb();
        return v;
    };
    auto wr32 = [base](uint32_t off, uint32_t v) {
        // Explicit non-wzr store for Qualcomm trapped SMMU MMIO
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(base + off));
        uint32_t reg = v;
        __asm__ volatile("str %w0, [%1]\ndsb sy" :: "r"(reg), "r"(p) : "memory");
    };

    IOLock *smmuLock = tb710fu_apps_smmu_lock ? tb710fu_apps_smmu_lock() : nullptr;
    if (smmuLock) IOLockLock(smmuLock);

    int rc = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        const uint16_t sid = kSensorSids[i];
        const auto plan = pianosensors::planSmmuStream(sid, kSmmuSize, rd32);
        const uint64_t deadline = nowMs() + 50u;
        const char *err = pianosensors::applySmmuStream(plan, sid, rd32, wr32,
                                                        [deadline]() { return nowMs() >= deadline; });
        if (err) {
            snprintf(gSens.smmuErr, sizeof(gSens.smmuErr), "sid 0x%x: %s", sid, err);
            rc = -5;
            break;
        }
        gSens.smmuOkMask |= (1u << i);
    }

    if (smmuLock) IOLockUnlock(smmuLock);
    map->release();
    return rc;
}

// ---------------------------------------------------------------------------
// FastRPC GLINK callbacks & SsrOps
// ---------------------------------------------------------------------------
static void rpcLinkState(void *, int up)
{
    __atomic_store_n(&gSens.rpcLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    if (gSens.rpcCore) ssr_core_channel(gSens.rpcCore, up);
    wakeVar(&gSens.rpcEvents, kEvRpcLink);
}

static void rpcLinkReceive(void *, const uint8_t *data, uint32_t length)
{
    if (gSens.rpcCore) ssr_core_receive(gSens.rpcCore, data, length);
    wakeVar(&gSens.rpcEvents, kEvRpcRx);
}

static uint64_t rpcOpNow(void *) { return nowMs(); }
static int rpcOpSend(void *, const uint8_t *msg, uint32_t len)
{
    return (gSens.rpcLink && tb710fu_power_link_send(gSens.rpcLink, msg, len) == 0) ? 0 : -1;
}
static void rpcOpWait(void *, uint32_t ms) { (void)waitVar(&gSens.rpcEvents, ms ? ms : 1u); }
static void rpcOpTrace(void *, const char *line)
{
    if (line && line[0]) {
        strlcpy(gSens.lastNote, line, sizeof(gSens.lastNote));
        printf("TB710FU ALS: %s\n", line);
    }
}
static void rpcOpPublish(void *) { dsb(); }
static int rpcOpPrepare(void *) { return applySensorSmmu(); }
static int rpcOpPackSize(void *, uint64_t *size)
{
    const int32_t st = __atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE);
    if (st < 0) return SsrPackNotYet;
    if (st == 0) { *size = gSens.packSize; return SsrPackOk; }
    *size = 0;
    return st == 1 ? SsrPackAbsent : SsrPackError;
}
static int rpcOpPackRead(void *, uint64_t offset, void *to, uint32_t length)
{
    if (!gSens.packBuf || offset > gSens.packSize || length > gSens.packSize - offset) return -1;
    memcpy(to, gSens.packBuf + offset, length);
    return 0;
}
static void *rpcOpAlloc(void *, uint32_t bytes) { return IOMallocData(bytes); }
static int rpcOpAdmit(void *)
{
    if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) return 0;
    return 1;
}
static int rpcOpTellable(void *)
{
    if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) return 0;
    if (tb710fu_adsp_is_ready && !tb710fu_adsp_is_ready()) return 0;
    return 1;
}

static const SsrOps kRpcOps = {
    nullptr, rpcOpNow, rpcOpSend, rpcOpWait, rpcOpTrace, rpcOpPublish,
    rpcOpPrepare, rpcOpPackSize, rpcOpPackRead, rpcOpAlloc, rpcOpAdmit, rpcOpTellable,
};

static bool loadPackFallbackVfs()
{
    if (!tb710fu_fw_open || !tb710fu_fw_read || !tb710fu_fw_close) return false;
    void *fh = nullptr;
    uint64_t fsz = 0;
    if (tb710fu_fw_open(kPackFallbackPath, &fh, &fsz) != 0 || !fh || !fsz || fsz > 16u * 1024u * 1024u) {
        if (fh) tb710fu_fw_close(fh);
        return false;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData((vm_size_t)fsz));
    if (!buf) {
        tb710fu_fw_close(fh);
        return false;
    }
    const int rc = tb710fu_fw_read(fh, 0, buf, (size_t)fsz);
    tb710fu_fw_close(fh);
    if (rc != 0) {
        IOFreeData(buf, (vm_size_t)fsz);
        return false;
    }
    gSens.packBuf = buf;
    gSens.packSize = fsz;
    return true;
}

static void rpcWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb710fu-als-rpc");

    // Wait for ADSP GLINK to come up (up to 30 s)
    for (unsigned i = 0; i < 300; ++i) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            thread_terminate(current_thread());
            return;
        }
        if (tb710fu_adsp_is_ready && tb710fu_adsp_is_ready()) break;
        IOSleep(100);
    }

    // If sensors.pack wasn't in NGPUADD2, try VFS fallback once root settles
    if (__atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE) < 0) {
        bool ok = false;
        for (unsigned tries = 0; tries < 20 && !ok; ++tries) {
            ok = loadPackFallbackVfs();
            if (!ok) IOSleep(500);
        }
        __atomic_store_n(&gSens.packState, ok ? 0 : 1, __ATOMIC_RELEASE);
    }

    // Map 8 MiB FastRPC arena in unused CDSP carveout (0x9ca00000, <4 GiB)
    IODeviceMemory *m = IODeviceMemory::withRange(kArenaPa, SSR_ARENA_BYTES);
    gSens.arenaMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    gSens.bounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
    gSens.shadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
    if (!gSens.arenaMap || !gSens.bounce || !gSens.shadow || !gSens.rpcCore) {
        strlcpy(gSens.lastNote, "arena/shadow alloc failed", sizeof(gSens.lastNote));
        thread_terminate(current_thread());
        return;
    }
    gSens.arena = reinterpret_cast<uint8_t *>(gSens.arenaMap->getVirtualAddress());
    volatile uint64_t *z = reinterpret_cast<volatile uint64_t *>(gSens.arena);
    for (uint64_t i = 0; i < SSR_ARENA_BYTES / 8u; ++i) z[i] = 0;
    dsb();

    const SsrConfig cfg = {
        gSens.arena, kArenaPa, SSR_ARENA_BYTES, gSens.bounce,
        1u /* process id */, kContextBank, 1u /* rationed log */,
        SSR_FRAME_META, 0u /* ladder enabled */, SSR_DEADLINE_MS, gSens.shadow,
    };
    ssr_core_init(gSens.rpcCore, &kRpcOps, &cfg);
    if (__atomic_load_n(&gSens.rpcLinkUp, __ATOMIC_ACQUIRE)) {
        ssr_core_channel(gSens.rpcCore, 1);
    }

    while (ssr_core_step(gSens.rpcCore)) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            ssr_core_abort(gSens.rpcCore, "ADSP fatal");
            break;
        }
    }
    thread_terminate(current_thread());
}

// ---------------------------------------------------------------------------
// QRTR ("IPCRTR") + QCOM_SERVLOC_SERVICE (0x40) + SNS_CLIENT_SVC (400 / 0x190)
// ---------------------------------------------------------------------------
static void qrtrLinkState(void *, int up)
{
    // Both callbacks run on the same GLINK thread. Keep the edge even when
    // a close and reopen are coalesced into a single SSC worker wakeup.
    const uint32_t epoch = __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_RELAXED);
    if ((epoch & 1u) != (up ? 1u : 0u))
        __atomic_store_n(&gSens.qrtrEpoch, epoch + 1u, __ATOMIC_RELEASE);
    wakeVar(&gSens.qrtrEvents, kEvQrtrUp);
}

static void qrtrLinkReceive(void *, const uint8_t *data, uint32_t length)
{
    if (!gSens.qrtrRing || !length || length > sizeof(gSens.qrtrRing[0].data)) return;
    const uint32_t epoch = __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_RELAXED);
    if (!(epoch & 1u)) return;
    const uint32_t head = __atomic_load_n(&gSens.qrtrRingHead, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&gSens.qrtrRingTail, __ATOMIC_ACQUIRE);
    if (head - tail >= kQrtrRingSlots) {
        gSens.qrtrDropped++;
        return;
    }
    QrtrPkt &slot = gSens.qrtrRing[head % kQrtrRingSlots];
    slot.epoch = epoch;
    slot.arrivalMs = nowMs();
    memcpy(slot.data, data, length);
    slot.len = length;
    __atomic_store_n(&gSens.qrtrRingHead, head + 1u, __ATOMIC_RELEASE);
    wakeVar(&gSens.qrtrEvents, kEvQrtrRx);
}

static int qrtrSendPacket(void *, const uint8_t *packet, uint32_t length)
{
    if (gSens.qrtrWorkerEpoch != __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE) ||
        !(gSens.qrtrWorkerEpoch & 1u)) return -1;
    // QRTR v1 emits the type at offset 4. Count both our initial HELLO
    // and the router's automatic reply to a peer HELLO as attempts.
    if (length >= QCOM_QRTR_HEADER && packet[4] == QCOM_QRTR_HELLO) {
        gSens.qrtrHelloTried = true;
        gSens.qrtrLastHelloMs = nowMs();
    }
    return (gSens.qrtrLink && tb710fu_power_link_send(gSens.qrtrLink, packet, length) == 0) ? 0 : -1;
}

static void onServlocReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                             const uint8_t *data, uint32_t length)
{
    gSens.servlocReqs++;
    uint8_t reply[512];
    const uint32_t n = qcom_servloc_answer(kDomains, (unsigned)(sizeof(kDomains) / sizeof(kDomains[0])),
                                           data, length, reply, sizeof(reply));
    if (n) {
        if (qcom_qrtr_send_data(q, port, node, from, reply, n) == 0) {
            gSens.servlocAns++;
        }
    }
}

static bool sendSscRequest(const SscSuid *suid, uint32_t msgId, const uint8_t *payload, uint32_t payloadLen)
{
    if (!gSens.snsUp) return false;
    uint8_t reqPb[256];
    const uint32_t pbLen = ssc_build_request(reqPb, sizeof(reqPb), suid, msgId,
                                             SSC_DELIVERY_NO_WAKEUP, payload, payloadLen, -1);
    if (!pbLen) return false;
    uint8_t qmiBuf[320];
    const uint16_t txn = gSens.qmiTxn++;
    // Do not leave a lost ALS reply armed across transaction ID reuse.
    if (gSens.alsReplyPending && gSens.alsTxn == txn) gSens.alsReplyPending = false;
    const uint32_t qmiLen = ssc_build_qmi_request(qmiBuf, sizeof(qmiBuf), txn, reqPb, pbLen, -1);
    if (!qmiLen) return false;
    if (qcom_qrtr_send_data(&gSens.qrtr, kQrtrSscPort, gSens.snsNode, gSens.snsPort, qmiBuf, qmiLen) == 0) {
        gSens.qmiTx++;
        return true;
    }
    return false;
}

// Stream liveness controls the three-second SSC retry. Readers expire a
// vector after one second without changing the subscription schedule.
static void invalidateMotionSamples(bool accel, bool gravity)
{
    if (accel) {
        publishMotion(gSens.accelSample, 0, 0, 0, 0);
        __atomic_store_n(&gSens.accelValid, 0u, __ATOMIC_RELEASE);
    }
    if (gravity) {
        publishMotion(gSens.gravSample, 0, 0, 0, 0);
        __atomic_store_n(&gSens.gravValid, 0u, __ATOMIC_RELEASE);
    }
}

static void resetMotionSubscriptions(bool forgetSuids)
{
    gSens.accelSubSent = gSens.accelConfigTried = false;
    gSens.gravSubSent = gSens.gravConfigTried = false;
    invalidateMotionSamples(true, true);
    if (forgetSuids) {
        gSens.accelSuidSent = gSens.accelSuidFound = false;
        gSens.gravSuidSent = gSens.gravSuidFound = false;
    }
}

static bool motionRetryDue(uint64_t now, uint64_t last)
{
    return now >= last && now - last >= 3000u;
}

static void requestMotionStream(SscStop &stop, const SscSuid &suid, uint32_t rate, uint64_t now,
                                uint64_t &last, bool &tried, bool &sent, const volatile uint32_t &valid)
{
    if (!stop.canConfigure(suid)) return;
    if (tried && (__atomic_load_n(&valid, __ATOMIC_ACQUIRE) || !motionRetryDue(now, last))) return;
    uint8_t cfg[16];
    const uint32_t n = ssc_build_sensor_config(cfg, sizeof(cfg), rate);
    // A rejected send must neither arm reception nor revoke a previous
    // successful request whose first report may still be in flight.
    if (n && sendSscRequest(&suid, SSC_MSG_SENSOR_CONFIG, cfg, n)) {
        sent = true;
        stop.pending = false;
    }
    tried = true;
    last = now;
}

static void resetAlsDelivery()
{
    gSens.alsHidSeeded = gSens.alsHidPending = gSens.alsHidRetry = false;
}

// SSC worker only. Coalesce small changes inside the HID Report Interval,
// capped at the 200 ms default. Keep the STK6B9X reading and kernel loop
// at full precision. The first sample, a crossing through zero or a step
// of 1 lux or 12.5% always bypasses the quiet window.
static void deliverAls(uint32_t mlux, uint64_t now, bool fresh)
{
    const uint32_t requested = tb710fu_hid_als_cache(mlux);
    gSens.alsHidRequested = requested;
    if (!tb710fu_hid_als_ready()) {
        resetAlsDelivery();
        gSens.alsHidPending = true;
        return;
    }
    const uint32_t interval = requested < 200u ? requested : 200u;
    const uint32_t old = gSens.alsHidAnchor;
    const uint32_t diff = old > mlux ? old - mlux : mlux - old;
    const bool quiet = !diff || (mlux && diff < 1000u && diff * 8u < old);
    const bool forward = now >= gSens.alsHidLastMs;
    const uint64_t elapsed = now - gSens.alsHidLastMs;
    if (gSens.alsHidRetry && !fresh && forward && elapsed < 200u) return;
    if (gSens.alsHidSeeded && quiet && forward && elapsed < interval) {
        // A quiet excursion that returned to the last published value
        // needs no trailing report. There is no additional timer.
        gSens.alsHidPending = diff != 0;
        if (fresh) ++gSens.alsHidDeferred;
        return;
    }
    gSens.alsHidLastMs = now;
    if (tb710fu_hid_als_report(mlux)) {
        gSens.alsHidAnchor = mlux;
        gSens.alsHidSeeded = true;
        gSens.alsHidPending = gSens.alsHidRetry = false;
        ++gSens.alsHidPushes;
    } else {
        // Permit one retry for the last sample of an on-change stream.
        // A disconnected HID consumer must not start a polling loop.
        gSens.alsHidSeeded = false;
        gSens.alsHidPending = fresh || !gSens.alsHidRetry;
        gSens.alsHidRetry = gSens.alsHidPending;
        ++gSens.alsHidErrors;
    }
}

static void invalidateAlsSource()
{
    gSens.alsReplyPending = false;
    gSens.subSent = gSens.subAcked = gSens.alsConfigTried = false;
    resetAlsDelivery();
    __atomic_store_n(&gSens.alsLastMlux, -1, __ATOMIC_RELEASE);
}

static void onSscReceive(void *, QcomQrtr *q, uint32_t, uint32_t node, uint32_t from,
                         const uint8_t *data, uint32_t length)
{
    SscQmi m{};
    if (ssc_qmi_parse(data, length, &m) != 0) return;
    const int idx = qcom_qrtr_find_remote(q, SSC_QMI_SERVICE);
    if (!gSens.snsUp || idx < 0 ||
        gSens.qrtrWorkerEpoch != __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE) ||
        node != gSens.snsNode || from != gSens.snsPort ||
        node != q->remote[idx].node || from != q->remote[idx].port) return;
    if (m.type == SSC_QMI_RESPONSE && m.message == SSC_QMI_REQ) {
        SscResponse r{};
        if (ssc_qmi_response(&m, &r) == 0) {
            gSens.qmiRxResp++;
            if (gSens.alsReplyPending && m.transaction == gSens.alsTxn) {
                gSens.alsReplyPending = false;
                gSens.subAcked = ssc_response_ok(&r);
                if (!gSens.subAcked) {
                    // A previous live stream might still need a disable.
                    // Do not let cached pre-blank lux suppress the retry.
                    gSens.alsStop.retire(gSens.alsSuid, gSens.subSent);
                    gSens.subSent = false;
                    resetAlsDelivery();
                    gSens.alsConfigMs = nowMs();
                    __atomic_store_n(&gSens.alsLastMlux, -1, __ATOMIC_RELEASE);
                }
            }
        }
        return;
    }
    if (m.type == SSC_QMI_INDICATION && (m.message == SSC_QMI_REPORT || m.message == SSC_QMI_JUMBO_REPORT)) {
        int hasClient = 0;
        uint64_t clientId = 0;
        const uint8_t *evMsg = nullptr;
        uint32_t evLen = 0;
        if (ssc_qmi_report(&m, &hasClient, &clientId, &evMsg, &evLen) != 0) return;
        gSens.qmiRxInd++;
        SscEvents evs{};
        if (ssc_events_open(&evs, evMsg, evLen) != 0) return;
        const bool liveSource = !gSens.screenPaused && !tb710fu_backlight_is_off();
        SscEvent ev{};
        while (ssc_events_next(&evs, &ev) == 1) {
            if (ssc_suid_equal(&evs.suid, &ssc_suid_lookup) && ev.msg_id == SSC_MSG_SUID_EVENT) {
                SscSuidEvent se{};
                if (ssc_parse_suid_event(ev.payload, ev.length, &se) == 0 && se.count > 0) {
                    if (strcmp(se.data_type, "ambient_light") == 0) {
                        if (gSens.suidFound && !ssc_suid_equal(&gSens.alsSuid, &se.suid[0])) {
                            gSens.alsStop.retire(gSens.alsSuid, gSens.subSent);
                            invalidateAlsSource();
                        }
                        gSens.alsSuid = se.suid[0];
                        gSens.suidFound = true;
                        printf("TB710FU Sensors: found ambient_light SUID %016llx:%016llx (count=%u)\n",
                               (unsigned long long)gSens.alsSuid.high,
                               (unsigned long long)gSens.alsSuid.low, se.count);
                    } else if (strcmp(se.data_type, "accel") == 0) {
                        // Discovery requests register for changes. A new
                        // default SUID needs its own configuration and data.
                        if (gSens.accelSuidFound && !ssc_suid_equal(&gSens.accelSuid, &se.suid[0])) {
                            gSens.accelStop.retire(gSens.accelSuid, gSens.accelSubSent);
                            gSens.accelSubSent = gSens.accelConfigTried = false;
                            invalidateMotionSamples(true, false);
                        }
                        gSens.accelSuid = se.suid[0];
                        gSens.accelSuidFound = true;
                        printf("TB710FU Sensors: found accel SUID %016llx:%016llx (count=%u)\n",
                               (unsigned long long)gSens.accelSuid.high,
                               (unsigned long long)gSens.accelSuid.low, se.count);
                    } else if (strcmp(se.data_type, "gravity") == 0) {
                        if (gSens.gravSuidFound && !ssc_suid_equal(&gSens.gravSuid, &se.suid[0])) {
                            gSens.gravStop.retire(gSens.gravSuid, gSens.gravSubSent);
                            gSens.gravSubSent = gSens.gravConfigTried = false;
                            invalidateMotionSamples(false, true);
                        }
                        gSens.gravSuid = se.suid[0];
                        gSens.gravSuidFound = true;
                        printf("TB710FU Sensors: found gravity SUID %016llx:%016llx (count=%u)\n",
                               (unsigned long long)gSens.gravSuid.high,
                               (unsigned long long)gSens.gravSuid.low, se.count);
                    } else if (strcmp(se.data_type, "gyro") == 0) {
                        if (gSens.gyroSuidFound && !ssc_suid_equal(&gSens.gyroSuid, &se.suid[0])) {
                            gSens.gyroStop.retire(gSens.gyroSuid, gSens.gyroSubSent);
                            gSens.gyroSubSent = gSens.gyroConfigTried = false;
                            __atomic_store_n(&gSens.gyroValid, 0u, __ATOMIC_RELEASE);
                        }
                        gSens.gyroSuid = se.suid[0];
                        gSens.gyroSuidFound = true;
                        printf("TB710FU Sensors: found gyro SUID %016llx:%016llx (count=%u)\n",
                               (unsigned long long)gSens.gyroSuid.high,
                               (unsigned long long)gSens.gyroSuid.low, se.count);
                    }
                }
            } else if (liveSource && gSens.subSent && gSens.suidFound && ssc_suid_equal(&evs.suid, &gSens.alsSuid) &&
                       ev.msg_id == SSC_MSG_SENSOR_EVENT) {
                SscSensorEvent se{};
                if (ssc_parse_sensor_event(ev.payload, ev.length, &se) == 0 && se.count >= 1) {
                    gSens.alsLastRawBits = se.data[0];
                    gSens.alsLastStatus = (uint32_t)se.status;
                    uint32_t mlux = 0;
                    if (floatBitsToMilliLux(se.data[0], &mlux)) {
                        gSens.alsEvents++;
                        __atomic_store_n(&gSens.alsLastMlux, (int32_t)mlux, __ATOMIC_RELEASE);
                        tb710fu_backlight_auto_lux(mlux);
                        deliverAls(mlux, nowMs(), true);
                    }
                }
            } else if (liveSource && gSens.accelSubSent && gSens.accelSuidFound && ssc_suid_equal(&evs.suid, &gSens.accelSuid) &&
                       ev.msg_id == SSC_MSG_SENSOR_EVENT) {
                SscSensorEvent se{};
                int32_t x = 0, y = 0, z = 0;
                if (ssc_parse_sensor_event(ev.payload, ev.length, &se) == 0 && se.count >= 3 &&
                    floatBitsToMilli(se.data[0], &x) && floatBitsToMilli(se.data[1], &y) &&
                    floatBitsToMilli(se.data[2], &z)) {
                    if (!tbMotionFresh(nowMs(), gSens.qrtrArrivalMs)) continue;
                    gSens.accelEvents++;
                    gSens.accelLastSampleMs = gSens.qrtrArrivalMs;
                    publishMotion(gSens.accelSample, gSens.qrtrArrivalMs, x, y, z);
                    __atomic_store_n(&gSens.accelValid, 1u, __ATOMIC_RELEASE);
                    if (tb710fu_hid_accel_ready()) {
                        tb710fu_hid_accel_report(mms2ToMilliG(x), mms2ToMilliG(y), mms2ToMilliG(z));
                        gSens.accelHidPushes++;
                    }
                }
            } else if (liveSource && gSens.gravSubSent && gSens.gravSuidFound && ssc_suid_equal(&evs.suid, &gSens.gravSuid) &&
                       ev.msg_id == SSC_MSG_SENSOR_EVENT) {
                SscSensorEvent se{};
                int32_t x = 0, y = 0, z = 0;
                if (ssc_parse_sensor_event(ev.payload, ev.length, &se) == 0 && se.count >= 3 &&
                    floatBitsToMilli(se.data[0], &x) && floatBitsToMilli(se.data[1], &y) &&
                    floatBitsToMilli(se.data[2], &z)) {
                    if (!tbMotionFresh(nowMs(), gSens.qrtrArrivalMs)) continue;
                    gSens.gravEvents++;
                    gSens.gravLastSampleMs = gSens.qrtrArrivalMs;
                    publishMotion(gSens.gravSample, gSens.qrtrArrivalMs, x, y, z);
                    __atomic_store_n(&gSens.gravValid, 1u, __ATOMIC_RELEASE);
                }
            } else if (liveSource && gSens.gyroSubSent && gSens.gyroSuidFound && ssc_suid_equal(&evs.suid, &gSens.gyroSuid) &&
                       ev.msg_id == SSC_MSG_SENSOR_EVENT) {
                SscSensorEvent se{};
                int32_t x = 0, y = 0, z = 0;
                if (ssc_parse_sensor_event(ev.payload, ev.length, &se) == 0 && se.count >= 3 &&
                    floatBitsToMilli(se.data[0], &x) && floatBitsToMilli(se.data[1], &y) &&
                    floatBitsToMilli(se.data[2], &z)) {
                    gSens.gyroEvents++;
                    __atomic_store_n(&gSens.gyroMrads[0], x, __ATOMIC_RELEASE);
                    __atomic_store_n(&gSens.gyroMrads[1], y, __ATOMIC_RELEASE);
                    __atomic_store_n(&gSens.gyroMrads[2], z, __ATOMIC_RELEASE);
                    __atomic_store_n(&gSens.gyroValid, 1u, __ATOMIC_RELEASE);
                }
            }
        }
    }
}

// Keep only locally refused requests. Discovery can change the default
// SUID while the display is dark, so retry the original subscription.
static void serviceStop(SscStop &stop, const SscSuid &current, bool wanted, uint64_t now)
{
    if (!stop.pending) return;
    // A refused reconfiguration cannot cancel the previous obligation
    // to stop this stream if the display goes dark again or its ID changes.
    if (wanted && ssc_suid_equal(&stop.id, &current)) return;
    if (stop.tried && !motionRetryDue(now, stop.lastMs)) return;
    stop.tried = true;
    stop.lastMs = now;
    stop.pending = !sendSscRequest(&stop.id, SSC_MSG_DISABLE_REQ, nullptr, 0);
}

static bool stopsPending()
{
    return gSens.alsStop.pending || gSens.accelStop.pending ||
           gSens.gravStop.pending || gSens.gyroStop.pending;
}

static void resetSscProvider()
{
    gSens.alsStop = gSens.accelStop = gSens.gravStop = gSens.gyroStop = {};
    gSens.snsUp = false;
    gSens.suidSent = gSens.suidFound = false;
    invalidateAlsSource();
    resetMotionSubscriptions(true);
    gSens.gyroSuidSent = gSens.gyroSuidFound = gSens.gyroSubSent = false;
    gSens.gyroConfigTried = false;
    __atomic_store_n(&gSens.gyroValid, 0u, __ATOMIC_RELEASE);
}

static void updateSscProvider()
{
    const int idx = qcom_qrtr_find_remote(&gSens.qrtr, SSC_QMI_SERVICE);
    if (idx < 0) {
        if (gSens.snsUp) resetSscProvider();
        return;
    }
    const auto &server = gSens.qrtr.remote[idx];
    if (gSens.snsUp && gSens.snsNode == server.node && gSens.snsPort == server.port) return;
    resetSscProvider();
    gSens.snsUp = true;
    gSens.snsNode = server.node;
    gSens.snsPort = server.port;
    printf("TB710FU Sensors: SNS_CLIENT_SVC (0x190) announced at %u:%u\n", server.node, server.port);
}

static void serviceSensorQrtr()
{
    auto &q = gSens.qrtr;
    const uint32_t epoch = __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE);
    if (gSens.qrtrWorkerEpoch != epoch) {
        // Keep local services, client callbacks and lifetime counters.
        gSens.qrtrWorkerEpoch = epoch;
        gSens.qrtrHelloTried = false;
        q.hello_sent = q.hello_received = 0;
        q.remote_node = QCOM_QRTR_NODE_BROADCAST;
        q.remote_count = 0;
        q.resume_owed = 0;
        resetSscProvider();
    }

    while (gSens.qrtrRing) {
        const uint32_t tail = __atomic_load_n(&gSens.qrtrRingTail, __ATOMIC_RELAXED);
        const uint32_t head = __atomic_load_n(&gSens.qrtrRingHead, __ATOMIC_ACQUIRE);
        if (tail == head || epoch != __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE)) break;
        const QrtrPkt &slot = gSens.qrtrRing[tail % kQrtrRingSlots];
        if (slot.epoch == epoch) {
            const uint32_t count = q.remote_count;
            gSens.qrtrArrivalMs = slot.arrivalMs;
            (void)qcom_qrtr_receive(&q, slot.data, slot.len);
            // Observe a withdrawal even if the same node:port returns in this drain.
            if (q.remote_count < count && gSens.snsUp) updateSscProvider();
        }
        __atomic_store_n(&gSens.qrtrRingTail, tail + 1u, __ATOMIC_RELEASE);
    }
    if (!(epoch & 1u) || epoch != __atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE)) {
        if (gSens.snsUp) resetSscProvider();
        return;
    }
    // qcom_qrtr_start sets hello_sent only when the transport accepts the
    // packet. Poll handles RESUME_TX only. Let a queued peer HELLO go first.
    if (!q.hello_sent && (!gSens.qrtrHelloTried || motionRetryDue(nowMs(), gSens.qrtrLastHelloMs)))
        qcom_qrtr_start(&q);
    (void)qcom_qrtr_poll(&q);
    updateSscProvider();
}

// The event word also carries QRTR link/RX notifications. Never extend
// a deadline while a disable request, HELLO or RESUME_TX needs service.
static uint32_t sscWaitMs(bool panelOff, bool ramping)
{
    if (!panelOff) return ramping ? 100u : 250u;
    const bool stable = gSens.snsUp && gSens.screenPaused && !stopsPending() &&
                        gSens.qrtr.hello_sent && !gSens.qrtr.resume_owed;
    __atomic_fetch_add(stable ? &gSscDarkLong : &gSscDarkRetry, 1u, __ATOMIC_RELAXED);
    return stable ? 5000u : 1000u;
}

static void sscWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb710fu-als-ssc");
    qcom_qrtr_init(&gSens.qrtr, kQrtrLocalNode, qrtrSendPacket, nullptr);
    (void)qcom_qrtr_add_service(&gSens.qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE,
                                kQrtrLocatorPort, onServlocReceive, nullptr);
    (void)qcom_qrtr_add_client(&gSens.qrtr, kQrtrSscPort, onSscReceive, nullptr);

    bool ramping = false;

    for (;;) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            IOSleep(1000);
            continue;
        }
        const bool panelOff = tb710fu_backlight_is_off();
        (void)waitVar(&gSens.qrtrEvents, sscWaitMs(panelOff, ramping));

        serviceSensorQrtr();
        const bool motionOnline = gSens.snsUp;
        const uint64_t now = nowMs();
        const bool screenOffNow = tb710fu_backlight_is_off();
        if (gSens.snsUp) {
            if (screenOffNow && !gSens.screenPaused) {
                // Pause streaming IMU/ALS subscriptions while the panel is dark so ADSP + QRTR
                // stop waking APPS at 30-50 Hz throughout standby.
                gSens.alsStop.retire(gSens.alsSuid, gSens.subSent);
                gSens.accelStop.retire(gSens.accelSuid, gSens.accelSubSent);
                gSens.gravStop.retire(gSens.gravSuid, gSens.gravSubSent);
                gSens.gyroStop.retire(gSens.gyroSuid, gSens.gyroSubSent);
                gSens.subSent = gSens.subAcked = gSens.alsReplyPending = false;
                gSens.alsConfigTried = false;
                resetAlsDelivery();
                resetMotionSubscriptions(false);
                gSens.gyroSubSent = gSens.gyroConfigTried = false;
                __atomic_store_n(&gSens.gyroValid, 0u, __ATOMIC_RELEASE);
                gSens.screenPaused = true;
            } else if (!screenOffNow && gSens.screenPaused) {
                gSens.screenPaused = false;
                // The cached pre-blank value is not proof that the new
                // subscription returned a sample. Keep GET_REPORT cached.
                __atomic_store_n(&gSens.alsLastMlux, -1, __ATOMIC_RELEASE);
                gSens.suidSent = false;
                gSens.accelLastReqMs = 0;
                gSens.gravLastReqMs = 0;
                gSens.gyroLastReqMs = 0;
            }
            if (stopsPending()) {
                serviceStop(gSens.alsStop, gSens.alsSuid, !screenOffNow, now);
                serviceStop(gSens.accelStop, gSens.accelSuid, !screenOffNow, now);
                serviceStop(gSens.gravStop, gSens.gravSuid, !screenOffNow, now);
                serviceStop(gSens.gyroStop, gSens.gyroSuid, !screenOffNow && gSens.gyroEnabled, now);
            }
        }
        if (gSens.snsUp && !screenOffNow) {
            // 1. Ambient light (STK6B9X, on-change)
            if (!gSens.suidFound && (!gSens.suidSent || motionRetryDue(now, gSens.alsSuidAttemptMs))) {
                uint8_t suidReq[64];
                const uint32_t n = ssc_build_suid_req(suidReq, sizeof(suidReq), "ambient_light", 1, 1);
                if (n) {
                    gSens.suidSent = true;
                    gSens.alsSuidAttemptMs = now;
                    sendSscRequest(&ssc_suid_lookup, SSC_MSG_SUID_REQ, suidReq, n);
                }
            } else if (gSens.suidFound && gSens.alsStop.canConfigure(gSens.alsSuid) && (!gSens.subSent ||
                       (!gSens.subAcked && __atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE) < 0)) &&
                       (!gSens.alsConfigTried || motionRetryDue(now, gSens.alsConfigMs))) {
                // A transport refusal on resume is not a subscription. Back
                // off independently of requests to the other SSC sensors.
                gSens.alsConfigTried = true;
                gSens.alsConfigMs = now;
                const uint16_t txn = gSens.qmiTxn;
                if (sendSscRequest(&gSens.alsSuid, SSC_MSG_ON_CHANGE_CONFIG, nullptr, 0)) {
                    gSens.alsTxn = txn;
                    gSens.alsReplyPending = true;
                    gSens.subAcked = false;
                    gSens.subSent = true;
                    gSens.alsStop.pending = false;
                }
            }

            // A streaming sensor can go silent without a link or SUID change.
            // Expire both before falling back so a stale vector never wins.
            if (motionOnline) {
                const bool accelStale = __atomic_load_n(&gSens.accelValid, __ATOMIC_ACQUIRE) &&
                    motionRetryDue(now, gSens.accelLastSampleMs);
                const bool gravStale = __atomic_load_n(&gSens.gravValid, __ATOMIC_ACQUIRE) &&
                    motionRetryDue(now, gSens.gravLastSampleMs);
                if (accelStale || gravStale) invalidateMotionSamples(accelStale, gravStale);
            }

            // 2. Physical 3-axis Accelerometer ("accel", 20 Hz)
            if (motionOnline && !gSens.accelSuidFound && (!gSens.accelSuidSent || motionRetryDue(now, gSens.accelLastReqMs))) {
                uint8_t suidReq[64];
                const uint32_t n = ssc_build_suid_req(suidReq, sizeof(suidReq), "accel", 1, 1);
                if (n) {
                    sendSscRequest(&ssc_suid_lookup, SSC_MSG_SUID_REQ, suidReq, n);
                    gSens.accelSuidSent = true;
                    gSens.accelLastReqMs = now;
                }
            } else if (motionOnline && gSens.accelSuidFound) {
                requestMotionStream(gSens.accelStop, gSens.accelSuid, kAccelRate20HzBits, now, gSens.accelLastReqMs,
                                    gSens.accelConfigTried, gSens.accelSubSent, gSens.accelValid);
            }

            // 3. Fused Gravity Vector ("gravity", 10 Hz)
            if (motionOnline && !gSens.gravSuidFound && (!gSens.gravSuidSent || motionRetryDue(now, gSens.gravLastReqMs))) {
                uint8_t suidReq[64];
                const uint32_t n = ssc_build_suid_req(suidReq, sizeof(suidReq), "gravity", 1, 1);
                if (n) {
                    sendSscRequest(&ssc_suid_lookup, SSC_MSG_SUID_REQ, suidReq, n);
                    gSens.gravSuidSent = true;
                    gSens.gravLastReqMs = now;
                }
            } else if (motionOnline && gSens.gravSuidFound) {
                requestMotionStream(gSens.gravStop, gSens.gravSuid, kGravRate10HzBits, now, gSens.gravLastReqMs,
                                    gSens.gravConfigTried, gSens.gravSubSent, gSens.gravValid);
            }

            // 4. Physical 3-axis Gyroscope ("gyro", 20 Hz; opt-in via tb710fu-gyro=1)
            if (gSens.gyroEnabled) {
                if (!gSens.gyroSuidFound && (!gSens.gyroSuidSent || motionRetryDue(now, gSens.gyroLastReqMs))) {
                    uint8_t suidReq[64];
                    const uint32_t n = ssc_build_suid_req(suidReq, sizeof(suidReq), "gyro", 1, 1);
                    if (n) {
                        sendSscRequest(&ssc_suid_lookup, SSC_MSG_SUID_REQ, suidReq, n);
                        gSens.gyroSuidSent = true;
                        gSens.gyroLastReqMs = now;
                    }
                } else if (gSens.gyroSuidFound) {
                    requestMotionStream(gSens.gyroStop, gSens.gyroSuid, kAccelRate20HzBits, now, gSens.gyroLastReqMs,
                                        gSens.gyroConfigTried, gSens.gyroSubSent, gSens.gyroValid);
                }
            }
        }

        // Seed AppleHIDALS.plugin on late attachment and flush the last
        // deferred value on an existing worker pass, even if SSC goes quiet.
        if (gSens.alsHidPending && gSens.subSent && !screenOffNow &&
            tb710fu_hid_als_ready() && !tb710fu_backlight_is_off()) {
            const int32_t mlux = __atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE);
            if (mlux >= 0) deliverAls((uint32_t)mlux, nowMs(), false);
        }

        ramping = !screenOffNow && tb710fu_backlight_auto_tick();
    }
}

} // namespace

extern "C" void tb710fu_ssc_idle_counts(uint32_t *stable, uint32_t *retry)
{
    *stable = __atomic_load_n(&gSscDarkLong, __ATOMIC_RELAXED);
    *retry = __atomic_load_n(&gSscDarkRetry, __ATOMIC_RELAXED);
}

extern "C" void tb710fu_sensors_panel_changed(void)
{
    wakeVar(&gSens.qrtrEvents, kEvPanel);
}

extern "C" void tb710fu_sensors_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("tb710fu-als", &enabled, sizeof(enabled)) || !enabled)
        return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gSens.started, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    // 1. Synchronously pre-inflate sensors.pack from NGPUADD2 BEFORE native_gpu_addon_release()
    if (tb710fu_fw_open_addon && tb710fu_fw_read && tb710fu_fw_close) {
        void *fh = nullptr;
        uint64_t fsz = 0;
        if (tb710fu_fw_open_addon("sensors.pack", &fh, &fsz) == 0 && fh && fsz && fsz <= 16u * 1024u * 1024u) {
            uint8_t *buf = static_cast<uint8_t *>(IOMallocData((vm_size_t)fsz));
            if (buf && tb710fu_fw_read(fh, 0, buf, (size_t)fsz) == 0) {
                gSens.packBuf = buf;
                gSens.packSize = fsz;
                gSens.packFromAddon = true;
                __atomic_store_n(&gSens.packState, 0, __ATOMIC_RELEASE);
                printf("TB710FU ALS: pre-inflated sensors.pack from addon (%llu bytes)\n",
                       (unsigned long long)fsz);
            } else if (buf) {
                IOFreeData(buf, (vm_size_t)fsz);
            }
            tb710fu_fw_close(fh);
        }
    }

    unsigned gyroEn = 0;
    PE_parse_boot_argn("tb710fu-gyro", &gyroEn, sizeof(gyroEn));
    gSens.gyroEnabled = gyroEn != 0u;

    // 2. Allocate core structures and register GLINK channels immediately so ADSP OPENs are answered
    gSens.rpcCore  = static_cast<SsrCore *>(IOMallocZeroData(sizeof(SsrCore)));
    gSens.qrtrRing = static_cast<QrtrPkt *>(IOMallocZeroData(sizeof(QrtrPkt) * kQrtrRingSlots));
    if (!gSens.rpcCore || !gSens.qrtrRing) {
        if (gSens.rpcCore) { IOFreeData(gSens.rpcCore, sizeof(SsrCore)); gSens.rpcCore = nullptr; }
        if (gSens.qrtrRing) { IOFreeData(gSens.qrtrRing, sizeof(QrtrPkt) * kQrtrRingSlots); gSens.qrtrRing = nullptr; }
        return;
    }

    static const Tb710fuPowerLinkClient kRpcClient  = {rpcLinkState, rpcLinkReceive};
    static const Tb710fuPowerLinkClient kQrtrClient = {qrtrLinkState, qrtrLinkReceive};
    gSens.rpcLink  = tb710fu_power_link_acquire(SSR_CHANNEL, 512u, 16u, &kRpcClient, nullptr);
    gSens.qrtrLink = tb710fu_power_link_acquire("IPCRTR", 1200u, 16u, &kQrtrClient, nullptr);

    // Leave kernel-side auto-brightness disabled by default so macOS CoreBrightness
    // (via AppleUSBALSService + System Settings -> Displays toggle) owns auto-brightness.
    // Users can still opt into the kernel loop via sysctl kern.tb710fu_auto_brightness=1.
    tb710fu_backlight_auto_enable(0);

    thread_t t1 = nullptr, t2 = nullptr;
    if (kernel_thread_start(rpcWorker, nullptr, &t1) == KERN_SUCCESS) thread_deallocate(t1);
    if (kernel_thread_start(sscWorker, nullptr, &t2) == KERN_SUCCESS) thread_deallocate(t2);
}

extern "C" int32_t tb710fu_als_get_mlux(void)
{
    return __atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE);
}

extern "C" int tb710fu_accel_get_mms2(int32_t out[3])
{
    return readMotion(gSens.accelSample, out);
}

extern "C" int tb710fu_gravity_get_mms2(int32_t out[3])
{
    return readMotion(gSens.gravSample, out);
}

extern "C" int tb710fu_gyro_get_mrads(int32_t out[3])
{
    if (!out || !__atomic_load_n(&gSens.gyroValid, __ATOMIC_ACQUIRE)) return -1;
    out[0] = __atomic_load_n(&gSens.gyroMrads[0], __ATOMIC_ACQUIRE);
    out[1] = __atomic_load_n(&gSens.gyroMrads[1], __ATOMIC_ACQUIRE);
    out[2] = __atomic_load_n(&gSens.gyroMrads[2], __ATOMIC_ACQUIRE);
    return 0;
}

extern "C" int32_t tb710fu_orientation_get_deg(void)
{
    int32_t v[3];
    if (tb710fu_gravity_get_mms2(v) && tb710fu_accel_get_mms2(v)) return -1;
    const int32_t x = v[0], y = v[1], z = v[2];
    if (z > 7500 || z < -7500) return -1;
    if ((x > 6500 || x < -6500) && y > -4500 && y < 4500) return x > 0 ? 90 : 270;
    if ((y > 6500 || y < -6500) && x > -4500 && x < 4500) return y > 0 ? 0 : 180;
    return -1;
}

extern "C" size_t tb710fu_sensors_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const SsrStatus st = gSens.rpcCore ? gSens.rpcCore->status : SsrStatus{};
    uint32_t blMlux = 0, blGoal = 0, blCur = 0;
    int32_t blTrim = 0;
    tb710fu_backlight_auto_get_info(&blMlux, &blTrim, &blGoal, &blCur);
    int32_t acc[3] = {0, 0, 0}, grav[3] = {0, 0, 0}, gyro[3] = {0, 0, 0};
    (void)tb710fu_accel_get_mms2(acc);
    (void)tb710fu_gravity_get_mms2(grav);
    (void)tb710fu_gyro_get_mrads(gyro);
    int n = snprintf(dst, cap,
        "TB710FU Sensors: started=%u pack=(st=%d addon=%u bytes=%llu) smmu=0x%x%s%s\n"
        "rpc: ch=%u stage=%d err=%d frame=%s att=%u init=%u rel=%d calls=%u opens=%u miss=%u reads=%u ref=%u%s%s\n"
        "qrtr: ch=%u hello=%u/%u rem=%u servloc=%u/%u sns=%u(%u:%u) tx=%u resp=%u ind=%u\n"
        "als: suid=%u sub=%u/%u ev=%u mlux=%d raw=0x%08x st=%u hid=%u(%u) kauto=%d goal=%u cur=%u trim=%d hid_ms=%u defer=%u errors=%u\n"
        "accel: suid=%u sub=%u ev=%u mms2=(%d,%d,%d) hid=%u(%u)\n"
        "gravity: suid=%u sub=%u ev=%u mms2=(%d,%d,%d) orient=%d\n"
        "gyro: suid=%u sub=%u ev=%u mrads=(%d,%d,%d)\n",
        gSens.started, int(__atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE)),
        unsigned(gSens.packFromAddon), (unsigned long long)gSens.packSize,
        gSens.smmuOkMask, gSens.smmuErr[0] ? " err=" : "", gSens.smmuErr,
        unsigned(__atomic_load_n(&gSens.rpcLinkUp, __ATOMIC_ACQUIRE)),
        st.stage, st.error, ssr_frame_name(st.frame), st.attaches, st.inits, st.release,
        st.calls, st.opens, st.missing, st.reads, st.refused,
        st.note[0] ? " first_miss=" : "", st.note,
        unsigned(__atomic_load_n(&gSens.qrtrEpoch, __ATOMIC_ACQUIRE) & 1u),
        unsigned(gSens.qrtr.hello_sent), unsigned(gSens.qrtr.hello_received), gSens.qrtr.remote_count,
        gSens.servlocReqs, gSens.servlocAns,
        unsigned(gSens.snsUp), gSens.snsNode, gSens.snsPort,
        gSens.qmiTx, gSens.qmiRxResp, gSens.qmiRxInd,
        unsigned(gSens.suidFound), unsigned(gSens.subSent), unsigned(gSens.subAcked),
        gSens.alsEvents, int(__atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE)),
        gSens.alsLastRawBits, gSens.alsLastStatus,
        unsigned(tb710fu_hid_als_ready()), gSens.alsHidPushes,
        tb710fu_backlight_auto_get_enabled(), blGoal, blCur, blTrim,
        gSens.alsHidRequested, gSens.alsHidDeferred, gSens.alsHidErrors,
        unsigned(gSens.accelSuidFound), unsigned(gSens.accelSubSent), gSens.accelEvents,
        acc[0], acc[1], acc[2], unsigned(tb710fu_hid_accel_ready()), gSens.accelHidPushes,
        unsigned(gSens.gravSuidFound), unsigned(gSens.gravSubSent), gSens.gravEvents,
        grav[0], grav[1], grav[2], int(tb710fu_orientation_get_deg()),
        unsigned(gSens.gyroSuidFound), unsigned(gSens.gyroSubSent), gSens.gyroEvents,
        gyro[0], gyro[1], gyro[2]);
    return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
}
