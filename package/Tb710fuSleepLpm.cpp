// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU / SM8650Q-AB Hardware Deep Sleep Telemetry (rpmh-stats@0x0c3f0000),
// PSCI Depth Control (C4 / Cluster-D4 / Cluster-E3), and RPMh Sleep/Wake TCS
// Voter (apps_rsc drv-2 @ 0x17a20000, TCS 3..4 sleep-set, TCS 5..6 wake-set).
//
// Modelled on GuangYiDing/OPPO-Pad-Mini-macOS-Release Opd2515Lpm.cpp &
// Opd2515SleepVotes.h, adapted for SM8650Q-AB (qcom,rpmh-stats-v4 & cmd-db).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "Tb710fuA750/QcomRpmh.h"

extern "C" {
int armcpu_sleep_register_deep(int (*tickSuspend)(void), void (*tickResume)(void));
int armcpu_sleep_psci_control(int set, uint32_t value);
uint32_t armcpu_sleep_wake_after(int set, uint32_t seconds);
int32_t armcpu_sleep_set_osi(uint32_t mode);
uint32_t armcpu_sleep_force_wake_spi(int set, uint32_t intid);
void armcpu_sleep_drop_wake_spi(uint32_t intid);
uint32_t armcpu_gic_spi_status(uint32_t intid);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
int tb710fu_battery_usb_probe(uint32_t op, uint32_t prop, uint32_t val) __attribute__((weak_import));
size_t tb710fu_battery_usb_probe_status(char *buf, size_t cap) __attribute__((weak_import));
int tb710fu_adsp_smem_peek(uint16_t remote, uint16_t item, uint32_t *words, uint32_t count) __attribute__((weak_import));
bool tb710fu_a750_sleep_ready(void) __attribute__((weak_import));
bool tb710fu_gop_sleep_ready(void) __attribute__((weak_import));
extern volatile uint32_t armcpu_sleep_deep[8];
}

namespace {

constexpr uint64_t kStatsPhys = 0x0c3f0000ULL;
constexpr uint32_t kStatsSize = 0x400u;
constexpr uint64_t kRscBase = 0x17a20000ULL;
constexpr uint64_t kRscSize = 0x10000ULL;
constexpr uint32_t kRscTcs = 0xd00u;
constexpr uint32_t kRscCtlDataHi = 0x38u; // RSC_DRV_CTL_TCS_DATA_HI (bit 31 = valid)
constexpr uint32_t kRscCtlDataLo = 0x40u; // RSC_DRV_CTL_TCS_DATA_LO
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize = 0x20000u;
constexpr uint64_t kUfsHcPhys = 0x01d84000ULL;
constexpr uint64_t kUfsGccPhys = 0x00177000ULL;

// SM8650 SPMI PMIC Arbiter v7 (live.dts spmi@c42d000) + PDC (pdc@b220000)
constexpr uint64_t kSpmiCore = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfg = 0x0c42d000ULL;
constexpr uint64_t kSpmiObs  = 0x0c440000ULL;
constexpr uint64_t kSpmiChn  = 0x0c500000ULL;
constexpr uint64_t kSpmiIntr = 0x0c4c0000ULL;
constexpr uint64_t kPdcBase  = 0x0b220000ULL;
constexpr uint32_t kSpmiObsStride = 0x20u;
constexpr uint32_t kSpmiChnStride = 0x1000u;
constexpr uint32_t kSpmiAccEnable = 0x100u;
constexpr uint32_t kSpmiIrqStatus = 0x104u;
constexpr uint32_t kSpmiIrqClear  = 0x108u;
constexpr uint32_t kPdcVersion = 0x1000u;
constexpr uint32_t kPdcCfg1    = 0x114u;
constexpr uint32_t kPdcBank0   = 0x10u;
constexpr uint32_t kPdcLevelHigh = 4u;
constexpr uint32_t kPdcEnableInConfig = 0x30200u;

// SM8650 Gunyah inline PSCI CPU_SUSPEND states (bit 30 = 0 keeps vCPU context
// across sleep while allowing Gunyah/TZ core & cluster collapse, matching
// Opd2515Sleep.cpp and hardware-verified on TB710FU with err=0 rc=0):
//   0 = WFI (baseline 5 Hz poll)
//   1 = Core C4               (0x00000004)
//   2 = Cluster-D4 L3-off     (0x01000044 + OSI)
//   3 = Cluster-E3 LLCC-off   (0x0100c344 + OSI, default)
constexpr uint32_t kSleepStates[4] = {0u, 0x00000004u, 0x01000044u, 0x0100c344u};
constexpr uint32_t kWakeSpiPmic = 513u; // PDC pin 1 -> GIC SPI 481 -> INTID 513
constexpr uint32_t kWakeSpiTlmm = 240u; // TLMM summary -> GIC SPI 208 -> INTID 240

// RPMh TCS layout (SM8650 apps_rsc drv@2 qcom,tcs-config: active 0..2, sleep 3..4, wake 5..6).
constexpr uint32_t kActiveSets = 3u;
constexpr uint32_t kSleepSet = 3u;
constexpr uint32_t kWakeSet = 5u;
constexpr uint32_t kSetsEach = 2u;
constexpr uint32_t kPerSet = 16u;
constexpr uint32_t kMsgWrite = 8u | (1u << 16);
constexpr uint32_t kMsgAnswer = 1u << 8;
constexpr uint32_t kVoteNone = 0x40000000u;
constexpr uint32_t kVoteLow = 0x60004001u;
constexpr uint32_t kVoteHigh = 0x675edd7bu;

struct SocMode {
    uint32_t count;
    uint64_t accum;
    bool valid;
    bool emptyApss = false;
    uint64_t firstApssExit = 0;
};

// The five counters describe overlapping states. Each has independent
// coverage because a missing SMEM item says nothing about the other four.
enum { kAosd, kCxsd, kDdr, kApss, kAdsp, kResidencyModes };
struct Residency {
    uint32_t cycles, armed, valid;
    uint64_t ticks;
    uint32_t samples[kResidencyModes], lastCount[kResidencyModes];
    uint64_t total[kResidencyModes], last[kResidencyModes];
    uint32_t lastMask, lastState;
    uint64_t lastTicks;
};

struct RpmhVote {
    uint32_t addr;
    uint32_t sleepVal;
    uint32_t wakeVal;
};

struct SleepVoteTable {
    static constexpr uint32_t kCap = 32u;
    RpmhVote v[kCap];
    uint32_t count;

    void clear() { count = 0u; }
    int add(uint32_t addr, uint32_t s, uint32_t w) {
        if (!addr || addr == UINT32_MAX) return -1;
        for (uint32_t i = 0u; i < count; ++i) {
            if (v[i].addr == addr) {
                v[i].sleepVal = s;
                v[i].wakeVal = w;
                return static_cast<int>(i);
            }
        }
        if (count >= kCap) return -28;
        v[count] = {addr, s, w};
        return static_cast<int>(count++);
    }
};
static_assert(SleepVoteTable::kCap <= kSetsEach * kPerSet && SleepVoteTable::kCap <= 32u,
              "vote table exceeds TCS capacity or the hit bitmap");

IOMemoryMap *gStatsMap = nullptr;
volatile uint8_t *gStatsVa = nullptr;
IOMemoryMap *gRscMap = nullptr;
volatile uint8_t *gRscVa = nullptr;
QcomRscLayout gRscLayout = {};
bool gRpmhInited = false;
bool gRpmhReady = false;
uint32_t gCmdDbFoundBus = 0u;
uint32_t gCmdDbFoundRail = 0u;
SleepVoteTable gDdrTable = {};
SleepVoteTable gBusTable = {};
SleepVoteTable gFullTable = {};
uint32_t gWakeKnownCount = 0u;

volatile int gSleepDepth = 3;       // 0..3 (default 3 = Cluster-E3 0x0100c344)
volatile int gSleepRpmhMode = 1;    // 0=off, 1=DDR (MC0/SH0/ACV, verified), 2=all buses, 3=buses+rails
volatile int gSleepUfsMode = 2;     // 0=off, 1=Hibern8, 2=Hibern8 + SM8650 GCC UFS clock gate (verified)
volatile int32_t gLastOsiRc = 0;
volatile int32_t gLastVotesRc = 0;
volatile uint32_t gVotesActive = 0u;
volatile uint32_t gAdspWaitMs = 0u;
volatile uint32_t gAdspAwakeMask = 0u;
volatile int32_t gUfsParkRc = 1;
volatile int32_t gUfsUnparkRc = 1;
volatile uint32_t gUfsLinkAfter = 0u;

// SM8650 UFS Hibern8 + GCC UFS clock park state (verified from Linux gcc-sm8650.c & ufshcd.c)
struct UfsBranch { uint16_t cbcr; uint16_t mux; };
constexpr UfsBranch kSm8650UfsBranches[] = {
    {0x068u, 0u},      // gcc_ufs_phy_unipro_core_clk
    {0x02cu, 0x064u},  // gcc_ufs_phy_rx_symbol_0_clk (+ mux)
    {0x0ccu, 0x0e0u},  // gcc_ufs_phy_rx_symbol_1_clk (+ mux)
    {0x028u, 0x054u},  // gcc_ufs_phy_tx_symbol_0_clk (+ mux)
    {0x074u, 0u},      // gcc_ufs_phy_ice_core_clk
    {0x018u, 0u},      // gcc_ufs_phy_axi_clk
    {0x0e4u, 0u},      // gcc_aggre_ufs_phy_axi_clk
    {0x024u, 0u},      // gcc_ufs_phy_ahb_clk (last off, first on)
};
constexpr uint32_t kUfsBranchCount = sizeof(kSm8650UfsBranches) / sizeof(kSm8650UfsBranches[0]);

IOMemoryMap *gUfsHcMap = nullptr;
volatile uint8_t *gUfsHcVa = nullptr;
IOMemoryMap *gUfsGccMap = nullptr;
volatile uint8_t *gUfsGccVa = nullptr;
struct UfsParkState {
    uint32_t ie, ahit;
    uint32_t cbcr[kUfsBranchCount];
    uint32_t mux[kUfsBranchCount];
    bool parked;
    bool clksGated;
} gUfsState = {};

// PMK8550 PON (0x013 bit 7) + RTC (0x061) + ALARM (0x062 bit 1) hardware wake IRQ state
struct PmicSrc {
    uint32_t ppid;
    uint8_t bit;
    int32_t apid;
    uint32_t owner;
    IOMemoryMap *obsMap;
    IOMemoryMap *chnMap;
    volatile uint8_t *obs;
    volatile uint8_t *chn;
    int32_t rc;
};

PmicSrc gPmicKey   = {0x013u, 0x80u, -1, 7u, nullptr, nullptr, nullptr, nullptr, 1};
PmicSrc gPmicClock = {0x061u, 0x00u, -1, 7u, nullptr, nullptr, nullptr, nullptr, 1};
PmicSrc gPmicAlarm = {0x062u, 0x02u, -1, 7u, nullptr, nullptr, nullptr, nullptr, 1};
IOMemoryMap *gIntrMap = nullptr;
volatile uint8_t *gIntrVa = nullptr;
IOMemoryMap *gChnAllMap = nullptr;
volatile uint8_t *gChnAll = nullptr;
IOMemoryMap *gPdcMap = nullptr;
volatile uint8_t *gPdcVa = nullptr;
uint32_t gPdcVer = 0u;
uint32_t gSpmiApids = 0u;
bool gPmicInited = false;
enum PmicRoute : uint32_t { PmicOff, PmicArmed, PmicStorm };
uint32_t gPmicRoute = PmicOff;
inline uint32_t pmicRoute() { return __atomic_load_n(&gPmicRoute, __ATOMIC_ACQUIRE); }
IOReturn gPmicAttachRc = kIOReturnNotReady;
uint32_t gPmicSpiRb = 0u;
uint64_t gPmicSpiRouter = 0u;
volatile uint32_t gPmicIrqs = 0u;
volatile uint32_t gPmicKeyHits = 0u;
volatile uint32_t gPmicAlarmHits = 0u;
volatile uint32_t gPmicForeign = 0u;
volatile uint32_t gPmicForeignLast = 0u;
volatile uint32_t gPmicIdleRun = 0u;
volatile uint64_t gPmicIdleTick = 0u;
volatile uint32_t gPmicWakeReason = 0u; // 1=power key, 2=rtc alarm
volatile int32_t gAlarmRc = 1;
volatile int32_t gAlarmTestRc = 1;
uint32_t gArmedState = 0u; // handed from tick suspend to prepare on the masked boot core
uint32_t gSleepKeyHits = 0u;
bool gSleepKeyArmed = false;
bool gEntryKeyWake = false;

SocMode gBefore[kResidencyModes] = {};
uint64_t gWindowStart = 0;
uint32_t gWindowState = 0;
Residency gResidency = {};

inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + off) : "memory");
}

inline uint16_t le16p(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32p(const uint8_t *p) {
    return static_cast<uint32_t>(le16p(p)) | (static_cast<uint32_t>(le16p(p + 2)) << 16);
}

bool ensureStatsMapped() {
    if (__atomic_load_n(&gStatsVa, __ATOMIC_ACQUIRE)) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(kStatsPhys, kStatsSize);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache);
    mem->release();
    if (!m) return false;
    auto *va = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    volatile uint8_t *expected = nullptr;
    if (va && __atomic_compare_exchange_n(&gStatsVa, &expected, va, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        gStatsMap = m;
    else
        m->release();
    return __atomic_load_n(&gStatsVa, __ATOMIC_ACQUIRE) != nullptr;
}

// Mapping is restricted to blocking PM or sysctl context. Never allocate
// from the boot CPU's interrupt-masked entry or restore callbacks.
void readSocModes(SocMode out[3]) {
    static constexpr uint32_t tags[] = {0x64736f61u, 0x64737863u, 0x20726464u}; // aosd, cxsd, ddr
    auto *va = __atomic_load_n(&gStatsVa, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; i < 3u; ++i) {
        out[i] = {};
        if (!va) continue;
        const uint32_t at = 0x48u + 0x20u * i;
        if ((rd32(va, at) | 0x20202020u) != tags[i]) continue;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            const uint32_t count = rd32(va, at + 4u);
            const uint32_t hi = rd32(va, at + 0x1cu);
            const uint32_t lo = rd32(va, at + 0x18u);
            if (hi != rd32(va, at + 0x1cu) || count != rd32(va, at + 4u)) continue;
            out[i] = {count, (static_cast<uint64_t>(hi) << 32) | lo, true};
            break;
        }
    }
}

volatile uint8_t *mapPageSlice(uint64_t phys, uint64_t size, bool write, IOMemoryMap **keep) {
    const uint64_t page = phys & ~0xfffULL;
    const uint64_t span = ((phys - page) + size + 0xfffULL) & ~0xfffULL;
    IODeviceMemory *mem = IODeviceMemory::withRange(page, span);
    IOMemoryMap *m = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | (write ? 0u : kIOMapReadOnly)) : nullptr;
    if (mem) mem->release();
    if (!m) return nullptr;
    if (keep) *keep = m;
    return reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress()) + (phys - page);
}

int spmiWait(volatile uint8_t *base) {
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = rd32(base, 0x08u);
        if (st & 1u) return (st == 1u) ? 0 : -3;
    }
    return -4;
}

int spmiRead8(volatile uint8_t *obs, uint8_t reg, uint8_t *val) {
    if (!obs || !val) return -1;
    wr32(obs, 0x00u, (1u << 27) | (static_cast<uint32_t>(reg) << 4));
    const int rc = spmiWait(obs);
    if (rc == 0) *val = static_cast<uint8_t>(rd32(obs, 0x18u));
    return rc;
}

int spmiWrite8(volatile uint8_t *chn, uint8_t reg, uint8_t val) {
    if (!chn) return -1;
    wr32(chn, 0x10u, val);
    wr32(chn, 0x00u, static_cast<uint32_t>(reg) << 4);
    return spmiWait(chn);
}

void spmiArmSrc(PmicSrc &s) {
    if (s.apid < 0) { s.rc = -2; return; }
    if (s.owner != 0u) { s.rc = -13; return; }
    if (!s.obs) s.obs = mapPageSlice(kSpmiObs + kSpmiObsStride * static_cast<uint32_t>(s.apid), kSpmiObsStride, true, &s.obsMap);
    if (!s.chn) s.chn = mapPageSlice(kSpmiChn + kSpmiChnStride * static_cast<uint32_t>(s.apid), 0x200u, true, &s.chnMap);
    if (!s.obs || !s.chn) { s.rc = -12; return; }
    uint8_t ty = 0, hi = 0, lo = 0;
    int rc = spmiRead8(s.obs, 0x11u, &ty);
    if (!rc) rc = spmiRead8(s.obs, 0x12u, &hi);
    if (!rc) rc = spmiRead8(s.obs, 0x13u, &lo);
    if (!rc) rc = spmiWrite8(s.chn, 0x11u, static_cast<uint8_t>(ty | s.bit));          // edge
    if (!rc) rc = spmiWrite8(s.chn, 0x12u, static_cast<uint8_t>(hi | s.bit));          // rising
    if (!rc) rc = spmiWrite8(s.chn, 0x13u, static_cast<uint8_t>(lo & ~s.bit));         // not falling
    if (!rc) rc = spmiWrite8(s.chn, 0x14u, s.bit);                                     // clear latched
    if (!rc) rc = spmiWrite8(s.chn, 0x15u, s.bit);                                     // enable
    s.rc = rc;
    if (!rc) {
        wr32(s.chn, kSpmiIrqClear, s.bit);
        wr32(s.chn, kSpmiAccEnable, 1u);
    }
}

int spmiAlarmOff() {
    if (gPmicAlarm.rc != 0 || !gPmicAlarm.chn) return -2;
    const int rc0 = spmiWrite8(gPmicAlarm.chn, 0x46u, 0u);
    const int rc1 = spmiWrite8(gPmicAlarm.chn, 0x48u, 1u);
    wr32(gPmicAlarm.chn, kSpmiIrqClear, gPmicAlarm.bit);
    const int rc2 = spmiWrite8(gPmicAlarm.chn, 0x14u, gPmicAlarm.bit);
    return rc0 != 0 ? rc0 : (rc1 != 0 ? rc1 : rc2);
}

// SPMI reads the seconds counter one byte at a time. If the low byte
// ticked, retry the whole word so a carry cannot delay wake by 256 s.
int spmiClockRead(uint32_t &seconds) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint8_t b[4] = {};
        for (uint32_t i = 0u; i < 4u; ++i) {
            const int rc = spmiRead8(gPmicClock.obs, static_cast<uint8_t>(0x48u + i), &b[i]);
            if (rc != 0) return rc;
        }
        uint8_t lo = 0u;
        const int rc = spmiRead8(gPmicClock.obs, 0x48u, &lo);
        if (rc != 0) return rc;
        if (lo == b[0]) {
            seconds = le32p(b);
            return 0;
        }
    }
    return -5;
}

int spmiAlarmSet(uint32_t seconds) {
    if (gPmicAlarm.rc != 0 || !gPmicAlarm.chn) return -2;
    if (seconds == 0u) return spmiAlarmOff();
    if (!gPmicClock.obs) return -2;
    const int offRc = spmiAlarmOff();
    if (offRc != 0) return offRc;
    uint32_t now = 0u;
    const int readRc = spmiClockRead(now);
    if (readRc != 0) return readRc;
    if (seconds > UINT32_MAX - now) return -6;
    const uint32_t at = now + seconds;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const int rc = spmiWrite8(gPmicAlarm.chn, static_cast<uint8_t>(0x40u + i),
                                  static_cast<uint8_t>((at >> (8u * i)) & 0xffu));
        if (rc != 0) return rc;
    }
    const int enRc = spmiWrite8(gPmicAlarm.chn, 0x46u, 0x80u);
    if (enRc != 0) {
        (void)spmiAlarmOff();
        return enRc;
    }
    return 0;
}

void dropForeign() {
    if (!gIntrVa || !gChnAll || gSpmiApids == 0u) return;
    const uint32_t words = (gSpmiApids + 31u) / 32u;
    for (uint32_t w = 0u; w < words; ++w) {
        uint32_t pend = rd32(gIntrVa, 4u * w);
        if (pend == UINT32_MAX) continue;
        while (pend) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(pend));
            pend &= pend - 1u;
            const uint32_t apid = w * 32u + bit;
            if (apid >= gSpmiApids) break;
            if (static_cast<int32_t>(apid) == gPmicKey.apid ||
                static_cast<int32_t>(apid) == gPmicAlarm.apid) continue;
            wr32(gChnAll, kSpmiChnStride * apid + kSpmiIrqClear, 0xffu);
            gPmicForeign = gPmicForeign + 1u;
            gPmicForeignLast = apid;
        }
    }
}

inline uint64_t qtimerTicks();

void onPmicIrq(void *) {
    gPmicIrqs = gPmicIrqs + 1u;
    uint32_t k = 0u, a = 0u;
    if (gPmicKey.rc == 0 && gPmicKey.chn) {
        k = rd32(gPmicKey.chn, kSpmiIrqStatus);
        if (k && k != UINT32_MAX) {
            // Publish this rising edge before acknowledging its latch.
            if (k & gPmicKey.bit) __atomic_add_fetch(&gPmicKeyHits, 1u, __ATOMIC_RELEASE);
            wr32(gPmicKey.chn, kSpmiIrqClear, k);
            (void)spmiWrite8(gPmicKey.chn, 0x14u, static_cast<uint8_t>(k));
        }
    }
    if (gPmicAlarm.rc == 0 && gPmicAlarm.chn) {
        a = rd32(gPmicAlarm.chn, kSpmiIrqStatus);
        if (a && a != UINT32_MAX) {
            wr32(gPmicAlarm.chn, kSpmiIrqClear, a);
            (void)spmiWrite8(gPmicAlarm.chn, 0x14u, static_cast<uint8_t>(a));
            if (a & gPmicAlarm.bit) {
                spmiAlarmOff();
                gPmicAlarmHits = gPmicAlarmHits + 1u;
            }
        }
    }
    // An unreadable status neither identifies a foreign source nor
    // proves the IRQ made progress. Keep the storm guard active.
    if (k == 0u && a == 0u) dropForeign();
    if ((k && k != UINT32_MAX) || (a && a != UINT32_MAX)) {
        gPmicIdleRun = 0u;
        gPmicIdleTick = 0u;
    } else {
        // Retire one empty IRQ per elapsed second. Carry sub-second
        // fractions across jittered events without banking quiet time
        // once the run drains. Stalled or rewound clocks earn no credit.
        constexpr uint64_t second = 19200000ull;
        const uint64_t now = qtimerTicks();
        const uint64_t last = gPmicIdleTick;
        uint32_t run = gPmicIdleRun;
        if (run && last && now > last) {
            const uint64_t elapsed = (now - last) / second;
            if (elapsed >= run) {
                run = 0u;
            } else if (elapsed) {
                run -= static_cast<uint32_t>(elapsed);
                gPmicIdleTick = last + elapsed * second;
            }
        }
        if (!run || !last) gPmicIdleTick = now;
        gPmicIdleRun = ++run;
        if (run >= 1000u) {
            (void)armcpu_spi_mask(kWakeSpiPmic, true);
            __atomic_store_n(&gPmicRoute, PmicStorm, __ATOMIC_RELEASE);
            // A forced route overrides the distributor mask on entry.
            armcpu_sleep_drop_wake_spi(kWakeSpiPmic);
        }
    }
}

int discoverPmicSources() {
    IOMemoryMap *coreMap = nullptr;
    IOMemoryMap *cnfgMap = nullptr;
    volatile uint8_t *coreVa = mapPageSlice(kSpmiCore, 0x3000u, false, &coreMap);
    volatile uint8_t *cnfgVa = coreVa ? mapPageSlice(kSpmiCnfg, 0x4000u, false, &cnfgMap) : nullptr;
    int rc = -12;
    if (coreVa && cnfgVa) {
        const uint32_t ver = rd32(coreVa, 0x00u);
        const uint32_t apids = rd32(coreVa, 0x04u) & 0x7ffu;
        if (ver >= 0x70000000u && ver < 0x80000000u && apids > 0u && apids <= 1024u) {
            gSpmiApids = apids;
            PmicSrc *list[3] = {&gPmicKey, &gPmicClock, &gPmicAlarm};
            for (uint32_t a = 0u; a < apids; ++a) {
                const uint32_t w = rd32(coreVa, 0x2000u + 4u * a);
                if (!w || w == 0xffffffffu) continue;
                const uint32_t ppid = (w >> 8) & 0xfffu;
                const uint32_t owner = rd32(cnfgVa, 4u * a) & 7u;
                for (PmicSrc *s : list) {
                    if (ppid != s->ppid) continue;
                    if (s->apid < 0 || owner == 0u) {
                        s->apid = static_cast<int32_t>(a);
                        s->owner = owner;
                    }
                }
            }
            rc = 0;
        } else {
            rc = -19;
        }
    }
    if (coreMap) coreMap->release();
    if (cnfgMap) cnfgMap->release();
    return rc;
}

// Only failures before the first peripheral write are retryable. A partial
// SPMI transaction or SPI registration is terminal, even on a timeout.
bool ensurePmicIrqInited() {
    if (gPmicInited) return pmicRoute() == PmicArmed;

    // Keep valid APIDs across allocation failures so channel mappings
    // cannot be reused for a different source on the next attempt.
    if (!gSpmiApids) {
        const int rc = discoverPmicSources();
        if (rc || gPmicKey.apid < 0 || gPmicKey.owner != 0u) {
            gPmicKey.rc = rc ? rc : (gPmicKey.apid < 0 ? -2 : -13);
            gPmicInited = rc != -12;
            return false;
        }
    }
    if (!gIntrVa) gIntrVa = mapPageSlice(kSpmiIntr, 0x1000u, false, &gIntrMap);
    if (!gChnAll) gChnAll = mapPageSlice(kSpmiChn, static_cast<uint64_t>(kSpmiChnStride) * gSpmiApids, true, &gChnAllMap);
    if (!gPdcVa) gPdcVa = mapPageSlice(kPdcBase, 0x2000u, true, &gPdcMap);
    if (!gIntrVa || !gChnAll || !gPdcVa) {
        gPmicKey.rc = -12;
        return false;
    }

    gPdcVer = rd32(gPdcVa, kPdcVersion);
    const uint32_t was = rd32(gPdcVa, kPdcCfg1);
    if (gPdcVer == UINT32_MAX || was == UINT32_MAX) {
        gPmicKey.rc = -5;
        gPmicInited = true;
        return false;
    }
    spmiArmSrc(gPmicKey);
    gPmicInited = gPmicKey.rc != -12;
    if (gPmicKey.rc != 0) return false;

    // A failed optional RTC must not take PON-only standby down with it.
    if (gPmicClock.apid >= 0) {
        gPmicClock.obs = mapPageSlice(kSpmiObs + kSpmiObsStride * static_cast<uint32_t>(gPmicClock.apid),
                                      kSpmiObsStride, true, &gPmicClock.obsMap);
    }
    spmiArmSrc(gPmicAlarm);
    if (gPdcVer >= kPdcEnableInConfig) {
        wr32(gPdcVa, kPdcCfg1, (was & ~0xfu) | (1u << 3) | kPdcLevelHigh);
    } else {
        wr32(gPdcVa, kPdcCfg1, kPdcLevelHigh);
        wr32(gPdcVa, kPdcBank0, rd32(gPdcVa, kPdcBank0) | (1u << 1));
    }
    dropForeign();
    gPmicAttachRc = armcpu_spi_attach(kWakeSpiPmic, false, onPmicIrq, nullptr, &gPmicSpiRb, &gPmicSpiRouter);
    if (gPmicAttachRc != kIOReturnSuccess) return false;
    // The handler can quarantine this line as soon as attach unmasks it.
    uint32_t expected = PmicOff;
    return __atomic_compare_exchange_n(&gPmicRoute, &expected, PmicArmed, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// Setup can allocate and attach an IRQ. Never race another setup, or
// block a masked callback waiting for a sysctl writer to make progress.
bool gSleepConfigBusy = false;
struct SleepConfigUpdate {
    const bool acquired = !__atomic_exchange_n(&gSleepConfigBusy, true, __ATOMIC_ACQUIRE);
    ~SleepConfigUpdate() {
        if (acquired) __atomic_store_n(&gSleepConfigBusy, false, __ATOMIC_RELEASE);
    }
};

int gDeferredDepth = 0; // Boot request only. Explicit settings take precedence.

int selectedWakeIrq() {
    const uint32_t spi = armcpu_sleep_force_wake_spi(0, 0u);
    return spi == kWakeSpiPmic ? 1 : (spi == kWakeSpiTlmm ? 2 : 0);
}

bool selectWakeIrq(int value) {
    const uint32_t spi = value == 1 ? kWakeSpiPmic : (value == 2 ? kWakeSpiTlmm : 0u);
    (void)armcpu_sleep_force_wake_spi(1, spi);
    if (value != 1 || pmicRoute() == PmicArmed) return true;
    armcpu_sleep_drop_wake_spi(kWakeSpiPmic);
    return false;
}

int configureSleepState(uint32_t state) {
    if (state && !ensurePmicIrqInited()) return gPmicInited ? ENODEV : ENOMEM;
    const int rc = armcpu_sleep_psci_control(1, state);
    if (rc < 0) return rc == -12 ? ENOMEM : EIO;
    if (state && !selectWakeIrq(1)) {
        (void)armcpu_sleep_psci_control(1, 0u);
        __atomic_store_n(&gSleepDepth, 0, __ATOMIC_RELEASE);
        return ENODEV;
    }
    return 0;
}

void enableBootDepth(int depth) {
    const int err = configureSleepState(kSleepStates[depth]);
    gDeferredDepth = err == ENOMEM ? depth : 0;
    if (err) (void)armcpu_sleep_psci_control(1, 0u);
    __atomic_store_n(&gSleepDepth, err ? 0 : depth, __ATOMIC_RELEASE);
}

uint32_t findCmdDbAddr(const uint8_t *db, size_t bytes, const char *name) {
    if (!db || bytes < 144u || le32p(db + 4u) != QCOM_CMD_DB_MAGIC) return 0u;
    uint8_t id[8] = {};
    for (unsigned i = 0u; i < 8u && name[i]; ++i) id[i] = static_cast<uint8_t>(name[i]);
    for (unsigned s = 0u; s < 8u; ++s) {
        const uint8_t *slv = db + 8u + 16u * s;
        if (!le16p(slv)) break;
        const size_t heads = 144u + le16p(slv + 2u);
        const size_t cnt = le16p(slv + 6u);
        if (heads > bytes || cnt * 24u > bytes - heads) return 0u;
        for (size_t e = 0u; e < cnt; ++e) {
            const uint8_t *ent = db + heads + 24u * e;
            bool match = true;
            for (unsigned i = 0u; i < 8u; ++i) {
                if (ent[i] != id[i]) { match = false; break; }
            }
            if (match) return le32p(ent + 16u);
        }
    }
    return 0u;
}

// Called only by the serialized, blocking sleep prepare path. Keep a parsed
// CMD DB across RSC map failures. An unreadable map can recover next sleep,
// whereas a successfully parsed DB without a DDR resource cannot.
bool loadSleepVoteTables() {
    IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache) : nullptr;
    if (dbMem) dbMem->release();
    volatile uint8_t *dbVa = dbMap ? reinterpret_cast<volatile uint8_t *>(dbMap->getVirtualAddress()) : nullptr;
    uint8_t *copy = dbVa ? static_cast<uint8_t *>(IOMallocData(kCmdDbSize)) : nullptr;
    if (!copy) {
        if (dbMap) dbMap->release();
        return false;
    }
    for (uint32_t off = 0u; off < kCmdDbSize; off += 4u) {
        const uint32_t w = rd32(dbVa, off);
        memcpy(copy + off, &w, 4u);
    }
    dbMap->release();

    struct BusSpec { const char *name; uint32_t wake; bool ddrOnly; };
    static constexpr BusSpec kBuses[] = {
        {"MC0", 0x63fd4ff5u, true},  {"SH0", 0x63e80fa0u, true},  {"ACV", kVoteNone, true},
        {"SN0", kVoteHigh,   false}, {"SN1", kVoteLow,    false}, {"SN2", kVoteHigh, false},
        {"SN3", kVoteHigh,   false}, {"SN4", kVoteLow,    false}, {"CN0", kVoteLow,  false},
        {"CN1", kVoteLow,    false}, {"MM0", kVoteHigh,   false}, {"MM1", kVoteLow,  false},
        {"QUP0", kVoteLow,   false}, {"QUP1", kVoteLow,   false}, {"QUP2", kVoteLow, false},
        {"QUP3", kVoteLow,   false}, {"CE0", kVoteNone,   false}, {"LP0", kVoteNone, false},
        {"IP0", kVoteLow,    false}, {"CO0", kVoteLow,    false}, {"SH1", kVoteLow,  false},
    };
    struct RailSpec { const char *name; uint32_t sleepVal; uint32_t wakeVal; };
    static constexpr RailSpec kRails[] = {
        {"xo.lvl",  0u, 3u},
        {"mx.lvl",  0u, 7u},
        {"mxc.lvl", 0u, 7u},
        {"cx.lvl",  0u, 6u},
    };

    gDdrTable.clear();
    gBusTable.clear();
    gFullTable.clear();
    gCmdDbFoundBus = 0u;
    gCmdDbFoundRail = 0u;
    for (const auto &b : kBuses) {
        const uint32_t addr = findCmdDbAddr(copy, kCmdDbSize, b.name);
        if (addr) {
            if (b.ddrOnly) (void)gDdrTable.add(addr, kVoteNone, b.wake);
            (void)gBusTable.add(addr, kVoteNone, b.wake);
            if (gFullTable.add(addr, kVoteNone, b.wake) >= 0) ++gCmdDbFoundBus;
        }
    }
    for (const auto &r : kRails) {
        const uint32_t addr = findCmdDbAddr(copy, kCmdDbSize, r.name);
        if (addr) {
            if (gFullTable.add(addr, r.sleepVal, r.wakeVal) >= 0) ++gCmdDbFoundRail;
        }
    }
    IOFreeData(copy, kCmdDbSize);
    if (gDdrTable.count == 0u) gRpmhInited = true;
    return gDdrTable.count != 0u;
}

bool ensureRpmhInited() {
    if (gRpmhInited) return gRpmhReady;
    if (!gDdrTable.count && !loadSleepVoteTables()) return false;

    if (gRscMap && gRscVa) {
        const uint32_t drvId = rd32(gRscVa, 0u);
        if (drvId == UINT32_MAX) return false;
        gRscLayout = qcom_rsc_layout(drvId);
        gRpmhReady = true;
        gRpmhInited = true;
        return true;
    }
    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (rscMem) rscMem->release();
    volatile uint8_t *rscVa = rscMap ? reinterpret_cast<volatile uint8_t *>(rscMap->getVirtualAddress()) : nullptr;
    if (!rscVa) {
        if (rscMap) rscMap->release();
        return false;
    }
    const uint32_t drvId = rd32(rscVa, 0u);
    if (drvId == UINT32_MAX) {
        rscMap->release();
        return false;
    }
    if (gRscMap) gRscMap->release();
    gRscMap = rscMap;
    gRscVa = rscVa;
    gRscLayout = qcom_rsc_layout(drvId);
    gRpmhReady = true;
    gRpmhInited = true;
    return true;
}

inline uint64_t qtimerTicks() {
    uint64_t t = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
    return t;
}

SocMode readSubsystem(uint16_t host, uint16_t item, bool *asleep = nullptr) {
    uint32_t w[8] = {}, check[8] = {};
    if (!tb710fu_adsp_smem_peek || tb710fu_adsp_smem_peek(host, item, w, 8u) != 8 ||
        tb710fu_adsp_smem_peek(host, item, check, 8u) != 8 || memcmp(w, check, sizeof w)) return {};
    const uint64_t in = (static_cast<uint64_t>(w[3]) << 32) | w[2];
    const uint64_t out = (static_cast<uint64_t>(w[5]) << 32) | w[4];
    const uint64_t acc = (static_cast<uint64_t>(w[7]) << 32) | w[6];
    const uint64_t now = qtimerTicks();
    const bool apss = host == 0xffffu && item == 631u;
    if (!in && !out && !acc && !w[1]) return {0, 0, false, apss};
    if (in > now || out > now) return {};
    // An ADSP interval may already be open at either endpoint. Its
    // accumulator only includes completed intervals. APSS is awake here.
    if (in > out && item == 631u) return {};
    const uint64_t open = in > out ? now - in : 0;
    if (acc > UINT64_MAX - open) return {};
    if (asleep) *asleep = in > out;
    const bool first = apss && w[1] == 1u && in && out > in && acc == out - in;
    return {w[1], acc + open, true, false, first ? out : 0};
}

void readResidency(SocMode modes[kResidencyModes]) {
    readSocModes(modes);
    modes[kApss] = readSubsystem(0xffffu, 631u);
    modes[kAdsp] = readSubsystem(2u, 606u);
}

void beginResidency(uint32_t state) {
    gWindowState = state;
    gWindowStart = qtimerTicks();
    readResidency(gBefore);
}

void endResidency() {
    SocMode after[kResidencyModes] = {};
    readResidency(after);
    const uint64_t end = qtimerTicks();
    const uint64_t span = end > gWindowStart ? end - gWindowStart : 0;
    auto &r = gResidency;
    r.lastState = gWindowState;
    r.lastTicks = span;
    r.lastMask = 0;
    if (gWindowState) ++r.armed;
    if (span) ++r.valid;
    r.ticks += span;
    for (unsigned i = 0; i < kResidencyModes; ++i) {
        const SocMode &a = gBefore[i], &b = after[i];
        r.last[i] = r.lastCount[i] = 0;
        // A stable, full-size but empty APSS record can precede the
        // first collapse. Only accept it as a zero baseline when the
        // sole completed interval fits entirely inside this armed window.
        const bool first = i == kApss && gWindowState && a.emptyApss &&
            b.firstApssExit && b.firstApssExit <= end && b.firstApssExit - b.accum >= gWindowStart;
        if (!span || !(a.valid || first) || !b.valid || b.count < a.count || b.accum < a.accum ||
            b.accum - a.accum > span) continue;
        ++r.samples[i];
        r.lastMask |= 1u << i;
        r.lastCount[i] = b.count - a.count;
        r.last[i] = b.accum - a.accum;
        r.total[i] += r.last[i];
    }
    // Only the masked boot core runs here. Publish the cycle last so a
    // sysctl reader interrupted by an entire sleep can reject a mixed row.
    __atomic_add_fetch(&r.cycles, 1u, __ATOMIC_RELEASE);
}

inline void spinUs(uint32_t us) {
    const uint64_t start = qtimerTicks();
    const uint64_t span = (static_cast<uint64_t>(us) * 96ull + 4ull) / 5ull;
    while ((qtimerTicks() - start) < span) {}
}

// The active request path clears cmd_enable on completion but leaves its
// command slots intact. Start from the board defaults on every sleep.
SleepVoteTable snapshotWakeVotes(const SleepVoteTable &base) {
    SleepVoteTable out = base;
    gWakeKnownCount = 0u;
    if (!gRpmhReady || !gRscVa || !out.count || out.count > SleepVoteTable::kCap) return out;
    const QcomRscLayout &l = gRscLayout;
    uint32_t known = 0u;
    uint32_t hitMask = 0u;
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        for (uint32_t c = 0u; c < kPerSet; ++c) {
            const uint32_t cmd = kRscTcs + l.tcs_stride * t + l.cmd_stride * c;
            const uint32_t addr = rd32(gRscVa, cmd + l.cmd_addr);
            const uint32_t kind = addr >> 16;
            if (kind != 3u && kind != 5u) continue;
            for (uint32_t i = 0u; i < out.count; ++i) {
                if (out.v[i].addr != addr) continue;
                const uint32_t msgid = rd32(gRscVa, cmd + l.cmd_msgid);
                if (msgid && (msgid & ~kMsgAnswer) != kMsgWrite) break;
                const uint32_t data = rd32(gRscVa, cmd + l.cmd_data);
                if (data == UINT32_MAX || (kind == 5u && !(data & (1u << 29)))) break;
                out.v[i].wakeVal = kind == 5u ? data | (1u << 30) : data;
                if (!(hitMask & (1u << i))) ++known;
                hitMask |= 1u << i;
                break;
            }
        }
    }
    gWakeKnownCount = known;
    return out;
}

// Write next wakeup timestamp (~0ULL = no scheduled timer wakeup) to apps_rsc CONTROL TCS.
void rscWriteNextWake(uint64_t ticks) {
    if (!gRpmhReady || !gRscVa) return;
    wr32(gRscVa, kRscCtlDataLo, static_cast<uint32_t>(ticks));
    wr32(gRscVa, kRscCtlDataHi, (static_cast<uint32_t>(ticks >> 32) & 0xffffffu) | 0x80000000u);
}

// Read subsystem sleep stats once for each diagnostic. Bits 0..2 are
// awake WPSS, ADSP and SOCCP. Bits 8..10 mark missing or torn records.
uint32_t subsystemStatus(uint16_t host, uint16_t item, unsigned bit) {
    bool asleep = false;
    if (!readSubsystem(host, item, &asleep).valid) return 1u << (bit + 8u);
    return asleep ? 0u : 1u << bit;
}

bool waitAdspRest() {
    const uint64_t t0 = qtimerTicks();
    // Only ADSP gates this wait. Pace its SMEM reads and leave immediately
    // on an unknown state or a pending PMIC interrupt.
    uint32_t adsp = subsystemStatus(2u, 606u, 1u);
    for (unsigned i = 0; i < 500 && adsp == 2u; ++i) {
        if (qtimerTicks() - t0 >= 19200ull * 499ull ||
            (armcpu_gic_spi_status(kWakeSpiPmic) & 1u)) break;
        spinUs(1000u);
        adsp = subsystemStatus(2u, 606u, 1u);
    }
    gAdspAwakeMask = subsystemStatus(13u, 605u, 0u) | adsp | subsystemStatus(19u, 607u, 2u);
    gAdspWaitMs = static_cast<uint32_t>((qtimerTicks() - t0) / 19200ull);
    return adsp == 0u && !(armcpu_gic_spi_status(kWakeSpiPmic) & 1u);
}

bool ensureUfsMapped() {
    if (!gUfsHcVa) gUfsHcVa = mapPageSlice(kUfsHcPhys, 0x3000u, true, &gUfsHcMap);
    if (!gUfsGccVa) gUfsGccVa = mapPageSlice(kUfsGccPhys, 0x1000u, true, &gUfsGccMap);
    return gUfsHcVa != nullptr && gUfsGccVa != nullptr;
}

bool ufsWaitMask(uint32_t off, uint32_t mask, uint32_t want, uint32_t limitUs) {
    const uint64_t t0 = qtimerTicks();
    const uint64_t lim = (static_cast<uint64_t>(limitUs) * 96ull + 4ull) / 5ull;
    while ((rd32(gUfsHcVa, off) & mask) != want) {
        if ((qtimerTicks() - t0) > lim) return (rd32(gUfsHcVa, off) & mask) == want;
    }
    return true;
}

int ufsUicCmd(uint32_t cmd, uint32_t arg1) {
    if (!(rd32(gUfsHcVa, 0x30u) & 8u)) return -1; // HCS.UCRDY
    wr32(gUfsHcVa, 0x20u, (1u << 10) | (1u << 6) | (1u << 5)); // IS clear
    wr32(gUfsHcVa, 0x94u, arg1);
    wr32(gUfsHcVa, 0x98u, 0u);
    wr32(gUfsHcVa, 0x9cu, 0u);
    wr32(gUfsHcVa, 0x90u, cmd);
    if (!ufsWaitMask(0x20u, 1u << 10, 1u << 10, 100000u)) return -2;
    return (rd32(gUfsHcVa, 0x98u) & 0xffu) != 0u ? -3 : 0;
}

int ufsHibernate(uint32_t cmd, uint32_t doneBit) {
    const int rc = ufsUicCmd(cmd, 0u);
    if (rc != 0) return rc;
    if (!ufsWaitMask(0x20u, doneBit, doneBit, 100000u)) return -4;
    const uint32_t mode = (rd32(gUfsHcVa, 0x30u) >> 8) & 7u;
    wr32(gUfsHcVa, 0x20u, (1u << 10) | doneBit);
    return mode <= 1u ? 0 : -5;
}

int ufsPark(int mode) {
    if (mode <= 0 || !gUfsHcVa || (mode >= 2 && !gUfsGccVa)) return 1;
    if (gUfsState.parked) return -10;
    const auto ready = [] {
        // UTRLDBR covers transfers only. Task management can still be live.
        if (rd32(gUfsHcVa, 0x58u) || rd32(gUfsHcVa, 0x78u)) return -11;
        const uint32_t hcs = rd32(gUfsHcVa, 0x30u);
        return hcs != UINT32_MAX && (hcs & 0xbu) == 0xbu ? 0 : -12;
    };
    const int before = ready();
    if (before) return before;
    gUfsState.ie = rd32(gUfsHcVa, 0x24u);
    gUfsState.ahit = rd32(gUfsHcVa, 0x18u);
    wr32(gUfsHcVa, 0x24u, 0u);
    if (gUfsState.ahit != 0u) {
        wr32(gUfsHcVa, 0x18u, 0u);
        // HW Hibern8 entry and exit counters are historical. Allow the
        // existing settle period, then recheck live state before the UIC.
        const uint64_t t0 = qtimerTicks();
        while (rd32(gUfsHcVa, 0x2700u) != rd32(gUfsHcVa, 0x270cu) &&
               (qtimerTicks() - t0) < 19200ull * 20ull) {}
        spinUs(50u);
    }
    const int after = ready();
    if (after) {
        if (gUfsState.ahit) wr32(gUfsHcVa, 0x18u, gUfsState.ahit);
        wr32(gUfsHcVa, 0x24u, gUfsState.ie);
        return after;
    }
    const int rc = ufsHibernate(0x17u /* DME_HIBERNATE_ENTER */, 1u << 6);
    if (rc != 0) {
        if (rc <= -4) (void)ufsHibernate(0x18u, 1u << 5);
        wr32(gUfsHcVa, 0x18u, gUfsState.ahit);
        wr32(gUfsHcVa, 0x24u, gUfsState.ie);
        return rc;
    }
    gUfsState.clksGated = false;
    if (mode >= 2 && gUfsGccVa) {
        spinUs(110u);
        wr32(gUfsHcVa, 0xdcu, rd32(gUfsHcVa, 0xdcu) & ~(1u << 26)); // CFG1.DEV_REF_CLK_EN = 0
        (void)rd32(gUfsHcVa, 0xdcu);
        for (uint32_t i = 0u; i < kUfsBranchCount; ++i) {
            const auto &b = kSm8650UfsBranches[i];
            gUfsState.cbcr[i] = rd32(gUfsGccVa, b.cbcr);
            if (b.mux) {
                gUfsState.mux[i] = rd32(gUfsGccVa, b.mux);
                wr32(gUfsGccVa, b.mux, (gUfsState.mux[i] & ~3u) | 2u);
            }
            wr32(gUfsGccVa, b.cbcr, gUfsState.cbcr[i] & ~1u);
        }
        (void)rd32(gUfsGccVa, 0x024u);
        gUfsState.clksGated = true;
    }
    gUfsState.parked = true;
    return 0;
}

int ufsUnpark() {
    if (!gUfsState.parked) return 1;
    if (gUfsState.clksGated && gUfsGccVa) {
        for (uint32_t i = kUfsBranchCount; i-- > 0u;) {
            const auto &b = kSm8650UfsBranches[i];
            wr32(gUfsGccVa, b.cbcr, gUfsState.cbcr[i]);
            if (b.mux) {
                wr32(gUfsGccVa, b.mux, gUfsState.mux[i]);
            } else if (gUfsState.cbcr[i] & 1u) {
                const uint64_t t0 = qtimerTicks();
                while ((rd32(gUfsGccVa, b.cbcr) >> 31) != 0u &&
                       (qtimerTicks() - t0) < 19200ull) {}
            }
        }
        spinUs(5u);
        wr32(gUfsHcVa, 0xdcu, rd32(gUfsHcVa, 0xdcu) | (1u << 26));
        (void)rd32(gUfsHcVa, 0xdcu);
        spinUs(60u);
    }
    gUfsState.parked = false;
    gUfsState.clksGated = false;
    int rc = 0;
    for (uint32_t n = 0u; n < 3u; ++n) {
        if (n) spinUs(1000u);
        rc = ufsHibernate(0x18u /* DME_HIBERNATE_EXIT */, 1u << 5);
        if (rc == 0) break;
    }
    wr32(gUfsHcVa, 0x18u, gUfsState.ahit);
    wr32(gUfsHcVa, 0x24u, gUfsState.ie);
    gUfsLinkAfter = rd32(gUfsHcVa, 0x30u);
    if (rc == 0 && (gUfsLinkAfter & 0xbu) != 0xbu) rc = -6;
    return rc;
}

void tcsSetsOff() {
    if (!gRpmhReady || !gRscVa) return;
    const QcomRscLayout &l = gRscLayout;
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) {
        wr32(gRscVa, kRscTcs + l.tcs_stride * t + l.cmd_enable, 0u);
    }
}

int activeTcsReady() {
    if (!gRpmhReady || !gRscVa) return -5;
    const QcomRscLayout &l = gRscLayout;
    int rc = 0;
    for (uint32_t t = 0u; t < kActiveSets; ++t) {
        const uint32_t at = kRscTcs + l.tcs_stride * t;
        const uint32_t en = rd32(gRscVa, at + l.cmd_enable);
        const uint32_t st = rd32(gRscVa, at + l.status);
        if (en == UINT32_MAX || st == UINT32_MAX) return -5;
        if (en != 0u && (st & 1u) == 0u) rc = -16;
    }
    return rc;
}

int tcsSetsWrite(const SleepVoteTable &table) {
    if (!gRpmhReady || !gRscVa || table.count == 0u) return 0;
    if (table.count > SleepVoteTable::kCap) return -22;
    for (uint32_t i = 0u; i < table.count; ++i) {
        if (!table.v[i].addr || table.v[i].addr == UINT32_MAX ||
            table.v[i].sleepVal == UINT32_MAX || table.v[i].wakeVal == UINT32_MAX) {
            return -22;
        }
    }
    const int ready = activeTcsReady();
    if (ready != 0) return ready;
    const QcomRscLayout &l = gRscLayout;
    tcsSetsOff();
    for (uint32_t t = kSleepSet; t < kWakeSet + kSetsEach; ++t) {
        wr32(gRscVa, kRscTcs + l.tcs_stride * t + l.wait_for_cmpl, 0u);
    }
    for (uint32_t i = 0u; i < table.count; ++i) {
        for (uint32_t wake = 0u; wake < 2u; ++wake) {
            const uint32_t tcs = (wake ? kWakeSet : kSleepSet) + (i / kPerSet);
            const uint32_t cmd = kRscTcs + l.tcs_stride * tcs + l.cmd_stride * (i % kPerSet);
            wr32(gRscVa, cmd + l.cmd_msgid, kMsgWrite | (wake ? kMsgAnswer : 0u));
            wr32(gRscVa, cmd + l.cmd_addr, table.v[i].addr);
            wr32(gRscVa, cmd + l.cmd_data, wake ? table.v[i].wakeVal : table.v[i].sleepVal);
        }
    }
    for (uint32_t t = 0u; t < kSetsEach; ++t) {
        const uint32_t have = table.count > kPerSet * t ? table.count - kPerSet * t : 0u;
        const uint32_t mask = have >= kPerSet ? 0xffffu : (have ? ((1u << have) - 1u) : 0u);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kWakeSet + t) + l.wait_for_cmpl, mask);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kSleepSet + t) + l.cmd_enable, mask);
        wr32(gRscVa, kRscTcs + l.tcs_stride * (kWakeSet + t) + l.cmd_enable, mask);
    }
    return static_cast<int>(table.count);
}

int sleepDepthSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepDepth, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3) return EINVAL;
    SleepConfigUpdate update;
    if (!update.acquired) return EBUSY;
    gDeferredDepth = 0;
    const int rc = configureSleepState(kSleepStates[val]);
    if (rc) return rc;
    __atomic_store_n(&gSleepDepth, val, __ATOMIC_RELEASE);
    return 0;
}

int sleepWakeAfterSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(armcpu_sleep_wake_after(0, 0u));
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 86400) return EINVAL;
    (void)armcpu_sleep_wake_after(1, static_cast<uint32_t>(val));
    return 0;
}

int sleepWakeIrqSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = selectedWakeIrq();
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    SleepConfigUpdate update;
    if (!update.acquired) return EBUSY;
    gDeferredDepth = 0;
    if (val == 1 && !ensurePmicIrqInited()) return ENODEV;
    return selectWakeIrq(val) ? 0 : ENODEV;
}

int sleepRpmhSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepRpmhMode, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3) return EINVAL;
    __atomic_store_n(&gSleepRpmhMode, val, __ATOMIC_RELEASE);
    return 0;
}

int sleepUfsSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gSleepUfsMode, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gSleepUfsMode, val, __ATOMIC_RELEASE);
    return 0;
}

int lpmSubsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    static constexpr struct { const char *name; uint16_t host; uint16_t item; } kSubs[5] = {
        {"wpss", 13u, 605u}, {"adsp", 2u, 606u}, {"adsp-isl", 2u, 613u}, {"soccp", 19u, 607u}, {"apss", 0xffffu, 631u},
    };
    char buf[512];
    size_t pos = 0u;
    const uint64_t rscWake = (gRpmhReady && gRscVa)
        ? ((static_cast<uint64_t>(rd32(gRscVa, kRscCtlDataHi)) << 32) | rd32(gRscVa, kRscCtlDataLo))
        : 0ull;
    int n = snprintf(buf, sizeof(buf),
                     "ufs=(mode=%d park=%d unpark=%d hcs=%#x) adsp_wait=%ums(m=%#x) wake_known=%u rsc_wake=%#llx",
                     __atomic_load_n(&gSleepUfsMode, __ATOMIC_RELAXED),
                     gUfsParkRc, gUfsUnparkRc, gUfsLinkAfter,
                     gAdspWaitMs, gAdspAwakeMask, gWakeKnownCount,
                     static_cast<unsigned long long>(rscWake));
    if (n > 0) pos = static_cast<size_t>(n);
    for (const auto &s : kSubs) {
        uint32_t w[8] = {};
        if (!tb710fu_adsp_smem_peek || tb710fu_adsp_smem_peek(s.host, s.item, w, 8u) <= 0) {
            n = snprintf(buf + pos, sizeof(buf) - pos, " %s=na", s.name);
        } else {
            const uint64_t in = static_cast<uint64_t>(w[2]) | (static_cast<uint64_t>(w[3]) << 32);
            const uint64_t out = static_cast<uint64_t>(w[4]) | (static_cast<uint64_t>(w[5]) << 32);
            const uint64_t acc = static_cast<uint64_t>(w[6]) | (static_cast<uint64_t>(w[7]) << 32);
            n = snprintf(buf + pos, sizeof(buf) - pos, " %s=%u(%llums,%s)",
                         s.name, w[1], static_cast<unsigned long long>(acc / 19200ull),
                         in > out ? "slp" : "up");
        }
        if (n <= 0 || pos + static_cast<size_t>(n) >= sizeof(buf)) break;
        pos += static_cast<size_t>(n);
    }
    return SYSCTL_OUT(req, buf, pos + 1u);
}

int pmicAlarmTestSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int val = __atomic_load_n(&gAlarmTestRc, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3600) return EINVAL;
    SleepConfigUpdate update;
    if (!update.acquired) return EBUSY;
    if (!ensurePmicIrqInited()) return ENODEV;
    const int rc = spmiAlarmSet(static_cast<uint32_t>(val));
    __atomic_store_n(&gAlarmTestRc, rc, __ATOMIC_RELEASE);
    return rc == 0 ? 0 : EIO;
}

int sleepPsciRawSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    uint32_t val = armcpu_sleep_deep[0];
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    SleepConfigUpdate update;
    if (!update.acquired) return EBUSY;
    gDeferredDepth = 0;
    return configureSleepState(val);
}

int usbProbeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[160];
    if (!req->newptr) {
        if (tb710fu_battery_usb_probe_status) {
            const size_t n = tb710fu_battery_usb_probe_status(buf, sizeof(buf));
            return SYSCTL_OUT(req, buf, n + 1u);
        }
        snprintf(buf, sizeof(buf), "no-battery");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
    }
    if (!tb710fu_battery_usb_probe) return ENODEV;
    if (req->newlen == 0u || req->newlen >= sizeof(buf)) return EINVAL;
    const int err = SYSCTL_IN(req, buf, req->newlen);
    if (err) return err;
    buf[req->newlen] = '\0';
    char *p = buf, *end = nullptr;
    const unsigned long op = strtoul(p, &end, 0);
    if (end == p) return EINVAL;
    p = end;
    const unsigned long prop = strtoul(p, &end, 0);
    if (end == p) return EINVAL;
    p = end;
    const unsigned long val = strtoul(p, &end, 0);
    const int rc = tb710fu_battery_usb_probe(static_cast<uint32_t>(op),
                                             static_cast<uint32_t>(prop),
                                             static_cast<uint32_t>(val));
    return rc == 0 ? 0 : EIO;
}

int formatResidency(char *buf, size_t capacity, const Residency &r, uint32_t cycles) {
    const auto ms = [](uint64_t ticks) { return static_cast<unsigned long long>(ticks / 19200u); };
    static constexpr const char *names[] = {"aosd", "cxsd", "ddr", "apss", "adsp"};
    int n = snprintf(buf, capacity,
        " res_v=1 res_cycles=%u res_armed=%u res_valid=%u res_ms=%llu"
        " last_state=%#x last_mask=%#x last_ms=%llu",
        cycles, r.armed, r.valid, ms(r.ticks), r.lastState, r.lastMask, ms(r.lastTicks));
    if (n < 0 || static_cast<size_t>(n) >= capacity) return -1;
    size_t pos = static_cast<size_t>(n);
    for (unsigned i = 0; i < kResidencyModes; ++i) {
        n = snprintf(buf + pos, capacity - pos, " %s_ok=%u %s_ms=%llu last_%s_ms=%llu",
                     names[i], r.samples[i], names[i], ms(r.total[i]), names[i], ms(r.last[i]));
        if (n < 0 || static_cast<size_t>(n) >= capacity - pos) return -1;
        pos += static_cast<size_t>(n);
    }
    return static_cast<int>(pos);
}

int lpmStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    const uint32_t cycles = __atomic_load_n(&gResidency.cycles, __ATOMIC_ACQUIRE);
    SocMode now[3] = {};
    (void)ensureStatsMapped();
    readSocModes(now);
    // Observing a battery endpoint must not attach an IRQ or set up votes.
    const bool ready = gRpmhReady;
    const uint32_t route = pmicRoute();
    const uint32_t st513 = armcpu_gic_spi_status(kWakeSpiPmic);
    const uint32_t st240 = armcpu_gic_spi_status(kWakeSpiTlmm);
    char buf[1536];
    const int len = snprintf(
        buf, sizeof(buf),
        "depth=%d psci=%#x wake_s=%u wirq=%d rpmh=%d(rdy=%u bus=%u rail=%u rc=%d osi=%d) "
        "pmic=(rdy=%u att=%d rb=%#x irqs=%u k=%u a=%u f=%u/%u st=%u key=%d/%d alm=%d/%u/%d w=%u pdc=%#x) "
        "spi513=%u spi240=%u deep=(att=%u pd=%u inl=%u err=%u rc=%#x tickref=%u src=%u) "
        "aosd=%u(%llums) cxsd=%u(%llums) ddr=%u(%llums) "
        "delta=(aosd+%u cxsd+%u ddr+%u)",
        __atomic_load_n(&gSleepDepth, __ATOMIC_RELAXED),
        armcpu_sleep_deep[0],
        armcpu_sleep_wake_after(0, 0u),
        selectedWakeIrq(),
        __atomic_load_n(&gSleepRpmhMode, __ATOMIC_RELAXED),
        ready ? 1u : 0u, gCmdDbFoundBus, gCmdDbFoundRail,
        __atomic_load_n(&gLastVotesRc, __ATOMIC_RELAXED),
        __atomic_load_n(&gLastOsiRc, __ATOMIC_RELAXED),
        route == PmicArmed ? 1u : 0u, static_cast<int>(gPmicAttachRc), gPmicSpiRb,
        gPmicIrqs, __atomic_load_n(&gPmicKeyHits, __ATOMIC_ACQUIRE), gPmicAlarmHits, gPmicForeign, gPmicForeignLast, route == PmicStorm ? 1u : 0u,
        gPmicKey.apid, gPmicKey.rc, gPmicAlarm.apid, gPmicAlarm.owner, gPmicAlarm.rc,
        __atomic_load_n(&gPmicWakeReason, __ATOMIC_RELAXED), gPdcVer,
        st513, st240,
        armcpu_sleep_deep[1], armcpu_sleep_deep[2], armcpu_sleep_deep[3],
        armcpu_sleep_deep[4], armcpu_sleep_deep[5], armcpu_sleep_deep[6], armcpu_sleep_deep[7],
        now[0].count, static_cast<unsigned long long>(now[0].accum / 19200ull),
        now[1].count, static_cast<unsigned long long>(now[1].accum / 19200ull),
        now[2].count, static_cast<unsigned long long>(now[2].accum / 19200ull),
        gResidency.lastCount[kAosd], gResidency.lastCount[kCxsd], gResidency.lastCount[kDdr]);
    if (len < 0 || static_cast<size_t>(len) >= sizeof(buf)) return EOVERFLOW;
    const int extra = formatResidency(buf + len, sizeof(buf) - static_cast<size_t>(len), gResidency, cycles);
    if (extra < 0) return EOVERFLOW;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (cycles != __atomic_load_n(&gResidency.cycles, __ATOMIC_RELAXED)) return EAGAIN;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(len + extra) + 1u);
}

int ddrStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!ensureStatsMapped()) return ENODEV;
    char buf[512];
    size_t pos = 0u;
    for (uint32_t off = 0x100u; off < 0x200u && pos + 36u < sizeof(buf); off += 0x10u) {
        const uint32_t w0 = rd32(gStatsVa, off);
        const uint32_t cnt = rd32(gStatsVa, off + 4u);
        if (w0 == 0u && cnt == 0u) continue;
        const uint64_t acc = static_cast<uint64_t>(rd32(gStatsVa, off + 8u)) |
                             (static_cast<uint64_t>(rd32(gStatsVa, off + 12u)) << 32);
        const int n = snprintf(buf + pos, sizeof(buf) - pos, "%uMHz:%u(%llums) ",
                               w0 >> 16, cnt, static_cast<unsigned long long>(acc / 19200ull));
        if (n <= 0) break;
        pos += static_cast<size_t>(n);
    }
    if (pos == 0u) {
        snprintf(buf, sizeof(buf), "empty");
        pos = 5u;
    }
    return SYSCTL_OUT(req, buf, pos + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_depth,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepDepthSysctl, "I", "SM8650 sleep depth: 0=WFI 1=C4 2=CL-D4 3=CL-E3+RPMh");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_wake_after,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepWakeAfterSysctl, "I", "Auto-wake timer seconds for sleep testing (0=off)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_wake_irq,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepWakeIrqSysctl, "I", "Hardware wake SPI: 0=off 1=PMIC(513) 2=TLMM(240)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_rpmh,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepRpmhSysctl, "I", "RPMh sleep TCS tier: 0=off 1=DDR 2=buses 3=buses+rails");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_ufs,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepUfsSysctl, "I", "UFS sleep park: 0=off 1=Hibern8 2=Hibern8+GCC-clocks");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_lpm_subs,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, lpmSubsSysctl, "A", "SM8650 SMEM subsystem sleep stats, UFS park and RSC wakeup");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pmic_alarm_test,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, pmicAlarmTestSysctl, "I", "Arm PMK8550 RTC alarm for N seconds while awake (0=off)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_sleep_psci_raw,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, sleepPsciRawSysctl, "IU", "Raw PSCI CPU_SUSPEND power_state override");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_usb_probe,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    nullptr, 0, usbProbeSysctl, "A", "Send/read PMIC-GLINK battmgr property (op prop val)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_lpm_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, lpmStatsSysctl, "A", "SM8650 rpmh-stats aosd/cxsd/ddr and deep sleep state");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_ddr_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, ddrStatsSysctl, "A", "SM8650 live DDR frequency residency from rpmh-stats");

// INTID 513 is shared. In the short E3 DDR retries only, an unrelated
// EE0 interrupt can wait for the normal wake handler. Never acknowledge
// it here, and stop on any ambiguity or new key/alarm status.
bool pmicWakePending(bool allowForeign) {
    const uint32_t gic = armcpu_gic_spi_status(kWakeSpiPmic);
    if (!(gic & 1u)) return false;
    if (!allowForeign || gic != 3u || pmicRoute() != PmicArmed ||
        selectedWakeIrq() != 1 || !gIntrVa ||
        gSpmiApids == 0u || gSpmiApids > 1024u ||
        gPmicKey.rc != 0 || gPmicKey.owner != 0u || !gPmicKey.chn ||
        gPmicAlarm.rc != 0 || gPmicAlarm.owner != 0u || !gPmicAlarm.chn ||
        gPmicKey.apid < 0 || gPmicAlarm.apid < 0) return true;
    const uint32_t keyApid = static_cast<uint32_t>(gPmicKey.apid);
    const uint32_t alarmApid = static_cast<uint32_t>(gPmicAlarm.apid);
    if (keyApid >= gSpmiApids || alarmApid >= gSpmiApids || keyApid == alarmApid) return true;
    const uint32_t words = (gSpmiApids + 31u) / 32u;
    bool sawForeign = false;
    for (uint32_t w = 0u; w < words; ++w) {
        const uint32_t pend = rd32(gIntrVa, 4u * w);
        if (!pend) continue;
        if (pend == UINT32_MAX) return true;
        const uint32_t rem = gSpmiApids - w * 32u;
        const uint32_t valid = rem >= 32u ? UINT32_MAX : ((1u << rem) - 1u);
        uint32_t owned = 0u;
        if (keyApid / 32u == w) owned |= 1u << (keyApid % 32u);
        if (alarmApid / 32u == w) owned |= 1u << (alarmApid % 32u);
        if (pend & (~valid | owned)) return true;
        sawForeign = true;
    }
    if (!sawForeign) return true;
    return rd32(gPmicKey.chn, kSpmiIrqStatus) != 0u ||
           rd32(gPmicAlarm.chn, kSpmiIrqStatus) != 0u;
}

// ArmCpu calls this only after the secondary CPUs are off, with interrupts
// masked and a routable wake SPI. C4/D4/E3 stop the local virtual timer.
// Return 0 for deep entry, -1 for WFI with the PON/Hall poll, or +1
// to check a serviced edge after board prepare and before the first wait.
int suspendStandbyPoll() {
    const bool armedBaseline = gSleepKeyArmed;
    gSleepKeyArmed = false;
    gEntryKeyWake = false;
    const uint32_t state = armcpu_sleep_deep[0];
    if (__atomic_load_n(&gSleepConfigBusy, __ATOMIC_ACQUIRE)) return -1;
    if (!state || pmicRoute() != PmicArmed || gPmicKey.rc || !gPmicKey.chn ||
        armcpu_sleep_force_wake_spi(0, 0u) != kWakeSpiPmic) return -1;
    // A key already in flight needs neither deep entry nor a new RTC alarm.
    if (rd32(gPmicKey.chn, kSpmiIrqStatus) & gPmicKey.bit) return -1;
    // A rising PON serviced during WillSleep already cleared HW status.
    if (armedBaseline && __atomic_load_n(&gPmicKeyHits, __ATOMIC_ACQUIRE) != gSleepKeyHits) {
        gEntryKeyWake = true;
        return 1;
    }
    const uint32_t seconds = armcpu_sleep_wake_after(0, 0u);
    if (seconds) {
        gAlarmRc = spmiAlarmSet(seconds);
        if (gAlarmRc != 0) return -1;
    }
    gArmedState = state;
    return 0;
}

} // namespace

// Called once from registerStandby() after ArmCpu platform sleep is registered.
// Arms PMIC0 SPI 513 and enables default Cluster-E3 (0x0100c344) deep sleep out of the box.
extern "C" void tb710fu_lpm_init_boot(void) {
    gSleepKeyHits = __atomic_load_n(&gPmicKeyHits, __ATOMIC_ACQUIRE);
    gSleepKeyArmed = false;
    gEntryKeyWake = false;
    int depth = __atomic_load_n(&gSleepDepth, __ATOMIC_ACQUIRE);
    (void)PE_parse_boot_argn("tb710fu-sleep-depth", &depth, sizeof(depth));
    if (depth < 0) depth = 0;
    if (depth > 3) depth = 3;
    if (armcpu_sleep_register_deep(suspendStandbyPoll, nullptr) != 0) depth = 0;
    SleepConfigUpdate update;
    if (!update.acquired) return;
    gDeferredDepth = 0;
    if (depth) enableBootDepth(depth);
    else __atomic_store_n(&gSleepDepth, 0, __ATOMIC_RELEASE);
}

// Blocking PM context (before secondary cores power off): map MMIO windows & cmd-db.
extern "C" void tb710fu_lpm_before_sleep(void) {
    gArmedState = 0u;
    gAlarmRc = 1;
    gEntryKeyWake = false;
    gSleepKeyHits = __atomic_load_n(&gPmicKeyHits, __ATOMIC_ACQUIRE);
    gSleepKeyArmed = true;
    (void)ensureStatsMapped();
    {
        SleepConfigUpdate update;
        if (update.acquired && gDeferredDepth) {
            if (pmicRoute() == PmicStorm) gDeferredDepth = 0;
            else enableBootDepth(gDeferredDepth);
        }
    }
    if (__atomic_load_n(&gSleepDepth, __ATOMIC_ACQUIRE) >= 3) {
        (void)ensureRpmhInited();
    }
    if (__atomic_load_n(&gSleepUfsMode, __ATOMIC_ACQUIRE) >= 1) {
        (void)ensureUfsMapped();
    }
}

// Masked boot-core context (secondary cores already CPU_OFF): arm OSI + UFS park + RPMh sleep TCS.
extern "C" void tb710fu_lpm_enter_masked(void) {
    // Only the matching, armed state may issue cluster or SoC votes.
    // A raw override or a refused tick can differ from the depth sysctl.
    const uint32_t state = gArmedState;
    gArmedState = 0u;
    const bool cluster = state == kSleepStates[2] || state == kSleepStates[3];
    const int rpmhMode = __atomic_load_n(&gSleepRpmhMode, __ATOMIC_ACQUIRE);
    const bool allowForeign = state == kSleepStates[3] && rpmhMode == 1;
    const int ufsMode = __atomic_load_n(&gSleepUfsMode, __ATOMIC_ACQUIRE);
    gLastOsiRc = 1; // not requested on WFI/C4
    gLastVotesRc = 0;
    gAdspWaitMs = 0u;
    gAdspAwakeMask = 0x700u; // unchecked this cycle
    gVotesActive = 0u;
    gWakeKnownCount = 0u;
    gPmicWakeReason = 0u;
    gUfsParkRc = 1;
    gUfsUnparkRc = 1;
    beginResidency(state);
    if (gEntryKeyWake) return;
    // A new rising edge can arrive after normal IRQ delivery stops. Never
    // clear it on entry, even if the status read still returned zero.
    const auto wakeLatched = [] {
        if (pmicRoute() != PmicArmed || selectedWakeIrq() != 1) return false;
        if (gPmicKey.chn && (rd32(gPmicKey.chn, kSpmiIrqStatus) & gPmicKey.bit)) return true;
        return gAlarmRc == 0 && gPmicAlarm.chn && (rd32(gPmicAlarm.chn, kSpmiIrqStatus) & gPmicAlarm.bit);
    };
    if (wakeLatched()) return;
    if (ufsMode >= 1) {
        gUfsParkRc = ufsPark(ufsMode);
        if (wakeLatched()) return;
    }
    bool osiOk = false;
    if (cluster) {
        // Recheck CPU_OFF on every sleep with a fresh 0 -> 1 handshake.
        // DENIED can outlive the first 3 ms while Gunyah retires a vCPU.
        // Bound both calls and elapsed time, and never wait out a wake IRQ.
        constexpr int32_t denied = -3;
        const uint64_t start = qtimerTicks();
        int32_t rc = -1;
        for (uint32_t tries = 0u; tries < 200u; ++tries) {
            rc = armcpu_sleep_set_osi(0u);
            if (rc == 0) rc = armcpu_sleep_set_osi(1u);
            if (rc != denied || tries == 199u || pmicWakePending(allowForeign) ||
                qtimerTicks() - start >= 19200ull * 20ull) break;
            spinUs(tries < 60u ? 50u : 100u);
        }
        gLastOsiRc = rc;
        osiOk = (rc == 0);
    }
    if (state == kSleepStates[3] && gRpmhReady && !wakeLatched()) {
        // Always inform AOP/RPMh that APPS has no immediate scheduled wakeup (~0ULL).
        rscWriteNextWake(~0ULL);
        if (rpmhMode >= 1 && osiOk) {
            // The optional bus and rail sets also affect storage, display
            // and graphics. Verify them before waiting for ADSP.
            if (rpmhMode >= 2) {
                if (gUfsParkRc != 0 || ufsMode < (rpmhMode >= 3 ? 2 : 1)) gLastVotesRc = -111;
                else if (!tb710fu_a750_sleep_ready || !tb710fu_a750_sleep_ready()) gLastVotesRc = -112;
                else if (!tb710fu_gop_sleep_ready || !tb710fu_gop_sleep_ready()) gLastVotesRc = -113;
                else if (armcpu_gic_spi_status(kWakeSpiPmic) & 1u) gLastVotesRc = -114;
                else if (!waitAdspRest()) gLastVotesRc = -110;
                if (gLastVotesRc < 0) return;
            } else if (gUfsParkRc == -11) {
                // ufsPark returns -11 on live/unreadable UTRLDBR or UTMRLDBR.
                gLastVotesRc = -111;
                return;
            }
            // A last active transaction may still own a TCS. Delay only
            // for busy, before sampling vote payloads. Budget ten 10 us
            // pauses, also checking elapsed time on the 19.2 MHz timer.
            int rc = activeTcsReady();
            if (rc == -16) {
                const uint64_t start = qtimerTicks();
                for (uint32_t tries = 1u; tries < 11u; ++tries) {
                    if (pmicWakePending(allowForeign) || wakeLatched() ||
                        qtimerTicks() - start >= 1920ull) break;
                    spinUs(10u);
                    if (pmicWakePending(allowForeign) || wakeLatched()) break;
                    rc = activeTcsReady();
                    if (rc != -16) break;
                }
            }
            if (rc != 0) {
                gLastVotesRc = rc;
                return;
            }
            const SleepVoteTable &tbl = (rpmhMode >= 3) ? gFullTable
                                      : (rpmhMode == 2 ? gBusTable : gDdrTable);
            const SleepVoteTable votes = snapshotWakeVotes(tbl);
            if (wakeLatched()) {
                gLastVotesRc = -114;
                return;
            }
            // Revalidate all banks in tcsSetsWrite before the first write.
            rc = tcsSetsWrite(votes);
            gLastVotesRc = rc;
            if (rc > 0) gVotesActive = 1u;
        }
    }
}

// Called from checkStandbyPower(513) on PMIC0 SPMI arbiter wake IRQ.
// Returns 1=power key, 2=RTC alarm, 0=spurious/foreign, -1=unreadable.
extern "C" int tb710fu_lpm_pmic_should_wake(void) {
    const bool entryKey = gEntryKeyWake;
    gEntryKeyWake = false;
    if (pmicRoute() != PmicArmed) return 0;
    if (entryKey) {
        gPmicWakeReason = 1u;
        return 1;
    }
    // Treat a failed read as an unclassified wake. Only actual latch
    // bits can authorize a clear or identify a power-key press.
    bool keyUnknown = false;
    if (gPmicKey.chn) {
        const uint32_t st = rd32(gPmicKey.chn, kSpmiIrqStatus);
        keyUnknown = st == UINT32_MAX;
        if (st && !keyUnknown) {
            wr32(gPmicKey.chn, kSpmiIrqClear, st);
            (void)spmiWrite8(gPmicKey.chn, 0x14u, static_cast<uint8_t>(st));
            if (st & gPmicKey.bit) {
                gPmicWakeReason = 1u;
                return 1;
            }
        }
    }
    if (gPmicAlarm.rc == 0 && gPmicAlarm.chn) {
        const uint32_t st = rd32(gPmicAlarm.chn, kSpmiIrqStatus);
        if (st == UINT32_MAX) return -1;
        // dropForeign skips our APID. Drain unrelated latched bits here
        // so a level interrupt cannot bounce the CPU straight back out.
        const uint32_t other = st & ~static_cast<uint32_t>(gPmicAlarm.bit);
        if (other) {
            wr32(gPmicAlarm.chn, kSpmiIrqClear, other);
            (void)spmiWrite8(gPmicAlarm.chn, 0x14u, static_cast<uint8_t>(other));
        }
        if (st & gPmicAlarm.bit) {
            // Keep restore as a retry only if this masked disarm fails.
            if (spmiAlarmOff() == 0) gAlarmRc = 1;
            gPmicWakeReason = 2u;
            return 2;
        }
    }
    if (keyUnknown) return -1;
    dropForeign();
    return 0;
}

// Masked boot-core context right after wake (inline or reset-vector sleepDeepFinish).
// Returns 1=power key, 2=RTC alarm, 0=other/unclassified.
extern "C" int tb710fu_lpm_exit_masked(void) {
    gSleepKeyArmed = false;
    gEntryKeyWake = false;
    const bool armed = pmicRoute() == PmicArmed;
    uint32_t reason = armed ? gPmicWakeReason : 0u;
    // A reset-vector wake may leave no GIC pending bit for should_wake.
    // Capture the PMIC latches before the usual cleanup. Only this sleep's
    // armed RTC counts, and a power press takes priority over the timer.
    if (gAlarmRc == 0) {
        if (armed && !reason && gPmicAlarm.rc == 0 && gPmicAlarm.chn) {
            const uint32_t st = rd32(gPmicAlarm.chn, kSpmiIrqStatus);
            if (st != UINT32_MAX && (st & gPmicAlarm.bit)) reason = 2u;
        }
        spmiAlarmOff();
        gAlarmRc = 1;
    }
    if (armed && gPmicKey.chn) {
        const uint32_t st = rd32(gPmicKey.chn, kSpmiIrqStatus);
        if (st && st != UINT32_MAX) {
            if (st & gPmicKey.bit) reason = 1u;
            wr32(gPmicKey.chn, kSpmiIrqClear, st);
            (void)spmiWrite8(gPmicKey.chn, 0x14u, static_cast<uint8_t>(st));
        }
    }
    if (reason) {
        gPmicWakeReason = reason;
        // A handled wake breaks the empty IRQ run, even if its subsequent
        // unmasked interrupt arrives after both latches have been cleared.
        gPmicIdleRun = 0u;
        gPmicIdleTick = 0u;
    }
    if (gVotesActive) {
        tcsSetsOff();
        gVotesActive = 0u;
    }
    if (gUfsState.parked) {
        gUfsUnparkRc = ufsUnpark();
    }
    endResidency();
    return static_cast<int>(reason);
}

// Clear one-shot wake_after timer on resume so test timers never loop dark-wake forever.
extern "C" void tb710fu_lpm_after_wake(void) {
    if (armcpu_sleep_wake_after(0, 0u) != 0u) {
        (void)armcpu_sleep_wake_after(1, 0u);
    }
}
