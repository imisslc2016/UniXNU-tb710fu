// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU / SM8650Q-AB 4-domain CPU EPSS + L3 DVFS driver.
//
// Origin-Commit: breezeczz/UniXNU-caihong@5052611 (package/PadCpuFreq.cpp)
// Hardware addresses verified against TB710FU sm8650.dtsi (qcom,sm8650-cpufreq-epss /
// qcom,sm8650-epss-l3):
//   domain 0 (0x17d91000): hw slots=2 (A520 E-cores, MPIDR 0x000,0x100)
//   domain 1 (0x17d92000): hw slots=2 (A720-low,     MPIDR 0x500,0x600)
//   domain 2 (0x17d93000): hw slots=1 (Cortex-X4,    MPIDR 0x700)
//   domain 3 (0x17d94000): hw slots=3 (A720-high,    MPIDR 0x200,0x300,0x400)
//   L3 EPSS  (0x17d90000): shared-offset vote 0x90, LUT 0x100
//   Logical CPU -> EPSS domain is detected dynamically from /cpus/*/reg (MPIDR) at boot.
//
// Boot arg `tb710fu-cpufreq=<mode>` (default 4):
//   0  disabled
//   1  read-only: map windows, parse LUTs, log live state
//   3  static max non-turbo level on all 4 domains + L3
//   4  adaptive governor with GPU frame floor + L3 scaling
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "Tb710fuA750/QcomRpmh.h"
#include "Tb710fuPowerPolicy.h"

extern "C" {
extern uint64_t tb710fu_cpu_idle_mach(int cpu);
extern uint64_t tb710fu_touch_last_mach(void);
extern int tb710fu_a750_temp_deci_c(void);
extern uint32_t tb710fu_a750_dark_waits(void);
extern void tb710fu_wifi_idle_counts(uint32_t *, uint32_t *, uint32_t *) __attribute__((weak_import));
extern uint32_t tb710fu_ssc_dark_waits(void) __attribute__((weak_import));
extern uint32_t tb710fu_cdc_dark_waits(void) __attribute__((weak_import));
}

extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void);
extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t, uint32_t, uint32_t);

// The pinned scheduler exports this read-only accessor, declared in
// kern/sched_prim.h only under MACH_KERNEL_PRIVATE.
extern "C" perfcontrol_class_t thread_get_perfcontrol_class(thread_t);

namespace {
bool sameRunningThread(uint64_t id, perfcontrol_class_t cls) {
    thread_t t = current_thread();
    return t && thread_tid(t) == id && thread_get_perfcontrol_class(t) == cls;
}

int gPowerMode = TbPower::Balanced;
uint64_t gInteractionStart = 0;
uint64_t gPolicyChanged = 0;
// Keep the bright idle residency check for short, intermittent foreground work.
int gLatencyPolicy = TbPower::A720Dispatch | TbPower::BrightIdleStreak;
struct sysctl_oid gPowerModeOid;
// PM changes this under gLock. Odd means parked. An even value identifies
// one awake interval, so a sample spanning a complete suspend is stale too.
uint32_t gSleepCycle = 0;
// Snapshotted after the GPU parks. Its first lit job may precede CPU resume.
uint64_t gSleepLitCursor = 0;
uint64_t gSleepTouchCutoff = 0;
int gSleepSavedDdr = -1;
int gSleepSavedL3 = -1;
int gSleepDdrRc = -1;
char gSleepCpuReport[160] = "cpu_sleep: init";
struct sysctl_oid gSleepCpuOid;
struct sysctl_oid gLatencyPolicyOid;

int powerModeControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int mode = tb710fu_power_mode();
    const int err = sysctl_handle_int(oid, &mode, 0, req);
    if (err || !req->newptr) return err;
    if (!TbPower::valid(mode)) return EINVAL;
    if (__atomic_exchange_n(&gPowerMode, mode, __ATOMIC_RELEASE) != mode)
        tb710fu_governor_policy_changed();
    return 0;
}

int latencyPolicyControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int options = tb710fu_latency_policy();
    const int err = sysctl_handle_int(oid, &options, 0, req);
    if (err || !req->newptr) return err;
    if (options & ~TbPower::LatencyMask) return EINVAL;
    if (__atomic_exchange_n(&gLatencyPolicy, options, __ATOMIC_RELEASE) != options)
        tb710fu_governor_policy_changed();
    return 0;
}

void registerPowerMode() {
    auto &oid = gPowerModeOid;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_power_mode";
    oid.oid_handler = powerModeControl;
    oid.oid_fmt = "I";
    oid.oid_descr = "SM8650 energy mode: 0 automatic, 1 low, 2 high";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);

    auto &latency = gLatencyPolicyOid;
    latency.oid_parent = &sysctl__kern_children;
    latency.oid_number = OID_AUTO;
    latency.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    latency.oid_name = "tb710fu_latency_policy";
    latency.oid_handler = latencyPolicyControl;
    latency.oid_fmt = "I";
    latency.oid_descr = "Automatic mode flags: 1 A720 dispatch, 2 bright idle streak, 4 early GPU vote";
    latency.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&latency);
}

int sleepCpuSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s", gSleepCpuReport);
    return sysctl_handle_string(oid, buf, sizeof(buf), req);
}

void registerSleepCpuReport() {
    auto &oid = gSleepCpuOid;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_sleep_cpu";
    oid.oid_handler = sleepCpuSysctl;
    oid.oid_fmt = "A";
    oid.oid_descr = "TB710FU CPU/DDR vote state across system sleep";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

constexpr unsigned kDomains = 4;
constexpr unsigned kCpus = 6;
constexpr uint64_t kDomainBase[kDomains] = {0x17d91000, 0x17d92000, 0x17d93000, 0x17d94000};
constexpr unsigned kDomainHwSlots[kDomains] = {2, 2, 1, 3};
// Runtime-populated from IODeviceTree /cpus/*/reg (MPIDR) in detectCpuDomains().
// Default matches the 8 GB reference binning [0x000,0x300,0x400,0x500,0x600,0x700].
unsigned gCpuDomain[kCpus] = {0, 3, 3, 1, 1, 2};
uint32_t gCpuMpidr[kCpus] = {};
unsigned gCpuDomainsDetected = 0;
constexpr uint64_t kL3Base = 0x17d90000;
constexpr uint64_t kWindowSize = 0x1000;
constexpr uint32_t kRegEnable = 0x0;
constexpr uint32_t kRegDomainState = 0x20;
constexpr uint32_t kRegL3Vote = 0x90;
constexpr uint32_t kRegDcvsCtrl = 0xb0;
constexpr uint32_t kRegFreqLut = 0x100;
// Qualcomm EPSS VOLT_LUT, low 12 bits in mV (Linux v6.13 qcom-cpufreq-hw.c).
constexpr uint32_t kRegVoltLut = 0x200;
constexpr uint32_t kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;

// SM8650 RPMh BCM voting for CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV perfmode.
// Provenance: breezeczz/UniXNU-caihong package/PadCpuFreq.cpp.
constexpr uint64_t kRscBase = 0x17a20000ULL;
constexpr uint64_t kRscSize = 0x10000ULL;
constexpr uint32_t kRscTcs = 0xd00u;
constexpr unsigned kOwnedTcs = 2u;
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x20000u;
constexpr unsigned kDdrLevels = 10u;
constexpr uint32_t kCpuDdrKbps[kDdrLevels] = {
    0u, 2136718u, 3000000u, 6074218u, 6671875u,
    8171875u, 10687500u, 12449218u, 14398437u, 16500000u
};

// ---------------------------------------------------------------------------
// Static-desktop power tuning (rationale + rollback: scratch/reports/cpufreq-governor.md).
//
// Measured on a static desktop: an instantaneous sample reads d3 = 2956 MHz/100 %
// while the 10 s mean is d0 708/15 %, d1 2281/67 %, d2 724/4 %, d3 1109/19 %.
// The background load migrates between cores, so a one-window spike keeps
// maxPBusy pinned at 1000 and holds L3 at 2035 MHz plus DDR at level 9/9.
// The constants below separate "a single core was momentarily busy" from
// "the machine is really loaded"; framing (GPU submission in flight) is exempt
// and keeps the original instantaneous escalation, because under-provisioned
// DDR bandwidth during a frame is what historically produced severe stutter.
// ---------------------------------------------------------------------------
// Aggregate utilisation at or above which the window counts as "really loaded"
// without waiting for the sustain counter. This is the mean of the 4 per-domain
// peak busy rates (‰), so the sum must reach 2000: one core pinned at 100 %
// yields only 250 and a single hot domain plus a moderately busy one still stays
// under, while two domains saturating do trip it. The measured static desktop
// averages roughly 260 ‰ by this metric.
constexpr uint32_t kSustainedAvgPm = 500u;
// Ceiling for DDR when the window is not "really loaded": one background core
// cannot consume the full LPDDR5X tier, and level 5 (8.2 GB/s) keeps ACV
// perfmode off (< 10.69 GB/s) on an idle desktop. Framing bypasses this cap.
constexpr unsigned kTopCeilDdr = kDdrLevels - 5u;
// Slow polling only after all domains settle with the screen off.
constexpr uint32_t kDeepIdleBusyPm = 120u;
constexpr unsigned kDeepIdleTicks = 8u;
constexpr uint64_t kDdrInitDelayNs = 15000000000ull;
constexpr unsigned kDdrInitMaxAttempts = 3u; // initial + 2 transient retries

enum class DdrInitStatus : uint8_t {
    Ready,
    Retry,
    Failed,
};

struct BcmInfo {
    uint32_t addr;
    uint32_t unit;
    uint16_t width;
    uint8_t vcd;
    bool valid;
};

struct CpuDdrVoter {
    IOMemoryMap *rscMap;
    uintptr_t rscVa;
    QcomRscLayout layout;
    BcmInfo sh0;
    BcmInfo mc0;
    BcmInfo acv;
    uint32_t addrs[3];
    uint32_t words[kDdrLevels][3];
    unsigned count;
    bool ready;
    unsigned curLevel;
    uint32_t votesOk;
    uint32_t votesFail;
};

CpuDdrVoter gDdr = {};
unsigned gDdrEnable = 1;

struct Window {
    IOMemoryMap *map;
    uintptr_t va;
    // CPU domains cache a hardware row for voltage reads. L3 caches the
    // logical level that the sleep callbacks pass back to setL3Level().
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
    uint32_t minKHz;
    uint32_t maxKHz;
    unsigned rawRows;
    unsigned usableRows;
    uint32_t dcvsCtrl;
    uint32_t demand; // unparked logical level excluding a one-sample peer floor
    // Protected by this domain's vote lock. Let the regular down-hold age in
    // cur, but stop requesting it from EPSS while every CPU is quiet.
    uint8_t tailMode, quietSamples, parkedLevel;
    bool skipPassive; // do not reassert the idle floor after revoking a parked hold
};

struct Levels {
    unsigned count;
    uint8_t index[kLutEntries];
    uint32_t khz[kLutEntries];
};

struct LlccCpussState {
    unsigned stage = 0;
    uint32_t version = 0;
    unsigned banks = 0;
    uint32_t config = 0;
    uint32_t ways = 0;
    uint32_t before = 0;
    uint32_t after = 0;
};

Window gDomain[kDomains], gL3;
Window gCpuTsens0, gCpuTsens1;
Levels gLevels[kDomains], gL3Levels;
LlccCpussState gLlccCpuss;
unsigned gMode = 4;
unsigned gTurboOppEnabled = 1;
uint32_t gCapKHz = 0;
uint32_t gFloorKHz = 0;
unsigned gFrameMs = 250;
unsigned gFramePct = 42;
IOLock *gLock = nullptr;
unsigned gStarted = 0;
volatile uint32_t gStage = 0;
uint64_t gGovWindowNs;
uint32_t gGovChanges[kDomains];
uint32_t gPeerRise[kDomains]; // Cumulative additional CPU votes since boot.
uint32_t gGovMeanMHz[kDomains];
uint32_t gGovMeanBusy[kDomains];
volatile uint32_t gFrameWindows = 0;
volatile uint32_t gCurBusyPm[kDomains];

// perfctlCsw only tries its own domain lock, never the governor mutex.
// Without a lock the periodic governor remains the sole voter for that domain.
unsigned gPerfCtlEnabled = 1;
unsigned gPerfCtlRegistered = 0;
IOSimpleLock *gPerfVoteLock[kDomains] = {};
uint32_t gPerfDomainReady[kDomains] = {};
uint32_t gCurLevelIdx[kDomains] = {};
uint32_t gPerfCapLevel[kDomains] = {};
// Immutable once gPerfDomainReady is published. A switch back to the
// previous mode cannot pair its cached value with another mode's rows.
struct PerfLevels {
    uint32_t wi, ui, initiated, idleKnee;
};
PerfLevels gPerfLevels[kDomains][TbPower::Performance + 1] = {};
PerfLevels gBalancedForeground[kDomains] = {};
uint32_t gA720DispatchLevel = 0;
uint32_t gScreenOffCached = 0;
uint32_t gFramingCached = 0;
uint32_t gTouchActiveCached = 0;
uint32_t gPerfModeCached = 0;
uint64_t gWiActiveEnd = 0;
uint64_t gWiMaxHoldAbs = 0;
uint64_t gSustainedRunAbs = 0;
uint64_t gEarlyRunAbs = 0, gEarlyCooldownAbs = 0;
uint64_t gSubmitStart = 0, gSubmitDurationAbs = 0;
TbPower::QuantumPeakWindow gQuantumPeak = {};
uint64_t gQuantumPeakMaxAgeAbs = 0;
uint64_t gGpuPeerMaxAgeAbs = 0;
constexpr int kGpuGamingDeciC = 740;
uint64_t gQueueWaitMinAbs = 0, gQueueWaitMaxAbs = 0;
constexpr uint32_t kPerfStateMagic = 0x54424647u;
// Stored in XNU's 8-byte aligned 64-byte thread->machine.perfctrl_state.
struct PerfThreadState {
    uint32_t magic, cycle;
    uint64_t threadId, offTime;
    uint32_t mode, cls;
};
static_assert(sizeof(PerfThreadState) <= 64u && alignof(PerfThreadState) <= 8u,
              "PerfThreadState exceeds XNU perfctrl_state");
enum class IdleSample { Busy, Domain, System };

struct alignas(64) PerfCswCounter {
    uint64_t value;
    uint64_t quantumRises;
    // The scheduler owns these fields on the current CPU.
    uint64_t started, threadId, lastEarlyArm;
    uint32_t cycle, mode;
    perfcontrol_class_t cls;
    bool earlyPending;
    // A single atomic snapshot for the governor. 0 is IDLE, 1 is a
    // running thread without a foreground vote.
    uint64_t running;
};
static_assert(sizeof(PerfCswCounter) == 64u, "keep scheduler counters on one cache line");
static_assert(kLutEntries <= 256u, "foreground row must fit in the low byte");

// Bits 63:32 are the sleep cycle, 31:8 the mode plus one, 7:0 the LUT row.
constexpr uint64_t foregroundKey(uint32_t cycle, uint32_t mode) {
    return (uint64_t(cycle) << 32) | ((mode + 1u) << 8);
}

PerfCswCounter gPerfCswCount[kCpus] = {};
uint64_t gPerfWiNotifyCount = 0;
uint64_t gPerfWiCtlCount = 0;
uint32_t gPerfFastUps[kDomains] = {};

inline uint32_t rd32(uintptr_t base, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

inline void wr32Relaxed(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
}

inline void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint32_t lutKHz(uint32_t row) {
    const uint32_t src = row >> 30;
    const uint32_t lval = row & 0xff;
    return src ? kXoKHz * lval : kGpllHalfKHz;
}

// SM8650 CPU TSENS v2 sensors (TB710FU adt-input.dts):
//   tsens0@0xc228000: sensors 1..14 (cpuss-0..3, cpu-2-*, cpu-1-0/1-*)
//   tsens1@0xc229000: sensors 1..5  (cpu-1-2-*, cpu-0-0/1-0)
// Falls back to GPU TSENS only if both CPU TSENS windows are unavailable.
constexpr uint64_t kCpuTsens0Base = 0xc228000ULL;
constexpr uint64_t kCpuTsens1Base = 0xc229000ULL;

int readTsensBankMaxDeciC(uintptr_t va, unsigned firstSensor, unsigned lastSensor,
                          int16_t *prev = nullptr, int *heldMax = nullptr) {
    int maxDeciC = -1;
    for (unsigned s = firstSensor; s <= lastSensor; ++s) {
        if (va) {
            const unsigned off = 0xa0u + 4u * s;
            uint32_t v = rd32(va, off);
            for (unsigned t = 1u; !(v & (1u << 21)) && t < 3u; ++t) v = rd32(va, off);
            // The upper half of the signed 12-bit field is negative.
            // Only positive readings below 150 C qualify as live CPU data.
            const int raw = static_cast<int>(v & 0xfffu);
            if (v != UINT32_MAX && (v & (1u << 21)) && raw < 1500) {
                if (raw > maxDeciC) maxDeciC = raw;
                if (raw > 0) {
                    if (prev) prev[s - firstSensor] = static_cast<int16_t>(raw);
                    continue;
                }
            }
        }
        if (prev && heldMax && prev[s - firstSensor] > *heldMax)
            *heldMax = prev[s - firstSensor];
    }
    return maxDeciC;
}

// Private to the governor thread. A cooler neighbour must not release the
// taper when the hottest sensor drops out. Keep that sensor's last usable
// sample as a floor until it recovers, separate from live telemetry.
struct CpuTsensHistory {
    static constexpr unsigned kBank0Sensors = 14u;
    static constexpr unsigned kBank1Sensors = 5u;
    int16_t bank0[kBank0Sensors];
    int16_t bank1[kBank1Sensors];
};

int readCpuTsensDeciC(bool *bothBanks = nullptr, CpuTsensHistory *history = nullptr,
                      int *heldMax = nullptr) {
    if (heldMax) *heldMax = 0;
    const int t0 = readTsensBankMaxDeciC(gCpuTsens0.va, 1u, CpuTsensHistory::kBank0Sensors,
                                         history ? history->bank0 : nullptr, heldMax);
    const int t1 = readTsensBankMaxDeciC(gCpuTsens1.va, 1u, CpuTsensHistory::kBank1Sensors,
                                         history ? history->bank1 : nullptr, heldMax);
    if (bothBanks) *bothBanks = (t0 > 0 && t1 > 0);
    const int cpuMax = (t0 > t1) ? t0 : t1;
    return (cpuMax > 0) ? cpuMax : tb710fu_a750_temp_deci_c();
}

// SM8650 LLCC CPUSS (SCID 1, 5120 KiB, priority 1, bonus_ways 0xffffff, activate_on_init).
// Provenance: Linux drivers/soc/qcom/llcc-qcom.c sm8650_data[] (LLCC_CPUSS) &
// TB710FU adt-input.dts /soc/cache-controller@25000000 (llcc-v50, 4 banks).
IOMemoryMap *mapLlccMmio(uint64_t phys, size_t bytes, bool writeable) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
    if (!mem) return nullptr;
    const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache | (writeable ? 0 : kIOMapReadOnly);
    IOMemoryMap *m = mem->map(opts);
    mem->release();
    return m;
}

void activateLlccCpuss(LlccCpussState &s) {
    uint32_t enabled = 1u;
    PE_parse_boot_argn("tb710fu-llcc-cpuss", &enabled, sizeof(enabled));
    if (enabled != 1u) return;

    constexpr uint64_t kLlccBase = 0x25000000ULL;
    constexpr uint64_t kLlccBroadcast = 0x25800000ULL;
    constexpr unsigned kSlice = 1u; // LLCC_CPUSS
    constexpr unsigned kCapacityKiB = 5120u;
    constexpr uint32_t kAttr = ((kCapacityKiB * 1024u / 4u / 64u) << 16) | (1u << 4);
    s.stage = 1u;

    IOMemoryMap *common = mapLlccMmio(kLlccBase + 0x34000ULL, 0x1000u, false);
    if (!common) return;
    s.version = rd32(common->getVirtualAddress(), 0u);
    s.banks = rd32(common->getVirtualAddress(), 0xcu) >> 28;
    common->release();
    if ((s.version >> 24) != 5u || s.banks != 4u) return;

    IOMemoryMap *states[4] = {};
    IOMemoryMap *configs[4] = {};
    auto releaseBanks = [&]() {
        for (unsigned i = 0; i < 4u; ++i) {
            if (states[i]) { states[i]->release(); states[i] = nullptr; }
            if (configs[i]) { configs[i]->release(); configs[i] = nullptr; }
        }
    };

    const uint32_t bit = 1u << kSlice;
    constexpr unsigned kRegs[] = {0xf00u, 0xf0cu, 0xf10u, 0xf14u, 0xf18u, 0xf1cu,
                                  0xf20u, 0xf24u, 0xf28u, 0xf30u, 0xf2cu};
    constexpr unsigned kRegCount = sizeof(kRegs) / sizeof(kRegs[0]);
    uint32_t original[kRegCount] = {};
    uint32_t wanted[kRegCount] = {};
    bool active = true;
    unsigned emptyBanks = 0u;

    for (unsigned i = 0; i < 4u; ++i) {
        configs[i] = mapLlccMmio(kLlccBase + uint64_t(i) * 0x200000ULL + 0x21000ULL, 0x1000u, false);
        states[i] = mapLlccMmio(kLlccBase + uint64_t(i) * 0x200000ULL + uint64_t(kSlice) * 4096ULL, 0x1000u, false);
        if (!configs[i] || !states[i]) { releaseBanks(); return; }
        const uintptr_t cfg = configs[i]->getVirtualAddress();
        s.config = rd32(cfg, 4u + kSlice * 8u);
        s.ways = rd32(cfg, 0x100u + kSlice * 4u);
        s.before = rd32(states[i]->getVirtualAddress(), 4u);
        const uint32_t slot0 = rd32(cfg, kSlice * 8u);
        if (slot0 != 0u || ((s.before & 3u) != 1u && (s.before & 3u) != 2u)) { releaseBanks(); return; }
        const bool empty = (s.config == 0u && s.ways == 0u && (s.before & 3u) == 2u);
        if (empty) ++emptyBanks;
        else if (s.config != kAttr || s.ways != 0xffffffu) { releaseBanks(); return; }
        for (unsigned j = 0; j < kRegCount; ++j) {
            const uint32_t obs = rd32(cfg, kRegs[j]);
            if ((obs == UINT32_MAX && kRegs[j] != 0xf30u) || (i > 0u && original[j] != obs)) {
                releaseBanks();
                return;
            }
            original[j] = obs;
            wanted[j] = obs & ~bit;
            if (!empty && obs != wanted[j]) { releaseBanks(); return; }
        }
        active &= ((s.before & 3u) == 1u);
    }

    if (emptyBanks != 0u) {
        if (emptyBanks != 4u) { releaseBanks(); return; }
        IOMemoryMap *bcast = mapLlccMmio(kLlccBroadcast + 0x21000ULL, 0x1000u, true);
        if (!bcast) { releaseBanks(); return; }
        const uintptr_t cfg = bcast->getVirtualAddress();
        for (unsigned j = 0; j < kRegCount; ++j) {
            if (rd32(cfg, kRegs[j]) != original[j]) { bcast->release(); releaseBanks(); return; }
        }
        wr32Relaxed(cfg, 4u + kSlice * 8u, kAttr);
        wr32Relaxed(cfg, 0x100u + kSlice * 4u, 0xffffffu);
        for (unsigned j = 0; j < kRegCount; ++j) {
            if (original[j] != wanted[j]) wr32Relaxed(cfg, kRegs[j], wanted[j]);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        bool verified = true;
        for (unsigned i = 0; i < 4u && verified; ++i) {
            const uintptr_t at = configs[i]->getVirtualAddress();
            s.config = rd32(at, 4u + kSlice * 8u);
            s.ways = rd32(at, 0x100u + kSlice * 4u);
            if (s.config != kAttr || s.ways != 0xffffffu) verified = false;
            for (unsigned j = 0; j < kRegCount && verified; ++j) {
                if (rd32(at, kRegs[j]) != wanted[j]) verified = false;
            }
        }
        if (!verified) {
            for (unsigned j = 0; j < kRegCount; ++j) {
                if (original[j] != wanted[j]) wr32Relaxed(cfg, kRegs[j], original[j]);
            }
            wr32Relaxed(cfg, 0x100u + kSlice * 4u, 0u);
            wr32Relaxed(cfg, 4u + kSlice * 8u, 0u);
            __asm__ volatile("dsb sy" ::: "memory");
            bcast->release();
            releaseBanks();
            return;
        }
        bcast->release();
    }

    s.stage = 2u;
    if (!active) {
        IOMemoryMap *ctrl = mapLlccMmio(kLlccBroadcast + uint64_t(kSlice) * 4096ULL, 0x1000u, true);
        if (!ctrl) { releaseBanks(); return; }
        const uintptr_t addr = ctrl->getVirtualAddress();
        wr32(addr, 0u, 3u);
        wr32(addr, 0u, 2u);
        for (unsigned us = 0; us < 100u; ++us) {
            active = true;
            for (unsigned i = 0; i < 4u; ++i) {
                s.after = rd32(states[i]->getVirtualAddress(), 4u);
                active &= ((s.after & 0x13u) == 0x11u);
            }
            if (active) break;
            IODelay(1);
        }
        if (!active) { ctrl->release(); releaseBanks(); return; }
        wr32(addr, 8u, 1u);
        ctrl->release();
    }
    releaseBanks();
    s.stage = 3u;
}

// SM8650 Hardware Bandwidth Monitors (R3 memlat-style DDR/L3 voting).
// Provenance: TB710FU adt-input.dts & Linux drivers/soc/qcom/icc-bwmon.c.
//   bwmon-llcc (v4, CPU->LLCC): base 0x240b7400 (page 0x240b7000 + 0x400), count_unit=64 KiB
//   bwmon-ddr  (v5, LLCC->DDR): base 0x24091000 (page 0x24091000 + 0x000), count_unit=64 KiB
//   SM8650 LLCC->DDR uses the sc7280 V5 clear protocol (Linux v6.18
//   sm8650.dtsi, icc-bwmon.c). Deassert both clears before re-enabling.
//   hw_timer_hz = 19.2 MHz; sample_ms = 4 ms -> 1 count = 16 MB/s.
struct BwmonRegs {
    uint64_t pagePhys;
    uint32_t baseOff;
    uint32_t irqClear;
    uint32_t irqEnable;
    uint32_t irqMask;
    uint32_t enable;
    uint32_t clear;
    uint32_t sampleWin;
    uint32_t thresHigh;
    uint32_t thresMed;
    uint32_t thresLow;
    uint32_t zoneActions;
    uint32_t thresCount;
    uint32_t zoneMax0;
    bool needsForceClear; // V5 (qcom,sc7280-llcc-bwmon): clear/irqClear must return to 0
};

constexpr BwmonRegs kBwmonLlccRegs = {
    0x240b7000ULL, 0x400u,
    0x108u, 0x10cu, 0xf0u,
    0x2a0u, 0x2a4u, 0x2a8u,
    0x2acu, 0x2b0u, 0x2b4u,
    0x2b8u, 0x2bcu, 0x2e0u,
    false
};

constexpr BwmonRegs kBwmonDdrRegs = {
    0x24091000ULL, 0x000u,
    0x008u, 0x00cu, 0x0fu,
    0x010u, 0x014u, 0x020u,
    0x024u, 0x028u, 0x02cu,
    0x030u, 0x034u, 0x044u,
    true
};

constexpr uint32_t kBwmonSampleMs = 4u;
constexpr uint32_t kBwmonWindowTicks = kBwmonSampleMs * 19200u; // 76800 (19.2 MHz * 4 ms)
constexpr uint32_t kBwmonUnitMbps = 16u;                        // 64 KiB / 4 ms = 16 MB/s

struct BwmonState {
    IOMemoryMap *map = nullptr;
    uintptr_t base = 0;
    bool ready = false;
    bool stale = false;
    uint32_t stage = 0; // 0=off, 1=mapped, 2=probe_fail, 3=ready
    uint32_t lastMbps = 0;
    uint32_t peakMbps = 0;
    uint32_t samples = 0;
    uint32_t boosts = 0;
};

BwmonState gBwmonLlcc = {};
BwmonState gBwmonDdr = {};
unsigned gBwmonEnable = 1;

void initBwmon(BwmonState &b, const BwmonRegs &r) {
    b.map = mapLlccMmio(r.pagePhys, 0x1000u, true);
    if (!b.map) return;
    b.stage = 1u;
    const uintptr_t page = b.map->getVirtualAddress();
    const uintptr_t va = page + r.baseOff;
    const uint32_t enPre = page ? rd32(va, r.enable) : UINT32_MAX;
    const uint32_t winPre = page ? rd32(va, r.sampleWin) : UINT32_MAX;
    if (enPre == UINT32_MAX || winPre == UINT32_MAX) {
        b.stage = 2u;
        b.map->release();
        b.map = nullptr;
        return;
    }
    wr32(va, r.enable, 0u);
    wr32(va, r.irqEnable, 0u);
    wr32(va, r.irqClear, r.irqMask);
    if (r.needsForceClear && r.irqMask) wr32(va, r.irqClear, 0u);
    wr32(va, r.clear, 0x3u); // BWMON_CLEAR_CLEAR | BWMON_CLEAR_CLEAR_ALL
    if (r.needsForceClear) wr32(va, r.clear, 0u);
    wr32(va, r.sampleWin, kBwmonWindowTicks);
    wr32(va, r.thresLow, 0u);
    wr32(va, r.thresMed, 0u);
    wr32(va, r.thresHigh, 0u);
    wr32(va, r.zoneActions, 0x95250901u);
    wr32(va, r.thresCount, 0xffffffffu);
    wr32(va, r.enable, 1u);
    const uint32_t winPost = rd32(va, r.sampleWin) & 0xfffffu;
    if (winPost != kBwmonWindowTicks) {
        wr32(va, r.enable, 0u);
        b.stage = 2u;
        b.map->release();
        b.map = nullptr;
        return;
    }
    b.base = va;
    b.ready = true;
    b.stage = 3u;
}

void clearBwmonPeak(BwmonState &b, const BwmonRegs &r) {
    wr32(b.base, r.enable, 0u);
    wr32(b.base, r.clear, 0x1u); // BWMON_CLEAR_CLEAR
    if (r.needsForceClear) wr32(b.base, r.clear, 0u);
    wr32(b.base, r.enable, 1u);
}

uint32_t sampleBwmon(BwmonState &b, const BwmonRegs &r) {
    if (!b.ready || !b.base) return 0u;
    uint32_t maxCnt = 0u;
    bool valid = false;
    for (unsigned z = 0; z < 4u; ++z) {
        const uint32_t raw = rd32(b.base, r.zoneMax0 + 4u * z);
        // Exclude an unavailable register before masking. 0xfff itself is valid.
        if (raw == UINT32_MAX) continue;
        const uint32_t v = raw & 0xfffu;
        valid = true;
        if (v > maxCnt) maxCnt = v;
    }
    if (!valid) {
        b.stale = true;
        __atomic_store_n(&b.lastMbps, 0u, __ATOMIC_RELAXED);
        return 0u;
    }
    // After an outage the peak can predate this wake. Clear it once
    // before trusting the next complete sampling window.
    clearBwmonPeak(b, r);
    if (b.stale) {
        b.stale = false;
        return 0u;
    }
    const uint32_t mbps = maxCnt * kBwmonUnitMbps;
    __atomic_store_n(&b.lastMbps, mbps, __ATOMIC_RELAXED);
    if (mbps > __atomic_load_n(&b.peakMbps, __ATOMIC_RELAXED)) {
        __atomic_store_n(&b.peakMbps, mbps, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&b.samples, 1u, __ATOMIC_RELAXED);
    return mbps;
}

void resetBwmon(BwmonState &b, const BwmonRegs &r) {
    if (!b.ready || !b.base) return;
    b.stale = rd32(b.base, r.enable) == UINT32_MAX;
    if (!b.stale) clearBwmonPeak(b, r);
    __atomic_store_n(&b.lastMbps, 0u, __ATOMIC_RELAXED);
}

inline uint16_t le16p(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32p(const uint8_t *p) {
    return static_cast<uint32_t>(le16p(p)) | (static_cast<uint32_t>(le16p(p + 2)) << 16);
}

bool parseCmdDbBcm(const uint8_t *db, size_t bytes, const char *name, bool needUnitWidth, BcmInfo &out) {
    out = {};
    if (!db || bytes < 144u || le32p(db + 4) != QCOM_CMD_DB_MAGIC) return false;
    uint8_t id[8] = {};
    for (unsigned i = 0; i < 8u && name[i]; ++i) id[i] = static_cast<uint8_t>(name[i]);
    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *slv = db + 8u + 16u * s;
        const uint16_t slvId = le16p(slv);
        if (!slvId) break;
        if (slvId != 5u) continue;
        const size_t heads = 144u + le16p(slv + 2);
        const size_t data = 144u + le16p(slv + 4);
        const size_t cnt = le16p(slv + 6);
        if (heads > bytes || cnt * 24u > bytes - heads) return false;
        for (size_t e = 0; e < cnt; ++e) {
            const uint8_t *ent = db + heads + 24u * e;
            bool match = true;
            for (unsigned i = 0; i < 8u; ++i) {
                if (ent[i] != id[i]) { match = false; break; }
            }
            if (!match) continue;
            const uint32_t addr = le32p(ent + 16);
            const size_t auxLen = le16p(ent + 20);
            const size_t auxOff = data + le16p(ent + 22);
            if (!addr || (addr & 3u) || auxLen != 8u || auxOff > bytes || auxLen > bytes - auxOff) return false;
            const uint8_t *aux = db + auxOff;
            const uint32_t unit = le32p(aux);
            const uint16_t width = le16p(aux + 4);
            const uint8_t vcd = aux[6];
            if (needUnitWidth && (!unit || !width)) return false;
            out.addr = addr;
            out.unit = unit;
            out.width = width;
            out.vcd = vcd;
            out.valid = true;
            return true;
        }
    }
    return false;
}

DdrInitStatus initCpuDdrVoter() {
    if (gDdr.ready) return DdrInitStatus::Ready;
    // A validated table survives a transient RSC mapping failure. Retry only
    // the missing step without rereading 128 KiB of uncached CMD DB.
    if (!gDdr.count) {
        IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
        IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (dbMem) dbMem->release();
        if (!dbMap) return DdrInitStatus::Retry;
        const uintptr_t dbVa = static_cast<uintptr_t>(dbMap->getVirtualAddress());
        if (!dbVa || dbMap->getLength() < kCmdDbSize) {
            dbMap->release();
            return DdrInitStatus::Retry;
        }
        uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
        if (!copy) {
            dbMap->release();
            return DdrInitStatus::Retry;
        }
        for (uint32_t off = 0; off < kCmdDbSize; off += 4u) {
            const uint32_t w = rd32(dbVa, off);
            memcpy(copy + off, &w, 4u);
        }
        dbMap->release();
        BcmInfo sh0 = {}, mc0 = {}, acv = {};
        const bool haveSh0 = parseCmdDbBcm(copy, kCmdDbSize, "SH0", true, sh0);
        const bool haveMc0 = parseCmdDbBcm(copy, kCmdDbSize, "MC0", true, mc0);
        const bool haveAcv = parseCmdDbBcm(copy, kCmdDbSize, "ACV", false, acv);
        IOFreeData(copy, kCmdDbSize);
        if (!haveSh0 || !haveMc0) return DdrInitStatus::Failed;

        gDdr.sh0 = sh0;
        gDdr.mc0 = mc0;
        gDdr.acv = acv;
        const BcmInfo list[3] = {sh0, mc0, acv};
        const unsigned busw[3] = {16u, 4u, 0u};
        const bool fixed[3] = {false, false, true};
        gDdr.count = haveAcv ? 3u : 2u;
        for (unsigned j = 0; j < gDdr.count; ++j) {
            gDdr.addrs[j] = list[j].addr;
            const bool commit = (j + 1u == gDdr.count) || (list[j].vcd != list[j + 1u].vcd);
            for (unsigned i = 0; i < kDdrLevels; ++i) {
                uint32_t data = commit ? 0x40000000u : 0u;
                const uint32_t kbps = kCpuDdrKbps[i];
                if (kbps) {
                    data |= 0x20000000u;
                    if (fixed[j]) {
                        if (kbps >= 10687500u) data |= 4u;
                    } else {
                        uint64_t peak = (static_cast<uint64_t>(kbps) * list[j].width) / busw[j];
                        peak = (peak * 1000ULL) / list[j].unit;
                        const uint32_t vote = peak > 0x3fffULL ? 0x3fffu : (peak ? static_cast<uint32_t>(peak) : 1u);
                        data |= (vote << 14) | vote;
                    }
                }
                gDdr.words[i][j] = data;
            }
        }
    }

    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (rscMem) rscMem->release();
    if (!rscMap) return DdrInitStatus::Retry;
    const uintptr_t rscVa = static_cast<uintptr_t>(rscMap->getVirtualAddress());
    if (!rscVa || rscMap->getLength() < kRscSize) {
        rscMap->release();
        return DdrInitStatus::Retry;
    }
    const uint32_t drvId = rd32(rscVa, 0u);
    if (drvId == UINT32_MAX) {
        rscMap->release();
        return DdrInitStatus::Retry;
    }

    gDdr.layout = qcom_rsc_layout(drvId);
    gDdr.rscMap = rscMap;
    gDdr.rscVa = rscVa;
    gDdr.curLevel = 0;
    gDdr.ready = true;
    printf("TB710FU cpufreq: DDR BCM voter ready (SH0=%#x MC0=%#x ACV=%#x cnt=%u)\n",
           gDdr.sh0.addr, gDdr.mc0.addr, gDdr.acv.addr, gDdr.count);
    return DdrInitStatus::Ready;
}

bool sendCpuDdrVote(unsigned level) {
    if (!gDdr.ready || !gDdr.rscVa || !gDdr.count || level >= kDdrLevels) return false;
    IOLock *lock = tb710fu_rpmh_tcs2_lock();
    if (!lock) { ++gDdr.votesFail; return false; }
    IOLockLock(lock);

    const QcomRscLayout &layout = gDdr.layout;
    const uint32_t bit = 1u << kOwnedTcs;
    const uint32_t own = kRscTcs + kOwnedTcs * layout.tcs_stride;
    QcomRpmhWrite ops[32];
    unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, gDdr.addrs, gDdr.words[level], gDdr.count, ops, 32u);
    const uint32_t waitMask = rd32(gDdr.rscVa, own + layout.wait_for_cmpl);
    if (!n || waitMask == UINT32_MAX || (rd32(gDdr.rscVa, kRscTcs + layout.irq_status) & bit) ||
        rd32(gDdr.rscVa, own + layout.status) != 1u) {
        ++gDdr.votesFail;
        IOLockUnlock(lock);
        return false;
    }

    const uintptr_t irqReg = gDdr.rscVa + kRscTcs;
    const uint32_t irqEn = tb710fu_rpmh_irq_update(irqReg, bit, bit);
    if (irqEn == UINT32_MAX) {
        ++gDdr.votesFail;
        IOLockUnlock(lock);
        return false;
    }
    for (unsigned i = 0; i + 1u < n; ++i) wr32Relaxed(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
    wr32(gDdr.rscVa, kRscTcs + ops[n - 1u].offset, ops[n - 1u].value);
    bool done = false;
    for (unsigned i = 0; i < 3020u; ++i) {
        const uint32_t irqStatus = rd32(gDdr.rscVa, kRscTcs + layout.irq_status);
        if (irqStatus != UINT32_MAX && (irqStatus & bit) &&
            rd32(gDdr.rscVa, own + layout.status) == 1u) {
            done = true;
            break;
        }
        IODelay(i < 25u ? 2u : 10u);
    }
    wr32Relaxed(gDdr.rscVa, own + layout.control, 1u << 16);
    n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 32u);
    for (unsigned i = 0; i < n; ++i) wr32Relaxed(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
    wr32(gDdr.rscVa, own + layout.wait_for_cmpl, 0u);
    // Always clear our TCS IRQ enable bit after polling finishes so we never
    // leave TCS 2 armed on the shared APPS RSC GIC SPI 5 line.
    (void)tb710fu_rpmh_irq_update(irqReg, bit, 0u);
    IOLockUnlock(lock);

    if (done) {
        gDdr.curLevel = level;
        ++gDdr.votesOk;
    } else {
        ++gDdr.votesFail;
    }
    return done;
}

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, kWindowSize);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    w.voted = -1;
    return w.va != 0;
}

void buildLevels(Window &w, Levels &l, bool filterTurbo) {
    l.count = 0;
    w.rawRows = 0;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t row = rd32(w.va, kRegFreqLut + i * 4);
        const uint32_t khz = lutKHz(row);
        if (!khz || (i > 0 && khz == prev)) break;
        w.rawRows = i + 1;
        prev = khz;
        if (filterTurbo && ((row >> 16) & 7) == 1) continue;
        if (gCapKHz && khz > gCapKHz) continue;
        unsigned at = l.count;
        while (at > 0 && l.khz[at - 1] > khz) {
            l.khz[at] = l.khz[at - 1];
            l.index[at] = l.index[at - 1];
            --at;
        }
        l.khz[at] = khz;
        l.index[at] = static_cast<uint8_t>(i);
        ++l.count;
    }
    if (!l.count && filterTurbo) {
        buildLevels(w, l, false);
        return;
    }
    if (gFloorKHz && l.count > 1) {
        unsigned first = 0;
        while (first + 1 < l.count && l.khz[first] < gFloorKHz) ++first;
        for (unsigned i = first; i < l.count; ++i) {
            l.khz[i - first] = l.khz[i];
            l.index[i - first] = l.index[i];
        }
        l.count -= first;
    }
    w.usableRows = l.count;
    w.minKHz = l.count ? l.khz[0] : 0;
    w.maxKHz = l.count ? l.khz[l.count - 1] : 0;
}

inline bool filterTurboForDomain(unsigned d) {
    /* d1/d3 are the two multi-slot A720 EPSS domains. Keep their turbo rows
     * opt-in because the silicon voltage margin still needs board validation. */
    return kDomainHwSlots[d] > 1u && !(gTurboOppEnabled && (d == 1u || d == 3u));
}

unsigned levelForKHz(unsigned d, uint32_t targetKHz) {
    const Levels &l = gLevels[d];
    if (!l.count) return 0u;
    unsigned idx = 0u;
    while (idx + 1u < l.count && l.khz[idx] < targetKHz) ++idx;
    return idx;
}

void initPerfLevels(unsigned d) {
    if (!gLevels[d].count) return;
    // Target kHz per domain [mode: Balanced=0, Saver=1][domain 0..3][WI, UI, IN, Knee].
    static constexpr uint32_t kTargetKHz[TbPower::Performance][kDomains][4] = {
        { // Balanced: low-voltage efficiency knees on SM8650 EPSS
            {1248000u, 1075200u,  902400u, 691200u}, // d0 A520
            {1497600u, 1286400u, 1075200u, 806400u}, // d1 A720-low
            {1708800u, 1497600u, 1171200u, 806400u}, // d2 Cortex-X4
            {1497600u, 1286400u, 1075200u, 806400u}, // d3 A720-high
        },
        { // Saver: minimum voltage tiers for web/video/reading
            {1075200u,  902400u,  787200u, 595200u},
            {1171200u,  998400u,  806400u, 614400u},
            {1286400u, 1075200u,  883200u, 691200u},
            {1171200u,  998400u,  806400u, 614400u},
        },
    };
    for (unsigned mode = 0; mode < TbPower::Performance; ++mode) {
        const auto &khz = kTargetKHz[mode][d];
        gPerfLevels[d][mode] = {levelForKHz(d, khz[0]), levelForKHz(d, khz[1]),
                                levelForKHz(d, khz[2]), levelForKHz(d, khz[3])};
    }
    const unsigned top = gLevels[d].count - 1u;
    gPerfLevels[d][TbPower::Performance] = {top * 85u / 100u, top * 75u / 100u,
                                           top * 75u / 100u, top * 35u / 100u};
    // Short user-initiated work often finishes before a second switch or
    // quantum. Restore the pre-wave1 dispatch rows for that work only. Keep
    // the fixed targets as minima on bins with a sparse or filtered LUT.
    const auto &normal = gPerfLevels[d][TbPower::Balanced];
    const auto &burst = gPerfLevels[d][TbPower::Performance];
    const auto higher = [](unsigned a, unsigned b) { return a > b ? a : b; };
    gBalancedForeground[d] = {higher(normal.wi, burst.wi), higher(normal.ui, burst.ui),
                              higher(normal.initiated, burst.initiated),
                              higher(normal.idleKnee, burst.idleKnee)};
    if (d == 3u) {
        // Use the existing 2112 MHz A720-high interaction target, rounded
        // to a real filtered row and bounded by the active foreground vote.
        const auto &fg = gBalancedForeground[d];
        const uint32_t row = levelForKHz(d, TbPower::policies[TbPower::Performance].cpuFloorKHz[d]);
        gA720DispatchLevel = higher(fg.idleKnee, row < fg.initiated ? row : fg.initiated);
    }
}

// Boot holds gLock before callbacks exist. After registration every writer
// shares the domain lock until all slots and the published index agree.
void setDomainLevel(unsigned d, unsigned at) {
    Window &w = gDomain[d];
    const uint32_t level = gLevels[d].index[at];
    wr32Relaxed(w.va, kRegPerfState, level);
    if (w.dcvsCtrl & 1) {
        for (unsigned c = 1; c < kDomainHwSlots[d]; ++c) {
            wr32Relaxed(w.va, kRegPerfState + c * 4, level);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&w.voted, static_cast<int>(level), __ATOMIC_RELAXED);
    __atomic_store_n(&w.votedKHz, gLevels[d].khz[at], __ATOMIC_RELAXED);
    __atomic_store_n(&gCurLevelIdx[d], at, __ATOMIC_RELEASE);
}

uint32_t sleepCycle() {
    return __atomic_load_n(&gSleepCycle, __ATOMIC_ACQUIRE);
}

uint32_t votedMHz(unsigned d) {
    return __atomic_load_n(&gDomain[d].votedKHz, __ATOMIC_RELAXED) / 1000u;
}

// Take the same mutex as PM before committing a sample. No domain spin
// lock is held here or across L3/DDR operations.
bool lockAwakeSample(uint32_t cycle) {
    IOLockLock(gLock);
    if (!(cycle & 1u) && cycle == sleepCycle()) return true;
    IOLockUnlock(gLock);
    return false;
}

inline bool quantumPeakEligible(uint32_t mode, uint32_t cycle, uint64_t timestamp) {
    return gQuantumPeak.eligible(mode, cycle, timestamp, gQuantumPeakMaxAgeAbs);
}

inline bool thermalWindowReady(uint32_t mode, uint32_t cycle, uint64_t timestamp) {
    // Acquire the GPU sample before consuming its temperature.
    if (!tb710fu_a750_cpu_peer_ready(timestamp, gGpuPeerMaxAgeAbs)) return false;
    const int gpu = tb710fu_a750_temp_deci_c();
    return gpu > 0 && gpu < kGpuGamingDeciC && quantumPeakEligible(mode, cycle, timestamp);
}

inline unsigned foregroundActiveLevel(unsigned d, uint32_t mode, perfcontrol_class_t cls) {
    const PerfLevels &levels = mode == TbPower::Balanced ? gBalancedForeground[d] : gPerfLevels[d][mode];
    return cls == PERFCONTROL_CLASS_UI ? levels.ui : levels.initiated;
}

enum class PerfVote { Normal, Foreground, Early, Quantum };

bool perfctlRaise(unsigned d, unsigned want, uint32_t sampledMode, uint32_t cycle = sleepCycle(),
                  PerfVote vote = PerfVote::Normal, uint64_t revisit = 0) {
    // Of the two revisits, only a full quantum extends logical demand.
    // Early votes expire at the next sample. Both use pre-filtered LUTs
    // and cached thermal evidence, with no IRQ-time sensor reads.
    const bool transient = vote == PerfVote::Early;
    const unsigned normal = want;
    const bool peak = vote == PerfVote::Quantum && d && gLevels[d].count > want + 1u &&
                      quantumPeakEligible(sampledMode, cycle, revisit);
    if (peak) want = gLevels[d].count - 1u;
    // Avoid lock traffic on the common no-change path. A cap or a new
    // governor vote can land between this check and the try-lock.
    const unsigned limit = __atomic_load_n(&gPerfCapLevel[d], __ATOMIC_RELAXED);
    if (want > limit) want = limit;
    Window &w = gDomain[d];
    if (want <= __atomic_load_n(&w.demand, __ATOMIC_RELAXED)) return false;
    if (transient && want <= __atomic_load_n(&gCurLevelIdx[d], __ATOMIC_RELAXED)) return false;
    IOSimpleLock *lock = gPerfVoteLock[d];
    if ((cycle & 1u) || !lock || !IOSimpleLockTryLock(lock)) return false;
    // The GPU can revoke its sample independently of the CPU governor.
    if ((transient || peak) && !thermalWindowReady(sampledMode, cycle, revisit)) {
        if (transient) {
            IOSimpleLockUnlock(lock);
            return false;
        }
        want = normal;
    }
    const unsigned cap = __atomic_load_n(&gPerfCapLevel[d], __ATOMIC_RELAXED);
    if (want > cap) want = cap;
    const unsigned previous = __atomic_load_n(&w.demand, __ATOMIC_RELAXED);
    // Displays can turn off between governor polls. This helper only reads
    // atomic display flags and never takes a display or backlight mutex.
    const bool accept = cycle == sleepCycle() &&
                        sampledMode == static_cast<uint32_t>(tb710fu_power_mode()) &&
                        sampledMode == __atomic_load_n(&gPerfModeCached, __ATOMIC_ACQUIRE) &&
                        !__atomic_load_n(&gScreenOffCached, __ATOMIC_RELAXED) &&
                        want < gLevels[d].count &&
                        want > previous &&
                        !tb710fu_displays_off();
    if (accept && !transient) {
        // A genuine new dispatch can reclaim only the unexpired portion of
        // the normal hold. A changed mode or tighter cap wins immediately.
        const bool track = vote != PerfVote::Normal && d >= 2u && sampledMode != TbPower::Saver &&
                           gPerfLevels[d][sampledMode].idleKnee;
        if (track && vote == PerfVote::Foreground && w.tailMode == sampledMode + 1 && w.parkedLevel > want)
            want = w.parkedLevel <= cap ? w.parkedLevel : cap;
        w.tailMode = track ? static_cast<uint8_t>(sampledMode + 1u) : 0;
        w.quietSamples = w.parkedLevel = 0;
    }
    const bool raise = accept && want > __atomic_load_n(&gCurLevelIdx[d], __ATOMIC_RELAXED);
    if (raise) {
        setDomainLevel(d, want);
        __atomic_fetch_add(&gPerfFastUps[d], 1u, __ATOMIC_RELAXED);
    }
    // A higher peer vote can hide a genuine dispatch. Keep its normal
    // demand without renewing the peak past the next governor sample.
    // A transient mid-quantum raise leaves the original hold unchanged.
    if (accept && !transient) {
        const unsigned demand = peak && want > normal ? normal : want;
        if (demand > previous) __atomic_store_n(&w.demand, demand, __ATOMIC_RELAXED);
    }
    IOSimpleLockUnlock(lock);
    return raise;
}

// Called with gLock held. Only the final cap, downshift and register writes
// need to exclude the scheduler. A tighter limit bypasses the hold immediately.
bool commitDomainVote(unsigned d, unsigned want, unsigned capIdx,
                      unsigned downHold, bool gradual, unsigned peerFloor,
                      unsigned &cur, unsigned &down, bool protectDispatch = false,
                      IdleSample idle = IdleSample::Busy) {
    const Levels &l = gLevels[d];
    IOSimpleLock *lock = gPerfVoteLock[d];
    IOInterruptState state{};
    if (lock) state = IOSimpleLockLockDisableInterrupt(lock);
    __atomic_store_n(&gPerfCapLevel[d], capIdx, __ATOMIC_RELAXED);
    unsigned dispatchFloor = 0;
    // Absorb actual demand, never the previous sample's peer floor.
    Window &w = gDomain[d];
    const unsigned fastIdx = __atomic_load_n(&w.demand, __ATOMIC_RELAXED);
    const unsigned mode = __atomic_load_n(&gPerfModeCached, __ATOMIC_RELAXED);
    if (w.tailMode != mode + 1u) w.tailMode = 0;
    const bool canPark = w.tailMode && idle == IdleSample::System && !peerFloor;
    const bool revoked = w.parkedLevel && !canPark;
    const bool fresh = fastIdx > cur;

    // Revoke the hidden hold on a mode, temperature or workload change.
    // A domain still below 4% must not wake solely to pay its old idle floor.
    if (idle == IdleSample::Busy || fastIdx) w.skipPassive = false;
    else if (revoked) w.skipPassive = true;
    if (w.skipPassive) want = 0;
    // Zero is also the initial unpublished value for a late EPSS domain.
    if (revoked || (fastIdx && fastIdx != cur && fastIdx < l.count)) {
        cur = fastIdx;
        down = 0;
    }
    if (want > capIdx) want = capIdx;
    if (want >= cur) {
        cur = want;
        down = 0;
    } else if (cur > capIdx || ++down >= downHold) {
        const unsigned prev = cur;
        cur = cur <= capIdx && gradual && cur > want + 2u ? cur - 2u : want;
        down = 0;
        // A foreground dispatch can find an adequate vote just before the
        // current sample expires. Preserve at most that row for this one
        // interval, without renewing the hold or bypassing a tighter cap.
        if (protectDispatch && prev <= capIdx) {
            const uint64_t key = foregroundKey(sleepCycle(), mode);
            for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
                if (gCpuDomain[cpu] != d) continue;
                const uint64_t run = __atomic_load_n(&gPerfCswCount[cpu].running, __ATOMIC_ACQUIRE);
                if ((run & ~0xffull) != key) continue;
                const unsigned row = static_cast<uint8_t>(run);
                if (row > dispatchFloor) dispatchFloor = row < prev ? row : prev;
            }
        }
    }
    if (!cur) w.tailMode = 0;
    // Before the first drop, catch a live arrival whose busy time may
    // still round to zero. Only a real dispatch can reclaim a parked hold.
    bool quiet = canPark && cur && !fresh;
    if (quiet && !w.parkedLevel) {
        for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
            if (gCpuDomain[cpu] != d) continue;
            if (__atomic_load_n(&gPerfCswCount[cpu].running, __ATOMIC_ACQUIRE)) {
                quiet = false;
                break;
            }
        }
    }
    if (!quiet) w.quietSamples = 0;
    else if (w.quietSamples < 2u) ++w.quietSamples;
    w.parkedLevel = w.quietSamples == 2u ? static_cast<uint8_t>(cur) : 0;
    const unsigned demand = w.parkedLevel ? 0u : cur;
    unsigned vote = demand;
    while (vote < capIdx && l.khz[vote] < peerFloor) ++vote;
    // Panel and policy edges can race both the sample and the switch.
    // Validate the optional floor here, off the common scheduler path.
    if (dispatchFloor && (mode != static_cast<uint32_t>(tb710fu_power_mode()) ||
                          tb710fu_displays_off()))
        dispatchFloor = 0;
    const bool peerRise = vote > demand && vote > dispatchFloor;
    if (dispatchFloor > vote) vote = dispatchFloor;
    const bool changed = __atomic_load_n(&gDomain[d].voted, __ATOMIC_RELAXED) != l.index[vote];
    if (changed) {
        if (peerRise) __atomic_fetch_add(&gPeerRise[d], 1u, __ATOMIC_RELAXED);
        setDomainLevel(d, vote);
    }
    if (demand != fastIdx) __atomic_store_n(&w.demand, demand, __ATOMIC_RELAXED);
    if (lock) IOSimpleLockUnlockEnableInterrupt(lock, state);
    return changed;
}

// XNU runs this callout before returning the old thread to the run queue.
// Keep no thread pointers and write state only on a qualifying switch out.
static __attribute__((noinline)) void rememberForeground(const PerfCswCounter &run,
        perfcontrol_event event, unsigned cpu, uint64_t now,
        const perfcontrol_thread_data &off, const perfcontrol_thread_data &on) {
    if (event != CONTEXT_SWITCH || !gCpuDomain[cpu] || !off.perfctl_state ||
        !off.thread_id || off.thread_id != run.threadId || off.perfctl_class != run.cls ||
        on.perfctl_class == PERFCONTROL_CLASS_IDLE || on.thread_id == run.threadId ||
        on.perfctl_state == off.perfctl_state || !gQueueWaitMinAbs ||
        now < run.started || now - run.started > gQueueWaitMaxAbs ||
        run.cycle != sleepCycle() || run.mode != __atomic_load_n(&gPerfModeCached, __ATOMIC_ACQUIRE) ||
        run.mode != static_cast<uint32_t>(tb710fu_power_mode()) ||
        __atomic_load_n(&gScreenOffCached, __ATOMIC_RELAXED) || tb710fu_displays_off()) return;
    const PerfThreadState hint{kPerfStateMagic, run.cycle, run.threadId, now,
                               run.mode, static_cast<uint32_t>(run.cls)};
    __builtin_memcpy(off.perfctl_state, &hint, sizeof hint);
}

// Consume once even if the incoming thread was demoted. Only the tag
// is inspected on ordinary dispatches. XNU zeroes this storage on creation.
static inline bool consumeForeground(void *storage) {
    uint32_t tag = 0;
    if (storage) __builtin_memcpy(&tag, storage, sizeof tag);
    if (__builtin_expect(tag != kPerfStateMagic, 1)) return false;
    const uint32_t zero = 0;
    __builtin_memcpy(storage, &zero, sizeof zero);
    return true;
}

static inline bool validForeground(const perfcontrol_thread_data &on, uint64_t now,
                                   uint32_t cycle, uint32_t mode) {
    PerfThreadState hint;
    __builtin_memcpy(&hint, on.perfctl_state, sizeof hint);
    return hint.threadId == on.thread_id && hint.cls == static_cast<uint32_t>(on.perfctl_class) &&
           hint.cycle == cycle && !(cycle & 1u) && hint.mode == mode &&
           hint.offTime && now >= hint.offTime && now - hint.offTime <= gQueueWaitMinAbs;
}

void updateWiActiveEnd(uint64_t deadline) {
    const uint32_t cycle = sleepCycle();
    if (cycle & 1u) return;
    const uint64_t now = mach_absolute_time();
    if (deadline <= now) return;
    const uint64_t maxEnd = now + gWiMaxHoldAbs;
    const uint64_t target = (deadline < maxEnd) ? deadline : maxEnd;
    uint64_t cur = __atomic_load_n(&gWiActiveEnd, __ATOMIC_RELAXED);
    while (target > cur) {
        if (sleepCycle() != cycle) return;
        if (__atomic_compare_exchange_n(&gWiActiveEnd, &cur, target, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

void perfctlWorkIntervalNotify(perfcontrol_state_t, perfcontrol_work_interval_t wi) {
    __atomic_fetch_add(&gPerfWiNotifyCount, 1ull, __ATOMIC_RELAXED);
    if (!wi) return;
    updateWiActiveEnd(wi->deadline);
}

void perfctlWorkIntervalCtl(perfcontrol_state_t, perfcontrol_work_interval_instance_t inst) {
    __atomic_fetch_add(&gPerfWiCtlCount, 1ull, __ATOMIC_RELAXED);
    if (!inst) return;
    if (inst->ctl == WORK_INTERVAL_START || inst->ctl == WORK_INTERVAL_UPDATE) {
        updateWiActiveEnd(inst->deadline);
    }
}

void perfctlCsw(perfcontrol_event event, uint32_t cpu_id, uint64_t timestamp, uint32_t,
                struct perfcontrol_thread_data *offcore,
                struct perfcontrol_thread_data *oncore,
                struct perfcontrol_cpu_counters *,
                uint64_t *timeout_ticks) {
    if (cpu_id >= kCpus) return;
    auto &run = gPerfCswCount[cpu_id];
    // IDLE deactivates XNU running timers without clearing their slots.
    // Cancel before every early return, or replace below for a new run.
    if (run.earlyPending) {
        run.earlyPending = false;
        if (timeout_ticks) *timeout_ticks = UINT64_MAX;
    }
    if (run.started && oncore && offcore && timestamp - run.started >= gQueueWaitMinAbs)
        rememberForeground(run, event, cpu_id, timestamp, *offcore, *oncore);
    run.started = 0;
    __atomic_store_n(&run.running, event == IDLE && oncore ? 0u : 1u, __ATOMIC_RELEASE);
    if (!oncore) return;
    // XNU serializes switches on each CPU. Stats readers never write here.
    const uint64_t prior = __atomic_load_n(&run.value, __ATOMIC_RELAXED);
    __atomic_store_n(&run.value, prior + 1, __ATOMIC_RELAXED);
    const bool resume = consumeForeground(oncore->perfctl_state);
    if (__atomic_load_n(&gScreenOffCached, __ATOMIC_RELAXED)) return;
    // Avoid the domain acquire for classes which cannot request a vote.
    const perfcontrol_class_t cls = oncore->perfctl_class;
    const bool ui = cls == PERFCONTROL_CLASS_REALTIME || cls == PERFCONTROL_CLASS_UI ||
                    cls == PERFCONTROL_CLASS_ABOVEUI;
    if (!ui && cls != PERFCONTROL_CLASS_USER_INITIATED && cls != PERFCONTROL_CLASS_NONUI) return;
    const unsigned d = gCpuDomain[cpu_id];
    if (d >= kDomains || !__atomic_load_n(&gPerfDomainReady[d], __ATOMIC_ACQUIRE)) return;

    const uint32_t cycle = sleepCycle();
    const uint64_t wiEnd = __atomic_load_n(&gWiActiveEnd, __ATOMIC_RELAXED);
    const bool wiActive = (wiEnd != 0u && timestamp < wiEnd);
    const uint32_t busyPm = __atomic_load_n(&gCurBusyPm[d], __ATOMIC_RELAXED);
    const uint32_t sampledMode = __atomic_load_n(&gPerfModeCached, __ATOMIC_ACQUIRE);
    const bool perfMode = sampledMode == TbPower::Performance;
    const bool touchAct = __atomic_load_n(&gTouchActiveCached, __ATOMIC_RELAXED) != 0u;
    const bool initiated = cls == PERFCONTROL_CLASS_USER_INITIATED;
    // XNU supplies the same-priority runnable delay in absolute ticks. A
    // queued foreground task has already lost part of its first frame.
    // Reuse the active row on P cores without waiting for a full quantum.
    const uint64_t wait = oncore->scheduling_latency_at_same_basepri;
    const bool pCoreFg = event == CONTEXT_SWITCH && oncore->thread_id != 0 && d != 0u &&
                         (sampledMode == TbPower::Balanced || perfMode) &&
                         (cls == PERFCONTROL_CLASS_UI || initiated);
    const bool queued = pCoreFg && gQueueWaitMinAbs != 0 && wait >= gQueueWaitMinAbs &&
                        wait <= gQueueWaitMaxAbs && wait <= timestamp;
    // A preempted foreground task that did real pre-quantum work and resumes
    // within a short gap should not reset back to the cold idle knee.
    const bool continued = __builtin_expect(resume, 0) && pCoreFg && gQueueWaitMinAbs &&
                           validForeground(*oncore, timestamp, cycle, sampledMode);
    // Default-QoS clients can run both command encoding and completion work.
    // Only a recent accepted lit job qualifies them, never a display timer.
    const uint64_t start = sampledMode == TbPower::Balanced
        ? __atomic_load_n(&gSubmitStart, __ATOMIC_ACQUIRE) : 0;
    const bool submitting = start && timestamp >= start && timestamp - start < gSubmitDurationAbs;
    const bool foreground = sampledMode == TbPower::Balanced &&
                            (submitting || initiated || queued || continued ||
                             (ui && (wiActive || touchAct || busyPm >= TbPower::cpuQuietPm)));
    const PerfLevels &levels = foreground ? gBalancedForeground[d] : gPerfLevels[d][sampledMode];
    const bool active = submitting || touchAct || queued || continued || busyPm >= 350u ||
                        (foreground && (wiActive || busyPm >= TbPower::cpuQuietPm)) ||
                        (perfMode && __atomic_load_n(&gFramingCached, __ATOMIC_RELAXED) != 0u);
    uint32_t want = 0;
    if (ui) {
        if (wiActive && (active || busyPm >= 200u)) {
            want = levels.wi;
        } else if (active) {
            want = levels.ui;
        } else {
            want = levels.idleKnee;
        }
    } else if (initiated) {
        want = active ? levels.initiated : levels.idleKnee;
    } else { // PERFCONTROL_CLASS_NONUI
        if (!active) return;
        want = levels.initiated;
    }

    if (sampledMode != TbPower::Saver && !(cycle & 1u) && want == levels.idleKnee &&
        (cls == PERFCONTROL_CLASS_UI || cls == PERFCONTROL_CLASS_USER_INITIATED)) {
        // Absolute time can stand still over sleep. A pre-sleep arm must
        // not spend the first cold foreground opportunity on resume.
        if (run.cycle != cycle) run.lastEarlyArm = 0;
        run.threadId = oncore->thread_id;
        run.cycle = cycle;
        run.mode = sampledMode;
        run.cls = cls;
        run.started = timestamp;
    }
    // Keep the quantum revisit armed. Never raise idle, background or UI
    // work, other domains, or an already active dispatch through this path.
    if (d == 3u && initiated && foreground && !active &&
        (tb710fu_latency_policy() & TbPower::A720Dispatch))
        want = gA720DispatchLevel;
    // D1 shares APC1 with X4. Protect only a live vote above the idle knee
    // when a downshift samples the interval just before dispatch.
    if (pCoreFg && (d >= 2u || want > levels.idleKnee) && !(cycle & 1u) && want)
        __atomic_store_n(&run.running, foregroundKey(cycle, sampledMode) | want, __ATOMIC_RELEASE);
    (void)perfctlRaise(d, want, sampledMode, cycle,
                       pCoreFg ? PerfVote::Foreground : PerfVote::Normal);

    // A cold P-core dispatch may finish before the 10 ms quantum.
    // Revisit at most once, only while it is running.
    if (!run.started || !pCoreFg || !timeout_ticks || !want || active ||
        wiActive || !gEarlyRunAbs || !gEarlyCooldownAbs ||
        (run.lastEarlyArm && (timestamp < run.lastEarlyArm ||
         timestamp - run.lastEarlyArm < gEarlyCooldownAbs)) ||
        __atomic_load_n(&gFramingCached, __ATOMIC_RELAXED)) return;
    const unsigned target = foregroundActiveLevel(d, sampledMode, cls);
    const unsigned physical = __atomic_load_n(&gCurLevelIdx[d], __ATOMIC_RELAXED);
    if (target <= want || target <= physical ||
        __atomic_load_n(&gPerfCapLevel[d], __ATOMIC_RELAXED) <= physical ||
        sampledMode != static_cast<uint32_t>(tb710fu_power_mode()) ||
        tb710fu_displays_off() || !thermalWindowReady(sampledMode, cycle, timestamp)) return;
    // Publish expiry identity for D1 without row bits so its floor stays zero.
    if (d == 1u)
        __atomic_store_n(&run.running, foregroundKey(cycle, sampledMode), __ATOMIC_RELEASE);
    run.lastEarlyArm = timestamp;
    run.earlyPending = true;
    *timeout_ticks = gEarlyRunAbs;
}

// Revisit an idle-knee dispatch once if it runs through a whole quantum.
// Do not renew a running timer or wait for a domain writer here.
void perfctlStateUpdate(perfcontrol_event event, uint32_t cpu_id, uint64_t timestamp,
                        uint32_t, struct perfcontrol_thread_data *thread,
                        uint64_t *timeout_ticks) {
    if (cpu_id >= kCpus) return;
    auto &run = gPerfCswCount[cpu_id];
    // XNU can change the running thread's class without switching it out.
    // A later promotion must not reuse an interrupted run or its floor.
    if (event == PERFCONTROL_ATTR_UPDATE && thread) {
        const bool lostFloor = !run.started && thread->perfctl_class != PERFCONTROL_CLASS_UI &&
                               thread->perfctl_class != PERFCONTROL_CLASS_USER_INITIATED;
        const bool changed = run.started && run.threadId && run.threadId == thread->thread_id &&
                             run.cls != thread->perfctl_class;
        if (changed) run.started = 0;
        if ((lostFloor || changed) && __atomic_load_n(&run.running, __ATOMIC_RELAXED) > 1u)
            __atomic_store_n(&run.running, 1u, __ATOMIC_RELEASE);
    }
    if (!run.earlyPending && event != QUANTUM_EXPIRY) return;
    const bool match = thread && run.started && timestamp >= run.started && run.threadId &&
                       run.threadId == thread->thread_id && run.cls == thread->perfctl_class;
    const bool sustained = match && event == QUANTUM_EXPIRY && timestamp - run.started >= gSustainedRunAbs;
    if (run.earlyPending && (!match || sustained)) {
        run.earlyPending = false;
        if (timeout_ticks) *timeout_ticks = UINT64_MAX;
    }
    if (!sustained) return;
    run.started = 0;
    const unsigned d = gCpuDomain[cpu_id];
    if (d >= kDomains || !__atomic_load_n(&gPerfDomainReady[d], __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gScreenOffCached, __ATOMIC_RELAXED)) return;
    const unsigned want = foregroundActiveLevel(d, run.mode, run.cls);
    if (perfctlRaise(d, want, run.mode, run.cycle, PerfVote::Quantum, timestamp))
        __atomic_fetch_add(&run.quantumRises, 1ull, __ATOMIC_RELAXED);
}

// XNU starts with EndOfAllTime. Never rearm on expiry or use a stale
// QoS after an in-place priority change. Keep run.started for the normal
// quantum callback and for a possible short, preempted continuation.
void perfctlRunningTimerExpire(uint64_t now, uint32_t, uint32_t cpu_id, uint64_t *timeout_ticks) {
    if (timeout_ticks) *timeout_ticks = UINT64_MAX;
    if (cpu_id >= kCpus) return;
    auto &run = gPerfCswCount[cpu_id];
    if (!run.earlyPending) return;
    run.earlyPending = false;
    if (!run.started || now < run.started || now - run.started < gEarlyRunAbs ||
        run.cycle != sleepCycle() || !sameRunningThread(run.threadId, run.cls)) return;
    const uint64_t running = __atomic_load_n(&run.running, __ATOMIC_ACQUIRE);
    if ((running & ~0xffull) != foregroundKey(run.cycle, run.mode)) return;
    const unsigned d = gCpuDomain[cpu_id];
    if (d == 0u || d >= kDomains || !__atomic_load_n(&gPerfDomainReady[d], __ATOMIC_ACQUIRE)) return;
    // In Performance mode the filtered ceiling is available early. Balanced
    // still needs a full quantum to go above the normal foreground row.
    const unsigned want = run.mode == TbPower::Performance
        ? gLevels[d].count - 1u : foregroundActiveLevel(d, run.mode, run.cls);
    (void)perfctlRaise(d, want, run.mode, run.cycle, PerfVote::Early, now);
}

void registerPerfControl() {
    // Two 48 ms TSENS periods plus one 32 ms interval. The governor
    // also needs this age limit when callbacks are disabled.
    nanoseconds_to_absolutetime(128000000ull, &gGpuPeerMaxAgeAbs);
    PE_parse_boot_argn("tb710fu-perfctl", &gPerfCtlEnabled, sizeof(gPerfCtlEnabled));
    if (!gPerfCtlEnabled) return;
    IOLockLock(gLock);
    for (unsigned d = 0; d < kDomains; ++d) gPerfVoteLock[d] = IOSimpleLockAlloc();
    IOLockUnlock(gLock);
    nanoseconds_to_absolutetime(33000000ull, &gWiMaxHoldAbs);
    nanoseconds_to_absolutetime(8000000ull, &gSustainedRunAbs);
    nanoseconds_to_absolutetime(4000000ull, &gEarlyRunAbs);
    nanoseconds_to_absolutetime(48000000ull, &gEarlyCooldownAbs);
    nanoseconds_to_absolutetime(TbPower::SubmitStartup::durationNs, &gSubmitDurationAbs);
    nanoseconds_to_absolutetime(TbPower::QuantumPeakWindow::maxAgeNs, &gQuantumPeakMaxAgeAbs);
    nanoseconds_to_absolutetime(2000000ull, &gQueueWaitMinAbs);
    nanoseconds_to_absolutetime(1000000000ull, &gQueueWaitMaxAbs);
    static struct sched_perfcontrol_callbacks cbs = {};
    cbs.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_10;
    cbs.work_interval_notify = perfctlWorkIntervalNotify;
    cbs.csw = perfctlCsw;
    cbs.state_update = perfctlStateUpdate;
    cbs.work_interval_ctl = perfctlWorkIntervalCtl;
    cbs.running_timer_expire = perfctlRunningTimerExpire;
    sched_perfcontrol_register_callbacks(&cbs, sizeof(PerfThreadState));
    __atomic_store_n(&gPerfCtlRegistered, 1u, __ATOMIC_RELEASE);
}

void setL3Level(unsigned at) {
    if (!gL3.va || at >= gL3Levels.count) return;
    if (gL3.voted == static_cast<int>(at)) return;
    // Sorting and filtering can move even the lowest level off row zero.
    wr32(gL3.va, kRegL3Vote, gL3Levels.index[at]);
    gL3.voted = static_cast<int>(at);
    gL3.votedKHz = gL3Levels.khz[at];
}

void initEnabledWindows(bool applyStaticVote) {
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gDomain[d];
        if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
        if (!w.usableRows) {
            w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
            w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
            buildLevels(w, gLevels[d], filterTurboForDomain(d));
        }
        if (applyStaticVote && w.voted < 0 && gLevels[d].count) {
            setDomainLevel(d, gLevels[d].count - 1);
        }
    }
    if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
        if (!gL3.usableRows) {
            buildLevels(gL3, gL3Levels, false);
        }
        if (applyStaticVote && gL3.voted < 0 && gL3Levels.count) {
            setL3Level(gL3Levels.count - 1);
        }
    }
}

static inline uint32_t computeCpuThermalTaperPm(int cpuTemp, int warmTemp, int hotTemp) {
    // Smooth linear thermal taper matching GPU DCVS style: ramp from 0% at
    // (warmTemp - 4.0C) to 100% at hotTemp so CPU frequency steps down across
    // EPSS OPP levels instead of hitting a sudden two-step cliff.
    const int taperStart = warmTemp - 40;
    const int taperEnd = (hotTemp > taperStart + 10) ? hotTemp : (taperStart + 10);
    if (cpuTemp <= taperStart) return 0u;
    if (cpuTemp >= taperEnd) return 1000u;
    return static_cast<uint32_t>((cpuTemp - taperStart) * 1000 / (taperEnd - taperStart));
}

// Snapshot the existing governor. No register reads, I/O under the
// governor lock, extra timers or changes to the power/thermal policy.
struct sysctl_oid gPerfStatusOid;
uint64_t gGovSampleTime;
int gGovInputDeciC;
uint32_t gGovTaperPm;

int perfStatusControl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    uint64_t maxAge = 0;
    nanoseconds_to_absolutetime(2500000000ull, &maxAge);
    unsigned votes[kDomains] = {}, busy[kDomains] = {};
    if (!gLock || !IOLockTryLock(gLock)) return EAGAIN;
    const uint64_t sample = gGovSampleTime;
    const unsigned l3 = gL3.votedKHz / 1000u;
    const int inputDeciC = gGovInputDeciC;
    const unsigned taper = gGovTaperPm;
    for (unsigned i = 0; i < kDomains; ++i) {
        votes[i] = __atomic_load_n(&gDomain[i].votedKHz, __ATOMIC_RELAXED) / 1000u;
        busy[i] = gCurBusyPm[i] / 10u;
    }
    IOLockUnlock(gLock);

    const uint64_t now = mach_absolute_time();
    if (!sample || now < sample || now - sample > maxAge) return EAGAIN;
    uint64_t ageNs = 0;
    absolutetime_to_nanoseconds(now - sample, &ageNs);
    unsigned gpuMHz = 0, gpuPct = 0, gpuDeciC = 0;
    const bool gpu = tb710fu_dcvs_sample()->read(now, maxAge, gpuMHz, gpuPct, gpuDeciC);
    char text[384];
    const int len = snprintf(text, sizeof text,
        "v=1 mode=%d age_ms=%u d0=%u d1=%u d2=%u d3=%u b0=%u b1=%u b2=%u b3=%u "
        "l3=%u governor_dc=%d taper_pm=%u gpu_valid=%u gpu_mhz=%u gpu_pct=%u gpu_dc=%u",
        tb710fu_power_mode(), static_cast<unsigned>(ageNs / 1000000ull),
        votes[0], votes[1], votes[2], votes[3], busy[0], busy[1], busy[2], busy[3],
        l3, inputDeciC, taper, gpu ? 1u : 0u, gpuMHz, gpuPct, gpuDeciC);
    if (len < 0 || static_cast<size_t>(len) >= sizeof text) return EOVERFLOW;
    return SYSCTL_OUT(req, text, static_cast<size_t>(len) + 1u);
}

// Read cached counters only. A wait can be interrupted immediately, so
// these independent samples describe policy choices, not elapsed time.
uint32_t gDarkLongWaits = 0, gDarkShortWaits = 0;
struct sysctl_oid gIdleStatusOid;
int idleStatusControl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!tb710fu_wifi_idle_counts || !tb710fu_ssc_dark_waits) return ENOTSUP;
    uint32_t burst, quiet, wifiDark;
    tb710fu_wifi_idle_counts(&burst, &quiet, &wifiDark);
    uint64_t switches = 0;
    for (const auto &cpu : gPerfCswCount)
        switches += __atomic_load_n(&cpu.value, __ATOMIC_RELAXED);
    char text[384];
    const int n = snprintf(text, sizeof text,
        "v=2 csw=%llu fast_up0=%u fast_up1=%u fast_up2=%u fast_up3=%u "
        "cpu_dark_long=%u cpu_dark_short=%u gpu_dark=%u burst_waits=%u "
        "quiet_waits=%u wifi_dark=%u ssc_dark=%u cdc_dark_waits=%lld",
        static_cast<unsigned long long>(switches),
        __atomic_load_n(&gPerfFastUps[0], __ATOMIC_RELAXED),
        __atomic_load_n(&gPerfFastUps[1], __ATOMIC_RELAXED),
        __atomic_load_n(&gPerfFastUps[2], __ATOMIC_RELAXED),
        __atomic_load_n(&gPerfFastUps[3], __ATOMIC_RELAXED),
        __atomic_load_n(&gDarkLongWaits, __ATOMIC_RELAXED),
        __atomic_load_n(&gDarkShortWaits, __ATOMIC_RELAXED),
        tb710fu_a750_dark_waits(), burst, quiet, wifiDark, tb710fu_ssc_dark_waits(),
        tb710fu_cdc_dark_waits ? static_cast<long long>(tb710fu_cdc_dark_waits()) : -1LL);
    if (n < 0 || static_cast<size_t>(n) >= sizeof text) return EOVERFLOW;
    return SYSCTL_OUT(req, text, static_cast<size_t>(n) + 1u);
}

void registerPerfStatus() {
    auto &oid = gPerfStatusOid;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_perf_status";
    oid.oid_handler = perfStatusControl;
    oid.oid_fmt = "A";
    oid.oid_descr = "SM8650 cached EPSS and GPU votes (MHz), busy (%) and governor input (deci-C)";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
    auto &idle = gIdleStatusOid;
    idle.oid_parent = &sysctl__kern_children;
    idle.oid_number = OID_AUTO;
    idle.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    idle.oid_name = "tb710fu_idle_stats";
    idle.oid_handler = idleStatusControl;
    idle.oid_fmt = "A";
    idle.oid_descr = "TB710FU cumulative scheduler, GPU, network and sensor policy counters";
    idle.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&idle);
}

void governorThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb710fu-cpufreq");
    unsigned peerEnabled = 1;
    PE_parse_boot_argn("tb710fu-cpufreq-peer", &peerEnabled, sizeof(peerEnabled));
    uint64_t gpuQuietMaxAge = 0;
    nanoseconds_to_absolutetime(32000000ull, &gpuQuietMaxAge);
    registerPowerMode();
    registerPerfStatus();
    registerSleepCpuReport();
    registerPerfControl();
    bool advertised = false;
    uint64_t lastIdle[kCpus] = {};
    uint64_t lastT = mach_absolute_time();
    for (unsigned c = 0; c < kCpus; ++c) {
        lastIdle[c] = tb710fu_cpu_idle_mach(static_cast<int>(c));
    }
    unsigned cur[kDomains] = {};
    unsigned down[kDomains] = {};
    TbPower::CpuDomainActivity activity[kDomains] = {};
    bool ready[kDomains] = {};
    unsigned deferred = 0;
    for (unsigned d = 0; d < kDomains; ++d)
        if (__atomic_load_n(&gDomain[d].voted, __ATOMIC_RELAXED) < 0) deferred |= 1u << d;
    bool l3Ready = false;
    unsigned curL3 = 0;
    unsigned downL3 = 0;

    uint64_t frameAbs = 0, frameEnd = 0, interactionAbs = 0, highFpsEnd = 0;
    int mode = -1;
    TbPower::SubmitWindow submitWindow = {};
    TbPower::FrameStartup startup = {};
    TbPower::SubmitStartup submitStartup = {};
    uint32_t submitCycle = sleepCycle();
    nanoseconds_to_absolutetime(static_cast<uint64_t>(gFrameMs) * 1000000ull, &frameAbs);
    const auto *gpuSample = tb710fu_dcvs_sample();
    const auto &submissions = gpuSample->submissions;
    uint64_t litCursor = submissions.snapshot();

    uint64_t winNs = 0;
    uint64_t mhzNs[kDomains] = {};
    uint64_t busyNs[kDomains] = {};
    uint32_t changes[kDomains] = {};
    bool fastPoll = false;
    unsigned ddrInitAttempts = 0;
    uint64_t ddrDelayNs = 0;
    TbPower::DdrVoteWindow ddrWindow = {};
    TbPower::SustainedLoad load = {};
    unsigned deepIdleTicks = 0; // consecutive windows below kDeepIdleBusyPm
    bool deepIdle = false;
    bool sustained = false;
    uint64_t bwmonElapsedNs = 0;
    uint32_t llccBwMbps = 0;
    uint32_t ddrBwMbps = 0;
    CpuTsensHistory tsensHistory = {};

    for (;;) {
        if (!advertised) {
            if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
                constexpr unsigned sources = kIOPMSupportedOnAC | kIOPMSupportedOnBatt;
                root->publishFeature("LowPowerMode", sources, nullptr);
                root->publishFeature("HighPowerMode", sources, nullptr);
                advertised = true;
            }
        }
        // Sample inside a 144 Hz frame during interaction. When the panel is dark,
        // step down to 250 ms (or 1000 ms in deep idle) so noisy background daemons
        // cannot keep the governor waking at 60-125 Hz.
        const bool darkPanel = tb710fu_displays_off();
        const auto &policy = TbPower::policies[tb710fu_power_mode()];
        const unsigned waitMs = darkPanel
                                    ? (deepIdle ? 1000u : 250u)
                                    : (fastPoll ? 6u : policy.idleCpuMs);
        if (darkPanel)
            __atomic_fetch_add(deepIdle ? &gDarkLongWaits : &gDarkShortWaits, 1u, __ATOMIC_RELAXED);
        tb710fu_governor_wait(waitMs, lastT);
        const uint64_t t = mach_absolute_time();
        const uint32_t cycle = sleepCycle();
        const bool screenOff = tb710fu_displays_off();
        __atomic_store_n(&gScreenOffCached, screenOff ? 1u : 0u, __ATOMIC_RELAXED);
        const uint64_t dt = t - lastT;
        lastT = t;
        // Even a same-tick resume must republish the caps removed for sleep.
        const bool woke = cycle != submitCycle;
        if ((cycle & 1u) || (!dt && !woke)) continue;

        // The pre-wait mode only chose a timeout. Sample the live mode
        // after the timestamp so a later change also interrupts the next wait.
        const int requested = tb710fu_power_mode();
        const auto &framePolicy = TbPower::policies[requested];
        if (mode != requested) {
            mode = requested;
            nanoseconds_to_absolutetime(framePolicy.interactionMs * 1000000ull, &interactionAbs);
            highFpsEnd = frameEnd = 0;
            submitWindow.reset();
            __atomic_store_n(&gPerfModeCached, static_cast<uint32_t>(mode), __ATOMIC_RELEASE);
        }

        // Time and idle counters spanning a suspend are not a load sample.
        // Rebase once, but still process fresh post-park submissions and caps.
        uint64_t ns = 0;
        if (woke) {
            frameEnd = 0;
            highFpsEnd = 0;
            submitWindow.reset();
            startup = {};
            load = {};
            fastPoll = false;
            litCursor = __atomic_load_n(&gSleepLitCursor, __ATOMIC_ACQUIRE);
        } else {
            absolutetime_to_nanoseconds(dt, &ns);
        }

        // A dark burst can finish between two polls, including the wake poll.
        // Only jobs accepted with the panel lit can request display floors.
        bool resetFrames;
        const uint32_t delta = submissions.consume(litCursor, resetFrames);
        if (screenOff || resetFrames) {
            highFpsEnd = frameEnd = 0;
            submitWindow.reset();
        }
        if (frameAbs && !screenOff) {
            if (delta != 0u) {
                const uint64_t hold = mode == TbPower::Saver && frameAbs > interactionAbs
                                          ? interactionAbs : frameAbs;
                frameEnd = t + hold;
            }
            if (submitWindow.update(ns, delta)) {
                // Two quick submissions or four within 250 ms (continuous UI drag,
                // mouse/trackpad movement, scrolling, video, or 3D): hold SM8650 low-voltage
                // efficiency-knee CPU + L3 + DDR floors so WindowServer never stalls at ~600 MHz.
                highFpsEnd = t + interactionAbs;
            }
        }
        const uint64_t lastTouch = tb710fu_touch_last_mach();
        const uint64_t touchCutoff = __atomic_load_n(&gSleepTouchCutoff, __ATOMIC_ACQUIRE);
        // Input invalidates old hints before CPU park. The first new edge
        // may have the same absolute timestamp as the cutoff.
        const bool touchBoost = !screenOff && lastTouch && lastTouch >= touchCutoff && t >= lastTouch &&
                                t - lastTouch < interactionAbs;
        const bool interacting = touchBoost || (mode == TbPower::Performance && t < highFpsEnd);
        const bool warming = startup.update(mode, !screenOff, touchBoost, ns);
        const uint64_t wiEndNow = __atomic_load_n(&gWiActiveEnd, __ATOMIC_ACQUIRE);
        const bool wiFraming = !screenOff && (wiEndNow != 0u && t < wiEndNow);
        const bool highFps = interacting || (warming && touchBoost);
        uint64_t busy[kDomains] = {};
        for (unsigned c = 0; c < kCpus; ++c) {
            const uint64_t idle = tb710fu_cpu_idle_mach(static_cast<int>(c));
            const uint64_t di = idle - lastIdle[c];
            lastIdle[c] = idle;
            if (woke || di >= dt) continue;
            const uint64_t b = (dt - di) * 1000 / dt;
            const unsigned d = gCpuDomain[c];
            if (b > busy[d]) busy[d] = b;
        }

        const bool allCpuIdle = busy[0] < TbPower::cpuIdlePm && busy[1] < TbPower::cpuIdlePm &&
                                busy[2] < TbPower::cpuIdlePm && busy[3] < TbPower::cpuIdlePm;
        // Release the 250 ms sparse-frame tail once an isolated lit submit has
        // stayed quiet for 80 ms and GPU DCVS confirms a fresh drained queue.
        if (gFrameMs == 250u && frameAbs && t < frameEnd && !screenOff && !woke &&
            !resetFrames && mode != TbPower::Saver && delta == 0u &&
            submitWindow.count == 1u && submitWindow.ageNs[0] >= TbPower::sparseQuietNs &&
            !wiFraming && !touchBoost && !highFps && t >= highFpsEnd &&
            allCpuIdle && gpuSample->quiet(t, gpuQuietMaxAge, litCursor)) {
            frameEnd = 0;
        }
        const bool framing = (t < frameEnd) || (t < highFpsEnd) || highFps || wiFraming;

        const bool hotMemory = load.update(busy);
        uint64_t maxPBusy = 0;
        const bool gpuThermalReady = !screenOff &&
                                     (mode == TbPower::Balanced || mode == TbPower::Performance) &&
                                     tb710fu_a750_cpu_peer_ready(t, gGpuPeerMaxAgeAbs);
        const bool peerReady = peerEnabled && load.peerReady() && !highFps && gpuThermalReady;
        bool cpuTsensBoth = false;
        int heldCpuTemp = 0;
        const int cpuTemp = readCpuTsensDeciC(&cpuTsensBoth, &tsensHistory, &heldCpuTemp);
        const int taperTemp = heldCpuTemp > cpuTemp ? heldCpuTemp : cpuTemp;
        const int gpuTemp = tb710fu_a750_temp_deci_c();
        const auto &thermalPol = TbPower::thermalPolicy(mode);
        // Mode- and workload-aware SM8650 smooth linear thermal envelope:
        // Pure CPU loads (e.g. Geekbench 7, gpuTemp < 74 C) keep the full 90..94 C
        // envelope; sustained 3D gaming (gpuTemp >= 74 C heating the shared die)
        // engages an anti-LMh efficiency knee (85..93 C) trimming shared-APC1 d1
        // first and holding X4 at 2688 MHz so Qualcomm's 95 C 1939 MHz LMh cliff
        // never fires.
        const bool hotGaming = (mode == TbPower::Performance) && (gpuTemp >= kGpuGamingDeciC);
        const int effWarmTemp = hotGaming ? 890 : thermalPol.cpuWarmTemp;
        const int effHotTemp = hotGaming ? 930 : thermalPol.cpuHotTemp;
        static constexpr uint32_t kHotCapCpuKHz[kDomains] = {
            1689600u, 2515200u, 2803200u, 2630400u
        };
        static constexpr uint32_t kHotCapGameKHz[kDomains] = {
            1459200u, 2188800u, 2688000u, 2630400u
        };
        const uint32_t *kHotCapKHz = hotGaming ? kHotCapGameKHz : kHotCapCpuKHz;
        const uint32_t thermalTaperPm =
            computeCpuThermalTaperPm(taperTemp, effWarmTemp, effHotTemp);
        const bool quantumPeakReady = gpuThermalReady && cpuTsensBoth &&
                                      cpuTemp > 0 && taperTemp < effWarmTemp - 40 &&
                                      !thermalTaperPm && gpuTemp > 0 && gpuTemp < kGpuGamingDeciC;
        unsigned newlyReady = 0;
        if (!lockAwakeSample(cycle)) continue;
        if (!quantumPeakReady) gQuantumPeak.clear();
        __atomic_store_n(&gTouchActiveCached, touchBoost ? 1u : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gFramingCached, framing ? 1u : 0u, __ATOMIC_RELAXED);
        if (framing) __atomic_fetch_add(&gFrameWindows, 1u, __ATOMIC_RELAXED);
        const bool interactive = !screenOff && !woke && mode != TbPower::Saver && cpuTemp > 0 && !thermalTaperPm;
        const bool allIdle = allCpuIdle && interactive && !framing && !delta;
        const bool allowStart = mode == TbPower::Balanced && !screenOff && !resetFrames &&
                                !woke && cpuTemp > 0 && !thermalTaperPm;
        const unsigned recentJobs = submitStartup.update(t, ns, delta, allowStart);
        submitCycle = cycle;
        __atomic_store_n(&gSubmitStart, recentJobs ? submitStartup.start : 0ull, __ATOMIC_RELEASE);
        for (unsigned d = 0; d < kDomains; ++d) {
            __atomic_store_n(&gCurBusyPm[d], static_cast<uint32_t>(busy[d]), __ATOMIC_RELAXED);
            if (woke) {
                cur[d] = 0;
                down[d] = 0;
                activity[d].quietTicks = TbPower::cpuQuietFastTicks;
                mhzNs[d] = 0;
                busyNs[d] = 0;
                changes[d] = 0;
            }
            Window &w = gDomain[d];
            if (!w.va || (!ready[d] && !(rd32(w.va, kRegEnable) & 1))) continue;
            Levels &l = gLevels[d];
            const bool firstVote = !ready[d];
            if (firstVote) {
                if (!w.usableRows) {
                    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
                    w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
                    buildLevels(w, l, filterTurboForDomain(d));
                }
                if (!l.count) continue;
                cur[d] = l.count - 1;
                ready[d] = true;
                initPerfLevels(d);
                newlyReady |= deferred & (1u << d);
            }
            if (d > 0 && busy[d] > maxPBusy) maxPBusy = busy[d];

            // Attribute the elapsed interval to the vote in effect before this update.
            const uint32_t votedKHz = __atomic_load_n(&w.votedKHz, __ATOMIC_RELAXED);
            mhzNs[d] += static_cast<uint64_t>(votedKHz / 1000u) * ns;
            busyNs[d] += busy[d] * ns;
            unsigned want = l.count - 1;
            const uint64_t topBusy = (mode == TbPower::Performance && highFps) ? 580u : (highFps ? 650u : TbPower::cpuTopPm);
            if (busy[d] < topBusy) {
                const uint64_t utilMul = highFps ? 140u : (mode == TbPower::Performance ? 135u : 125u);
                const uint64_t need = static_cast<uint64_t>(votedKHz) * busy[d] * utilMul / 100000;
                want = 0;
                while (want + 1 < l.count && l.khz[want] < need) ++want;
            }
            // On SM8650Q-AB, d1 (A720-low, cpu3..4) shares the APC1 rail with d2 (Cortex-X4).
            // When d1 is idle (< 4% busy) during 1T-3T workloads, omit interactive floors and
            // drop its EPSS vote promptly so d1 stays power-collapsed and never drags APC1.
            const bool d1Idle = (d == 1u && busy[d] < TbPower::cpuIdlePm);
            if (highFps && !d1Idle) {
                while (want + 1 < l.count && l.khz[want] < framePolicy.cpuFloorKHz[d]) {
                    ++want;
                }
            } else if (framing && busy[d] >= 60) {
                const unsigned basePct = (mode == TbPower::Performance) ? gFramePct : (mode == TbPower::Saver ? 15u : 25u);
                const unsigned floorPct = (d > 0 && busy[d] >= 250 && mode == TbPower::Performance)
                                              ? (basePct > 55u ? basePct : 55u)
                                              : basePct;
                while (want + 1 < l.count &&
                       static_cast<uint64_t>(l.khz[want]) * 100 < static_cast<uint64_t>(l.khz[l.count - 1]) * floorPct) {
                    ++want;
                }
            }
            // FrameStartup and active interaction already provide an equal or
            // higher floor. Only consider CPU demand outside those windows.
            const unsigned peerFloor = activity[d].update(
                mode, d, busy[d], peerReady,
                !screenOff, thermalTaperPm > 0u || cpuTemp <= 0);
            IdleSample idle = IdleSample::Busy;
            if (!want && d >= 2u && busy[d] < TbPower::cpuIdlePm)
                idle = allIdle ? IdleSample::System : IdleSample::Domain;
            if (activity[d].holdFloor(d, busy[d], screenOff, fastPoll)) {
                while (want + 1 < l.count && l.khz[want] * 3 < l.khz[l.count - 1]) ++want;
            }
            static constexpr uint32_t kScreenOffCapKHz[kDomains] = {
                1152000u, 1152000u, 1152000u, 1152000u
            };
            const uint32_t maxKHz = l.khz[l.count - 1];
            uint32_t cap = maxKHz;
            if (thermalTaperPm > 0u && maxKHz > kHotCapKHz[d]) {
                cap = maxKHz - static_cast<uint32_t>(
                                   static_cast<uint64_t>(maxKHz - kHotCapKHz[d]) * thermalTaperPm / 1000u);
            }
            if (mode == TbPower::Saver && cap > TbPower::saverCapKHz[d]) cap = TbPower::saverCapKHz[d];
            if (screenOff && cap > kScreenOffCapKHz[d]) cap = kScreenOffCapKHz[d];
            unsigned capIdx = l.count - 1;
            while (capIdx > 0 && l.khz[capIdx] > cap) --capIdx;
            const bool protectDispatch = interactive && d >= 1u && busy[d] < 350u;
            const unsigned hold = TbPower::cpuDownHold(mode, screenOff, fastPoll, d1Idle);
            if (commitDomainVote(d, want, capIdx, hold, framing && !d1Idle,
                                 d1Idle ? 0u : peerFloor, cur[d], down[d], protectDispatch, idle)) ++changes[d];
            // Publish only after the first capped vote, never an uncapped
            // maximum while bringing up a late domain.
            if (firstVote && gPerfVoteLock[d])
                __atomic_store_n(&gPerfDomainReady[d], 1u, __ATOMIC_RELEASE);
        }
        if (quantumPeakReady)
            gQuantumPeak.publish(t, cycle, static_cast<uint32_t>(mode));
        // A BWMON peak can also span sleep. Clear it after restoring CPU caps,
        // still under the lock that excludes power transitions.
        winNs += ns;
        bwmonElapsedNs += ns;
        if (woke) {
            winNs = bwmonElapsedNs = 0;
            llccBwMbps = ddrBwMbps = 0;
            resetBwmon(gBwmonLlcc, kBwmonLlccRegs);
            resetBwmon(gBwmonDdr, kBwmonDdrRegs);
        } else if (bwmonElapsedNs >= 5000000ull) {
            bwmonElapsedNs = 0;
            if (gBwmonLlcc.ready) llccBwMbps = sampleBwmon(gBwmonLlcc, kBwmonLlccRegs);
            if (gBwmonDdr.ready) ddrBwMbps = sampleBwmon(gBwmonDdr, kBwmonDdrRegs);
        }
        // Keep the two-sample cross-domain L3/DDR trigger independent of
        // the longer same-domain CPU peer history.
        uint64_t sumBusy = 0;
        for (unsigned d = 0; d < kDomains; ++d) sumBusy += busy[d];
        const uint32_t avgBusy = static_cast<uint32_t>(sumBusy / kDomains);
        sustained = avgBusy >= kSustainedAvgPm || (hotMemory && mode != TbPower::Saver);

        // maxPBusy deliberately excludes d0 (it only aggregates the performance
        // domains, see the `d > 0` guard on its update), so a quiet big cluster
        // with a busy little cluster - exactly what a touch or a UI thread looks
        // like - must not count as deep idle.
        const bool allDomainsQuiet = !highFps && !framing && maxPBusy < kDeepIdleBusyPm && busy[0] < kDeepIdleBusyPm;
        if (woke) {
            deepIdleTicks = 0;
        } else if (allDomainsQuiet) {
            if (deepIdleTicks < kDeepIdleTicks) ++deepIdleTicks;
        } else {
            deepIdleTicks = 0;
        }
        deepIdle = deepIdleTicks >= kDeepIdleTicks;

        fastPoll = !screenOff && (woke || highFps || maxPBusy >= 350 || (mode == TbPower::Performance && framing));

        if (gL3.va && (l3Ready || (rd32(gL3.va, kRegEnable) & 1))) {
            if (!l3Ready) {
                if (!gL3.usableRows) buildLevels(gL3, gL3Levels, false);
                if (gL3Levels.count) {
                    curL3 = gL3Levels.count - 1;
                    setL3Level(curL3);
                    l3Ready = true;
                }
            }
            if (l3Ready && gL3Levels.count) {
                if (woke) {
                    curL3 = (gL3.voted >= 0 && static_cast<unsigned>(gL3.voted) < gL3Levels.count)
                                ? static_cast<unsigned>(gL3.voted) : 0u;
                    downL3 = 0;
                }
                unsigned wantL3 = gL3Levels.count - 1;
                // Static-desktop fix: a lone core spiking to 100 % used to jump
                // straight to the top L3 slot (2035 MHz measured on an idle
                // desktop) because the `>= 650` branch below unconditionally
                // selected the highest level. Outside framing, the top slot now
                // requires a genuinely sustained load; a single-core burst tops
                // out at 60 % of the ladder until sustained load is confirmed.
                const unsigned ceilL3 = (gL3Levels.count - 1) * 60u / 100u;
                if (maxPBusy < 650) {
                    wantL3 = static_cast<unsigned>(maxPBusy * (gL3Levels.count - 1) / 650);
                    if (highFps) {
                        while (wantL3 + 1 < gL3Levels.count && gL3Levels.khz[wantL3] < framePolicy.l3FloorKHz) {
                            ++wantL3;
                        }
                    } else if (framing) {
                        const unsigned floorL3 = (gL3Levels.count - 1) * 35u / 100u;
                        if (wantL3 < floorL3) wantL3 = floorL3;
                    }
                    if (!framing && !sustained && wantL3 > ceilL3) wantL3 = ceilL3;
                } else if (!framing && !sustained) {
                    wantL3 = ceilL3;
                }
                // R3: Hardware BWMON CPU->LLCC / LLCC->DDR traffic overrides single-core busy% ceiling.
                const uint32_t l3BwMbps = (llccBwMbps > ddrBwMbps) ? llccBwMbps : ddrBwMbps;
                if (l3BwMbps >= 400u) {
                    unsigned bwL3Pct = 30u;
                    if (l3BwMbps >= 10000u) bwL3Pct = 100u;
                    else if (l3BwMbps >= 6000u) bwL3Pct = 85u;
                    else if (l3BwMbps >= 3000u) bwL3Pct = 70u;
                    else if (l3BwMbps >= 1200u) bwL3Pct = 50u;
                    const unsigned bwL3 = (gL3Levels.count - 1u) * bwL3Pct / 100u;
                    if (bwL3 > wantL3) {
                        wantL3 = bwL3;
                        __atomic_fetch_add(&gBwmonLlcc.boosts, 1u, __ATOMIC_RELAXED);
                    }
                }
                if (screenOff) {
                    const unsigned offL3 = (gL3Levels.count - 1) / 4u;
                    if (wantL3 > offL3) wantL3 = offL3;
                }
                if ((mode != TbPower::Performance || !hotGaming) && thermalTaperPm >= 750u) {
                    const unsigned thermL3 = (gL3Levels.count - 1) * 90u / 100u;
                    if (wantL3 > thermL3) wantL3 = thermL3;
                }
                if (wantL3 > curL3) {
                    curL3 = wantL3;
                    downL3 = 0;
                    setL3Level(curL3);
                } else if (wantL3 < curL3 && (!woke || screenOff)) {
                    // Hold L3 for about 66 ms when framing and 48 ms when quiet.
                    const unsigned holdL3 = screenOff ? 1u : (fastPoll ? 11u : 3u);
                    if (++downL3 >= holdL3) {
                        curL3 = wantL3;
                        downL3 = 0;
                        setL3Level(curL3);
                    }
                } else {
                    downL3 = 0;
                }
            }
        }
        gGovSampleTime = t;
        gGovInputDeciC = cpuTemp; // may be the existing GPU fallback if CPU TSENS is unavailable
        gGovTaperPm = thermalTaperPm;
        if (winNs >= 10000000000ull) {
            gGovWindowNs = winNs;
            for (unsigned d = 0; d < kDomains; ++d) {
                gGovChanges[d] = changes[d];
                gGovMeanMHz[d] = static_cast<uint32_t>(mhzNs[d] / winNs);
                gGovMeanBusy[d] = static_cast<uint32_t>(busyNs[d] / winNs / 10u);
                changes[d] = 0;
                mhzNs[d] = 0;
                busyNs[d] = 0;
            }
            winNs = 0;
        }
        IOLockUnlock(gLock);

        if (newlyReady) {
            deferred &= ~newlyReady;
            IOLog("TB710FU cpufreq: ready_late=%#x pending=%#x vote_mhz=%u/%u/%u/%u\n",
                  newlyReady, deferred, votedMHz(0), votedMHz(1), votedMHz(2), votedMHz(3));
        }

        // CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV RPMh BCM dynamic voting (after WCN rails settle).
        if (gDdrEnable && lockAwakeSample(cycle)) {
            if (!gDdr.ready && ddrInitAttempts < kDdrInitMaxAttempts) {
                ddrDelayNs += ns;
                if (ddrDelayNs >= kDdrInitDelayNs) {
                    ddrDelayNs = 0;
                    const DdrInitStatus status = initCpuDdrVoter();
                    if (status == DdrInitStatus::Retry) ++ddrInitAttempts;
                    else ddrInitAttempts = kDdrInitMaxAttempts;
                }
            }
            if (gDdr.ready) {
                unsigned wantDdr = 0u;
                if (maxPBusy >= 700u || sustained) {
                    wantDdr = (framing || sustained) ? (kDdrLevels - 1u) : kTopCeilDdr;
                } else if (maxPBusy >= 500u) {
                    wantDdr = framing ? 6u : kTopCeilDdr;
                } else if (framing && maxPBusy >= 150u) {
                    wantDdr = (mode == TbPower::Performance) ? kTopCeilDdr : 3u;
                } else if (maxPBusy >= 200u) {
                    wantDdr = 3u + static_cast<unsigned>((maxPBusy - 200u) * (kDdrLevels - 4u) / 300u);
                    if (wantDdr >= kDdrLevels) wantDdr = kDdrLevels - 1u;
                    // Same ceiling outside framing: a single hot core tops out at
                    // kTopCeilDdr instead of the full 16.5 GB/s tier.
                    if (!framing && !sustained && wantDdr > kTopCeilDdr) wantDdr = kTopCeilDdr;
                } else if (highFps || maxPBusy >= 100u || busy[0] >= 500u) {
                    wantDdr = 2u;
                } else if (framing) {
                    wantDdr = 1u;
                }
                if (highFps) {
                    const unsigned floorDdr = (mode == TbPower::Performance && maxPBusy >= 350u) ? 7u :
                                              ((warming || mode == TbPower::Performance) ? 6u :
                                               (maxPBusy >= 120u ? kTopCeilDdr : 4u));
                    if (wantDdr < floorDdr) wantDdr = floorDdr;
                }
                // R3: Hardware BWMON DDR/LLCC traffic drives direct memlat-style DDR floor.
                const uint32_t ddrSrcMbps = (ddrBwMbps > llccBwMbps) ? ddrBwMbps : llccBwMbps;
                if (ddrSrcMbps >= 400u) {
                    const uint64_t needKbps = static_cast<uint64_t>(ddrSrcMbps) * 1350ull; // 1.35x headroom
                    unsigned bwDdr = 0u;
                    while (bwDdr + 1u < kDdrLevels && kCpuDdrKbps[bwDdr] < needKbps) ++bwDdr;
                    if (bwDdr > wantDdr) {
                        wantDdr = bwDdr;
                        __atomic_fetch_add(&gBwmonDdr.boosts, 1u, __ATOMIC_RELAXED);
                    }
                }
                unsigned capDdr = kDdrLevels - 1u;
                if (screenOff) capDdr = 2u;
                else if (mode == TbPower::Saver) capDdr = 6u;
                else if ((mode != TbPower::Performance || !hotGaming) && thermalTaperPm >= 875u)
                    capDdr = 8u;
                const unsigned target = ddrWindow.target(gDdr.curLevel, wantDdr, capDdr,
                                                         mode, cycle, screenOff, fastPoll, ns);
                if (target != gDdr.curLevel && !sendCpuDdrVote(target) && target < gDdr.curLevel)
                    ddrWindow.lowerFailed();
            }
            IOLockUnlock(gLock);
        }
    }
}
}  // namespace

// A750 checks this hint only before arming early for an isolated job.
// The CPU governor rechecks the current interval before releasing its vote.
extern "C" bool tb710fu_cpu_frame_idle(void) {
    if (__atomic_load_n(&gFrameMs, __ATOMIC_ACQUIRE) != 250u) return false;
    for (unsigned d = 0; d < kDomains; ++d)
        if (__atomic_load_n(&gCurBusyPm[d], __ATOMIC_RELAXED) >= TbPower::cpuIdlePm) return false;
    return true;
}

extern "C" int tb710fu_power_mode(void) {
    return __atomic_load_n(&gPowerMode, __ATOMIC_ACQUIRE);
}

extern "C" int tb710fu_latency_policy(void) {
    return __atomic_load_n(&gLatencyPolicy, __ATOMIC_ACQUIRE);
}

// Called by the board-generated ArmCpu idle hook. No locks or clocks here.
extern "C" bool tb710fu_balanced_idle_guard(void) {
    return (tb710fu_latency_policy() & TbPower::BrightIdleStreak) &&
           tb710fu_power_mode() == TbPower::Balanced;
}

extern "C" void tb710fu_cpu_sleep_prepare(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    if (sleepCycle() & 1u) {
        IOLockUnlock(gLock);
        return;
    }
    __atomic_add_fetch(&gSleepCycle, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSubmitStart, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gWiActiveEnd, 0ull, __ATOMIC_RELEASE);
    gQuantumPeak.clear();
    __atomic_store_n(&gFramingCached, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchActiveCached, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gSleepLitCursor, tb710fu_dcvs_sample()->submissions.snapshot(), __ATOMIC_RELEASE);
    __atomic_store_n(&gSleepTouchCutoff, mach_absolute_time(), __ATOMIC_RELEASE);
    for (unsigned d = 0; d < kDomains; ++d) {
        __atomic_store_n(&gCurBusyPm[d], 0u, __ATOMIC_RELAXED);
        if (!gDomain[d].va || !gLevels[d].count) continue;
        IOSimpleLock *lock = gPerfVoteLock[d];
        IOInterruptState state{};
        if (lock) state = IOSimpleLockLockDisableInterrupt(lock);
        // Drain an in-flight raise, then block further fast votes until
        // the first fresh governor sample has republished a live cap.
        __atomic_store_n(&gPerfCapLevel[d], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gDomain[d].demand, 0u, __ATOMIC_RELAXED);
        gDomain[d].skipPassive = false;
        gDomain[d].tailMode = gDomain[d].quietSamples = gDomain[d].parkedLevel = 0u;
        setDomainLevel(d, 0);
        if (lock) IOSimpleLockUnlockEnableInterrupt(lock, state);
    }
    const int savedL3 = (gL3.va && gL3Levels.count && gL3.voted >= 0) ? gL3.voted : -1;
    if (savedL3 > 0) setL3Level(0);
    const int savedDdr = gDdr.ready ? static_cast<int>(gDdr.curLevel) : -1;
    bool ok = false;
    if (gDdr.ready) ok = sendCpuDdrVote(0u);
    gSleepSavedL3 = savedL3;
    gSleepSavedDdr = savedDdr;
    gSleepDdrRc = ok ? 0 : -1;
    IOLockUnlock(gLock);
    snprintf(gSleepCpuReport, sizeof(gSleepCpuReport),
             "cpu_sleep: prepare ddr=%d->0 ok=%u l3=%d->0", savedDdr, ok ? 1u : 0u, savedL3);
}

extern "C" void tb710fu_cpu_sleep_resume(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    if (!(sleepCycle() & 1u)) {
        IOLockUnlock(gLock);
        return;
    }
    bool ddrOk = false;
    bool l3Ok = false;
    const int savedDdr = gSleepSavedDdr;
    const int savedL3 = gSleepSavedL3;
    if (gDdr.ready && savedDdr >= 0)
        ddrOk = sendCpuDdrVote(static_cast<unsigned>(savedDdr));
    if (gL3.va && gL3Levels.count && savedL3 >= 0) {
        setL3Level(static_cast<unsigned>(savedL3));
        l3Ok = true;
    }
    // A work-interval callback can overlap the first clear in prepare.
    __atomic_store_n(&gWiActiveEnd, 0ull, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gSleepCycle, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    snprintf(gSleepCpuReport, sizeof(gSleepCpuReport),
             "cpu_sleep: resume ddr=%d restore=%u l3=%d restore=%u",
             savedDdr, ddrOk ? 1u : 0u, savedL3, l3Ok ? 1u : 0u);
    // Wake both idle and active waits, including a resample queued by GPU resume.
    tb710fu_governor_policy_changed();
}

// The touch and display workloops only signal the governor threads. Never
// run clock, memory or GPU votes on those latency-sensitive paths.
static void signalGovernor(uint64_t &stamp, uint64_t now) {
    uint64_t old = __atomic_load_n(&stamp, __ATOMIC_RELAXED);
    // Keep the newest edge when two publishers cross before a worker queues.
    while (now > old) {
        if (__atomic_compare_exchange_n(&stamp, &old, now, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            thread_wakeup(event_t(&gInteractionStart));
            if (&stamp == &gPolicyChanged) thread_wakeup(event_t(&gPolicyChanged));
            return;
        }
    }
}

extern "C" void tb710fu_interaction_started(uint64_t now) {
    signalGovernor(gInteractionStart, now);
}

extern "C" void tb710fu_governor_policy_changed(void) {
    signalGovernor(gPolicyChanged, mach_absolute_time());
}

extern "C" void tb710fu_governor_wait(unsigned ms, uint64_t lastSample, const uint32_t *pending,
                                      const uint32_t *idleArmed) {
    // A mode change wakes CPU and GPU even during the 6 ms active tick.
    // Keep ordinary interaction hints limited to the idle channel.
    const bool idle = ms > 6u;
    const event_t event = event_t(idle ? &gInteractionStart : &gPolicyChanged);
    if (assert_wait_timeout(event, THREAD_UNINT, ms, NSEC_PER_MSEC) == THREAD_WAITING) {
        // The first lit submit can disarm the fence watch in the same
        // counter tick as the sample, even before it publishes a timestamp.
        // Recheck the watch after enqueue without replaying consumed hints.
        const uint64_t policy = __atomic_load_n(&gPolicyChanged, __ATOMIC_ACQUIRE);
        if ((pending && __atomic_load_n(pending, __ATOMIC_ACQUIRE)) ||
            (idleArmed && !__atomic_load_n(idleArmed, __ATOMIC_ACQUIRE)) ||
            (policy && policy >= lastSample) ||
            (idle && __atomic_load_n(&gInteractionStart, __ATOMIC_ACQUIRE) > lastSample))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else
            (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

void detectCpuDomains() {
    IORegistryEntry *cpus = IORegistryEntry::fromPath("/cpus", gIODTPlane);
    if (!cpus) return;
    unsigned detected = 0;
    if (OSIterator *it = cpus->getChildIterator(gIODTPlane)) {
        while (IORegistryEntry *node = OSDynamicCast(IORegistryEntry, it->getNextObject())) {
            OSNumber *idNum = OSDynamicCast(OSNumber, node->getProperty("logical-cpu-id"));
            OSData *regData = OSDynamicCast(OSData, node->getProperty("reg"));
            if (!idNum || !regData || regData->getLength() < 4) continue;
            const unsigned cid = static_cast<unsigned>(idNum->unsigned32BitValue());
            if (cid >= kCpus) continue;
            const uint32_t mpidr = le32p(static_cast<const uint8_t *>(regData->getBytesNoCopy()));
            const int dom = TbPower::sm8650DomainForMpidr(mpidr);
            if (dom >= 0) {
                gCpuDomain[cid] = static_cast<unsigned>(dom);
                gCpuMpidr[cid] = mpidr;
                ++detected;
            }
        }
        it->release();
    }
    cpus->release();
    gCpuDomainsDetected = detected;
}

extern "C" void tb710fu_cpufreq_start(void) {
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    detectCpuDomains();

    unsigned mode = 4, capMHz = 0, minMHz = 0, frameMs = 250, framePct = 42;
    PE_parse_boot_argn("tb710fu-cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("tb710fu-cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("tb710fu-cpufreq-min", &minMHz, sizeof(minMHz));
    PE_parse_boot_argn("tb710fu-cpufreq-frame-ms", &frameMs, sizeof(frameMs));
    PE_parse_boot_argn("tb710fu-cpufreq-frame-pct", &framePct, sizeof(framePct));
    PE_parse_boot_argn("tb710fu-cpufreq-turbo", &gTurboOppEnabled, sizeof(gTurboOppEnabled));

    gMode = mode;
    gCapKHz = capMHz * 1000u;
    gFloorKHz = minMHz * 1000u;
    __atomic_store_n(&gFrameMs, frameMs, __ATOMIC_RELEASE);
    gFramePct = framePct > 100 ? 100 : framePct;
    if (!gMode) return;

    gLock = IOLockAlloc();
    if (!gLock) return;
    gStage = 1;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gDomain[d], kDomainBase[d]);
    mapWindow(gL3, kL3Base);
    mapWindow(gCpuTsens0, kCpuTsens0Base);
    mapWindow(gCpuTsens1, kCpuTsens1Base);
    activateLlccCpuss(gLlccCpuss);
    PE_parse_boot_argn("tb710fu-bwmon", &gBwmonEnable, sizeof(gBwmonEnable));
    if (gBwmonEnable) {
        initBwmon(gBwmonLlcc, kBwmonLlccRegs);
        initBwmon(gBwmonDdr, kBwmonDdrRegs);
    }

    IOLockLock(gLock);
    /* Boost all domains out of any 499 MHz boot floor immediately during boot. */
    initEnabledWindows(gMode >= 3);
    gStage = 2;
    IOLog("TB710FU cpufreq: mode=%u d0=%u->%u d1=%u->%u d2=%u->%u d3=%u->%u L3=%u MHz dom=%u,%u,%u,%u,%u,%u(det=%u) (boot requests, 0=unavailable)\n",
          gMode,
          gDomain[0].preKHz / 1000, gDomain[0].votedKHz / 1000,
          gDomain[1].preKHz / 1000, gDomain[1].votedKHz / 1000,
          gDomain[2].preKHz / 1000, gDomain[2].votedKHz / 1000,
          gDomain[3].preKHz / 1000, gDomain[3].votedKHz / 1000,
          gL3.votedKHz / 1000,
          gCpuDomain[0], gCpuDomain[1], gCpuDomain[2],
          gCpuDomain[3], gCpuDomain[4], gCpuDomain[5], gCpuDomainsDetected);
    IOLockUnlock(gLock);

    if (gMode >= 4) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(governorThread, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            gStage = 3;
        }
    }
}

extern "C" void tb710fu_cpufreq_report(void) {
    const int cpuTemp = readCpuTsensDeciC();
    const auto &tpol = TbPower::thermalPolicy(tb710fu_power_mode());
    const uint32_t taperPm = computeCpuThermalTaperPm(cpuTemp, tpol.cpuWarmTemp, tpol.cpuHotTemp);
    const unsigned tcap = (taperPm >= 1000u) ? 2u : ((taperPm > 0u) ? 1u : 0u);
    printf("TB710FU cpufreq: mode=%u stage=%u frame=%ums/%u%% tcap=%u(%u%%) cpuT=%d.%dC d0=%uMHz(%u%%) d1=%uMHz(%u%%) d2=%uMHz(%u%%) d3=%uMHz(%u%%) L3=%uMHz ddr=%u(lvl=%u ok=%u fail=%u) dom=%u,%u,%u,%u,%u,%u peer_rise=%u/%u/%u\n",
           gMode, gStage, gFrameMs, gFramePct, tcap, taperPm / 10u,
           cpuTemp / 10, (cpuTemp >= 0 ? cpuTemp : -cpuTemp) % 10,
           votedMHz(0), __atomic_load_n(&gCurBusyPm[0], __ATOMIC_RELAXED) / 10u,
           votedMHz(1), __atomic_load_n(&gCurBusyPm[1], __ATOMIC_RELAXED) / 10u,
           votedMHz(2), __atomic_load_n(&gCurBusyPm[2], __ATOMIC_RELAXED) / 10u,
           votedMHz(3), __atomic_load_n(&gCurBusyPm[3], __ATOMIC_RELAXED) / 10u,
           gL3.votedKHz / 1000u,
           gDdr.ready ? 1u : 0u, gDdr.curLevel, gDdr.votesOk, gDdr.votesFail,
           gCpuDomain[0], gCpuDomain[1], gCpuDomain[2],
           gCpuDomain[3], gCpuDomain[4], gCpuDomain[5],
           __atomic_load_n(&gPeerRise[1], __ATOMIC_RELAXED),
           __atomic_load_n(&gPeerRise[2], __ATOMIC_RELAXED),
           __atomic_load_n(&gPeerRise[3], __ATOMIC_RELAXED));
    unsigned targetMv[kDomains] = {};
    unsigned hwMHz[kDomains] = {};
    uint32_t dcvsReg[kDomains] = {}, perfReg[kDomains] = {}, limReg[kDomains] = {}, st20Reg[kDomains] = {};
    uint64_t windowNs = 0;
    uint32_t meanMHz[kDomains] = {}, meanBusy[kDomains] = {}, changes[kDomains] = {};
    if (gLock && IOLockTryLock(gLock)) {
        windowNs = gGovWindowNs;
        for (unsigned d = 0; d < kDomains; ++d) {
            meanMHz[d] = gGovMeanMHz[d];
            meanBusy[d] = gGovMeanBusy[d];
            changes[d] = gGovChanges[d];
            const Window &w = gDomain[d];
            if (w.va && (rd32(w.va, kRegEnable) & 1u)) {
                st20Reg[d] = rd32(w.va, kRegDomainState);
                hwMHz[d] = ((st20Reg[d] & 0xffu) * kXoKHz) / 1000u;
                dcvsReg[d] = rd32(w.va, kRegDcvsCtrl);
                perfReg[d] = rd32(w.va, kRegPerfState);
                limReg[d] = rd32(w.va, 0x28u);
                const int row = __atomic_load_n(&w.voted, __ATOMIC_RELAXED);
                if (row >= 0 && static_cast<unsigned>(row) < w.rawRows) {
                    targetMv[d] = rd32(w.va, kRegVoltLut + 4u * static_cast<unsigned>(row)) & 0xfffu;
                }
            }
        }
        IOLockUnlock(gLock);
    }
    printf("TB710FU cpufreq: opp_target_mv d0=%u d1=%u d2=%u d3=%u (0=unavailable)\n",
           targetMv[0], targetMv[1], targetMv[2], targetMv[3]);
    printf("TB710FU cpufreq: hw_mhz=%u/%u/%u/%u max_mhz=%u/%u/%u/%u rows=%u/%u/%u/%u dcvs=%x/%x/%x/%x perf=%x/%x/%x/%x lim=%x/%x/%x/%x st20=%08x/%08x/%08x/%08x turbo=%u\n",
           hwMHz[0], hwMHz[1], hwMHz[2], hwMHz[3],
           gDomain[0].maxKHz / 1000u, gDomain[1].maxKHz / 1000u,
           gDomain[2].maxKHz / 1000u, gDomain[3].maxKHz / 1000u,
           gDomain[0].usableRows, gDomain[1].usableRows,
           gDomain[2].usableRows, gDomain[3].usableRows,
           dcvsReg[0], dcvsReg[1], dcvsReg[2], dcvsReg[3],
           perfReg[0], perfReg[1], perfReg[2], perfReg[3],
           limReg[0], limReg[1], limReg[2], limReg[3],
           st20Reg[0], st20Reg[1], st20Reg[2], st20Reg[3],
           gTurboOppEnabled);
    printf("TB710FU cpufreq: llcc_cpuss stage=%u v=%08x b=%u cfg=%08x ways=%08x before=%08x after=%08x\n",
           gLlccCpuss.stage, gLlccCpuss.version, gLlccCpuss.banks,
           gLlccCpuss.config, gLlccCpuss.ways, gLlccCpuss.before, gLlccCpuss.after);
    uint64_t cswCount = 0, quantumRises = 0;
    for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
        cswCount += __atomic_load_n(&gPerfCswCount[cpu].value, __ATOMIC_RELAXED);
        quantumRises += __atomic_load_n(&gPerfCswCount[cpu].quantumRises, __ATOMIC_RELAXED);
    }
    printf("TB710FU cpufreq: perfctl=%u csw=%llu wi_notify=%llu wi_ctl=%llu fast_up=%u/%u/%u/%u quantum_up=%llu\n",
           __atomic_load_n(&gPerfCtlRegistered, __ATOMIC_RELAXED),
           static_cast<unsigned long long>(cswCount),
           static_cast<unsigned long long>(__atomic_load_n(&gPerfWiNotifyCount, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&gPerfWiCtlCount, __ATOMIC_RELAXED)),
           __atomic_load_n(&gPerfFastUps[0], __ATOMIC_RELAXED),
           __atomic_load_n(&gPerfFastUps[1], __ATOMIC_RELAXED),
           __atomic_load_n(&gPerfFastUps[2], __ATOMIC_RELAXED),
           __atomic_load_n(&gPerfFastUps[3], __ATOMIC_RELAXED),
           static_cast<unsigned long long>(quantumRises));
    printf("TB710FU cpufreq: bwmon en=%u llcc=(st=%u last=%u peak=%u n=%u boost=%u) ddr=(st=%u last=%u peak=%u n=%u boost=%u)\n",
           gBwmonEnable,
           gBwmonLlcc.stage,
           __atomic_load_n(&gBwmonLlcc.lastMbps, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonLlcc.peakMbps, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonLlcc.samples, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonLlcc.boosts, __ATOMIC_RELAXED),
           gBwmonDdr.stage,
           __atomic_load_n(&gBwmonDdr.lastMbps, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonDdr.peakMbps, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonDdr.samples, __ATOMIC_RELAXED),
           __atomic_load_n(&gBwmonDdr.boosts, __ATOMIC_RELAXED));
    if (windowNs) {
        printf("TB710FU cpufreq: window_ms=%llu mean_vote_mhz=%u/%u/%u/%u "
               "mean_peak_core_busy_pct=%u/%u/%u/%u vote_changes=%u/%u/%u/%u\n",
               static_cast<unsigned long long>(windowNs / 1000000u),
               meanMHz[0], meanMHz[1], meanMHz[2], meanMHz[3],
               meanBusy[0], meanBusy[1], meanBusy[2], meanBusy[3],
               changes[0], changes[1], changes[2], changes[3]);
    }
}
