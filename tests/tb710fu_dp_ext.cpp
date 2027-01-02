/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host behavioral test for TB710FU native external DisplayPort / HDMI pipeline:
 *   - package/Tb710fuDpApi.h
 *   - package/Tb710fuOtg/Tb710fuWcd939x.h
 *   - package/Tb710fuOtg/Tb710fuDpPhy.h
 *   - package/Tb710fuOtg/Tb710fuDpScanout.h
 *   - package/Tb710fuOtg/Tb710fuDp.h
 *   - GopDisplaySupport / GopDisplayStart / Tb710fuExternalDisplay ABI invariants
 *
 * Build with: -std=c++17 -idirafter tests/stubs -Ipackage -Ipackage/Tb710fuOtg
 */

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#define _PEXPERT_PEXPERT_H_
#include "stubs/pexpert/pexpert.h"

#ifndef OSSafeReleaseNULL
#define OSSafeReleaseNULL(inst) do { if (inst) { (inst)->release(); (inst) = nullptr; } } while (0)
#endif

/* ---- Minimal XNU/IOKit/Sysctl host stubs + fake MMIO fabric -------------- */

struct sysctl_oid_list { int dummy; };
struct sysctl_req { void *newptr; void (*onCopy)() = nullptr; };
struct sysctl_oid {
    struct sysctl_oid_list *oid_parent;
    int oid_number;
    int oid_kind;
    void *oid_arg1;
    int oid_arg2;
    const char *oid_name;
    int (*oid_handler)(struct sysctl_oid *, void *, int, struct sysctl_req *);
    const char *oid_fmt;
    const char *oid_descr;
    int oid_version;
};

static struct sysctl_oid_list sysctl__kern_children = {};
enum {
    OID_AUTO = -1,
    CTLTYPE_INT = 2,
    CTLTYPE_STRING = 3,
    CTLFLAG_RD = 0x80000000u,
    CTLFLAG_RW = 0xc0000000u,
    CTLFLAG_ANYBODY = 0x10000000u,
    CTLFLAG_KERN = 0x00400000u,
    CTLFLAG_LOCKED = 0x00800000u,
    CTLFLAG_OID2 = 0x00080000u,
    SYSCTL_OID_VERSION = 1,
};

static void sysctl_register_oid(struct sysctl_oid *) {}
static std::string lastSysctl;
static int sysctl_handle_string(struct sysctl_oid *, void *value, size_t size, struct sysctl_req *) {
    const auto *p = static_cast<const char *>(value);
    assert(std::memchr(p, 0, size));
    lastSysctl.assign(p);
    return 0;
}
static int sysctl_handle_int(struct sysctl_oid *, void *value, int, struct sysctl_req *req) {
    if (req->onCopy) req->onCopy();
    if (req->newptr) std::memcpy(value, req->newptr, sizeof(int));
    return 0;
}
static int IOLockSleep(IOLock *, void *, int) { return 0; }
static void IOLockWakeup(IOLock *, void *, bool) {}

struct FakeRegion {
    uint64_t base;
    std::vector<uint8_t> mem;
};

static std::vector<FakeRegion> gRegions;
static bool gExtVblankEnabled = false;
static unsigned gExtVblankEnableCalls = 0;
static unsigned gUsb3QuiesceCalls = 0;
static uint32_t gPolicyWakeActive = 0;
static uint32_t gPolicyWakeInactive = 0;
static std::vector<std::pair<uint16_t, uint8_t>> gWcdWrites;
static std::map<uint16_t, uint8_t> gWcdRegs;

static uint8_t *findRegion(uint64_t pa, size_t len) {
    for (auto &r : gRegions) {
        if (pa >= r.base && (pa - r.base) + len <= r.mem.size()) {
            return r.mem.data() + (pa - r.base);
        }
    }
    return nullptr;
}

static uint32_t &mmio32(uint64_t pa) {
    uint8_t *p = findRegion(pa, 4);
    assert(p != nullptr && "MMIO address outside registered fake regions");
    return *reinterpret_cast<uint32_t *>(p);
}

/* Model the two *different* video indications and AUX reads. Neither READY
 * nor a scan counter is pre-seeded by initFakeRegions(). */
namespace Wire {
constexpr uint64_t dp = 0x0af54000ull, intf = 0x0ae35000ull;
struct Stimulus {
    bool enabled, noEvent, noReady, fail205, stuckEvent, train, stalledFlush;
    bool loseConfig, freezePattern, failFirstPattern, stuckLinkClock, droppedLive, clockedReset;
    unsigned clockedPulses, badPattern, idleUs, lastState, patterns;
    unsigned frameUs, delayUs, videoUs, pulses, resets, lastCtrl, fifo, reads205;
    // Model latched topology separately from the software-visible shadow registers.
    unsigned holdMask, latchedMerge, latchedRight, dropEventPulse;
    unsigned failedLinks, eqSource, eqSink;
    bool rejectPatternOff, noFec, noLend, lent, floatStatus, lostCaps;
    unsigned drainRetries, supplyOn, supplyOff;
    bool diag;
    unsigned diagReads, post, fault;
} bus;
static void onWrite() {
    if (!bus.enabled) return;
    const bool clocked = (mmio32(0x0af08040) & 0x80000001u) == 1u &&
                         (mmio32(0x0af08048) & 0x80000001u) == 1u;
    auto &ml = mmio32(dp + 0x1000), &state = mmio32(dp + 0x1004);
    if (mmio32(dp + 0x10) & 1u) ++bus.resets;
    if (bus.train && !clocked) {
        // Observe register contents *at* clock removal, not after a later reset.
        if ((ml & 1u) || state || mmio32(dp + 0x10d0) || mmio32(dp + 0x115c)) bus.droppedLive = true;
        bus.clockedReset = false;
    }
    auto &event = mmio32(dp + 0x24);
    if (event & 2u) event = bus.stuckEvent ? 1u : 0u;
    auto &data = mmio32(dp + 0x234), &ctrl = mmio32(dp + 0x238);
    if (ctrl == 0x200 && ctrl != bus.lastCtrl) {
        // Six bytes of lane/alignment status, or one byte of SINK_STATUS.
        if (data == 0x500 || !data) {
            if (!data) ++bus.reads205;
            bus.fifo = data ? 0x77u : (bus.noFec && (ml & (1u << 12)) ? 0u : 1u);
            if (!data && (ml & (1u << 12)) && bus.floatStatus) bus.fifo = 0xff;
            if (!data && state == 0x80 && bus.lostCaps) bus.fifo = 0;
            mmio32(dp + 0x20) = (!data && bus.fail205) ? 0u : 8u;
        }
    }
    if (bus.train) {
        if (ctrl == 0x200 && ctrl != bus.lastCtrl) {
            if (data == 0xf00) bus.fifo = 0x14u; // DPCD max rate HBR2
            if (bus.eqSource && !bus.eqSink) bus.eqSink = (data >> 8) & 0xffu;
            // The last native write in EQ is TRAINING_PATTERN_DISABLE (0).
            // Return AUX_ERROR, not the CR/EQ status from the previous read.
            const bool off = state == bus.eqSource && bus.eqSink && data == 0;
            mmio32(dp + 0x20) = bus.rejectPatternOff && off ? 1u << 27 : 8u;
        }
        if ((ctrl & 0x300) == 0x300) mmio32(dp + 0x20) = 1u << 18; // no I2C EDID
        // Only an edge on STATE_CTRL submits a pattern. During teardown the
        // old value is still readable between MAINLINK_DISABLE and STATE_CTRL=0.
        if (state != bus.lastState && (state == 1 || state == 2 || state == 4 || state == 8)) {
            if (state == 1) bus.eqSource = bus.eqSink = 0u;
            else bus.eqSource = state;
            ++bus.patterns;
            if (!clocked || !(ml & 1u) || !(mmio32(dp + 0x230) & 1u) ||
                !mmio32(dp + 0x1008) || !(mmio32(dp + 0x1044) & 31u)) ++bus.badPattern;
            // A previous SEND_VIDEO can leave 0x8001 visible. The video bit is not TPS1.
            if (!bus.freezePattern && bus.clockedReset && bus.clockedPulses > bus.failedLinks &&
                !(bus.failFirstPattern && bus.clockedPulses == 1))
                mmio32(dp + 0x1040) = state << 3;
        }
    }
    if (bus.diag && ctrl == 0x200 && ctrl != bus.lastCtrl) {
        ++bus.diagReads;
        // The four live register groups have distinct native AUX lengths.
        bus.fifo = data == 0x900 ? 0x22u : data == 0x800 ? 0x14u :
                   data == 0x700 ? (bus.post ? bus.post : 7u) : 1u;
        mmio32(dp + 0x20) = bus.fault ? bus.fault : 8u;
    }
    bus.lastState = state;
    bus.lastCtrl = ctrl;
    if (data == 0x80000001u) data = bus.fifo << 8;
}
static void delay(unsigned us) {
    if (!bus.enabled) return;
    if (bus.train && mmio32(dp + 0x1004) == 0x100u) bus.idleUs += us;
    if (bus.train && us >= 1000u && (mmio32(dp + 0x10) & 1u) &&
        (mmio32(0x0af08040) & 0x80000001u) == 1u && (mmio32(0x0af08048) & 0x80000001u) == 1u &&
        (mmio32(dp + 0x1000) & 1u)) {
        ++bus.clockedPulses;
        bus.clockedReset = true;
        if (bus.loseConfig) {
            mmio32(dp + 0x1000) = mmio32(dp + 0x1008) = mmio32(dp + 0x1044) = 0u;
            mmio32(dp + 0x230) = 0u;
        }
    }
    if (mmio32(intf) & 1u) {
        bus.delayUs += us;
        if (bus.frameUs && bus.delayUs >= bus.frameUs) {
            ++mmio32(intf + 0xac);
            bus.delayUs = 0;
        }
    }
    if (mmio32(dp + 0x1004) != 0x80u) { bus.videoUs = 0; return; }
    if (!bus.videoUs) ++bus.pulses;
    bus.videoUs += us;
    if (!bus.noEvent && bus.pulses != bus.dropEventPulse && bus.videoUs >= 400u) mmio32(dp + 0x24) |= 1u;
    if (!bus.noReady && bus.videoUs >= 3400u) mmio32(dp + 0x1040) |= 1u;
}
} // namespace Wire

static void releaseTestMappings();

static void initFakeRegions() {
    releaseTestMappings();
    gRegions.clear();
    Wire::bus = {};
    gWcdWrites.clear();
    gWcdRegs.clear();
    auto add = [](uint64_t base, size_t sz) {
        gRegions.push_back(FakeRegion{base, std::vector<uint8_t>(sz, 0)});
    };
    add(0x088e8000ULL, 0x3000u);  /* QMP Combo PHY */
    add(0x00139000ULL, 0x1000u);  /* GCC USB */
    add(0x00150000ULL, 0x1000u);  /* GCC PHY */
    add(0x0af00000ULL, 0xa000u);  /* DISP_CC */
    add(0x0ae01000ULL, 0x8f000u); /* DPU 10.0 */
    add(0x0af54000ULL, 0x4000u);  /* DP0 controller */
    add(0x00a8c000ULL, 0x4000u);  /* QUP1 SE3 I2C (WCD939x) */
    add(0x00100000ULL, 0x100000u); /* GCC + TLMM stub space */
    add(0x0f100000ULL, 0x200000u); /* TLMM GPIO */

    mmio32(0x15001cULL) = 1u << 16; // PHY power-good
    /* QMP DP PHY PLL lock + C_READY + PHY_STATUS */
    mmio32(0x088e8000ULL + 0x2000u + 0x1d0u) = 0x83u; /* kComCmnStatus: PLL_LOCK + bits[1:0] */
    mmio32(0x088e8000ULL + 0x2000u + 0x1f8u) = 0x01u; /* kComCReadyStatus */
    mmio32(0x088e8000ULL + 0x2a00u + 0x0e4u) = 0x03u; /* kPhyStatus: C_READY | PHY_READY */
    mmio32(0x088e8000ULL + 0x2a00u + 0x0e0u) = 0x05u; /* kPhyAuxIntStat */

    mmio32(0x0af54000ULL) = 0x10050001u;

    /* DPU 10.0 internal 4-pipe CTL_0 (0x15000) + ABL-tuned VIG0 (0x04000) */
    mmio32(0x0ae01000ULL + 0x15000u + 0x0f4u) = 0x06u; /* INTF_1 | INTF_2 */
    mmio32(0x0ae01000ULL + 0x15000u + 0x0fcu) = 0x03u; /* DMA0 | DMA1 */
    mmio32(0x0ae01000ULL + 0x04000u + 0x030u) = 0x000237ffu;
    mmio32(0x0ae01000ULL + 0x04000u + 0x034u) = 0x03020001u;
    mmio32(0x0ae01000ULL + 0x04000u + 0x038u) = 0x80000000u;
    mmio32(0x0ae01000ULL + 0x04000u + 0x048u) = 0x00000087u;
    mmio32(0x0ae01000ULL + 0x04000u + 0x060u) = 0x11223344u; /* dangerLut */
    mmio32(0x0ae01000ULL + 0x04000u + 0x064u) = 0x55667788u; /* safeLut */
    mmio32(0x0ae01000ULL + 0x04000u + 0x06cu) = 0x00000007u; /* qosCtrl */
    mmio32(0x0ae01000ULL + 0x04000u + 0x074u) = 0xaaaa1111u; /* creqLut0 */
    mmio32(0x0ae01000ULL + 0x04000u + 0x078u) = 0xbbbb2222u; /* creqLut1 */
    mmio32(0x0ae01000ULL + 0x04000u + 0x134u) = 0x00000003u; /* cdpCntl */
    mmio32(0x0ae01000ULL + 0x04000u + 0x330u) = 0x00000001u; /* clkCtrl */
}

struct FakeMemMap : public IOMemoryMap {
    void *va;
    IOByteCount len;
};

struct FakeDevMem : public IODeviceMemory {
    uint64_t pa;
    IOByteCount len;
};

OSObject::~OSObject() {}
void OSObject::free() {}
const OSMetaClass *OSObject::getMetaClass() const { return nullptr; }
void OSObject::retain() const {}
// The host MMIO descriptors and maps have a single owner each.
void OSObject::release() const { delete this; }

void *IOMemoryMap::getVirtualAddress() {
    return static_cast<FakeMemMap *>(this)->va;
}
IOByteCount IOMemoryMap::getLength() {
    return static_cast<FakeMemMap *>(this)->len;
}
IODeviceMemory *IODeviceMemory::withRange(IOPhysicalAddress start, IOByteCount length) {
    auto *d = new FakeDevMem();
    d->pa = start;
    d->len = length;
    return d;
}
IOMemoryMap *IODeviceMemory::map(unsigned int) {
    auto *d = static_cast<FakeDevMem *>(this);
    uint8_t *p = findRegion(d->pa, d->len);
    if (!p) return nullptr;
    auto *m = new FakeMemMap();
    m->va = p;
    m->len = d->len;
    return m;
}

class IOLock { public: int locked = 0; };
IOLock *IOLockAlloc() { return new IOLock(); }
void IOLockFree(IOLock *l) { delete l; }
void IOLockLock(IOLock *l) { if (l) l->locked++; }
void IOLockUnlock(IOLock *l) { if (l) l->locked--; }
bool IOLockTryLock(IOLock *l) {
    if (!l || l->locked) return false;
    IOLockLock(l);
    return true;
}
void IODelay(unsigned int us) {
    Wire::delay(us);
    /* Emulate Qualcomm RCG2 UPDATE (bit 0) self-clearing & CBCR CLK_OFF (bit 31) clearing */
    if (!gRegions.empty()) {
        for (uint32_t off : {0x81bcu, 0x8170u, 0x818cu}) {
            mmio32(0x0af00000ULL + off) &= ~1u;
        }
        for (uint32_t off : {0x8040u, 0x8044u, 0x8048u, 0x8050u, 0x8058u}) {
            if (Wire::bus.stuckLinkClock && off == 0x8048u) continue;
            mmio32(0x0af00000ULL + off) &= ~(1u << 31);
        }
        /* Emulate SM8650 DPU CTL_4 flush auto-clear and CTL_SW_RESET self-clear on live VSync */
        const uint64_t ctl4 = 0x0ae01000ULL + 0x19000u;
        if (!Wire::bus.stalledFlush && mmio32(ctl4 + 0x018u) != 0u &&
            (mmio32(0x0ae01000ULL + 0x34000u + 0x000u) & 1u)) {
            auto &pending = mmio32(ctl4 + 0x018u);
            const auto done = pending & ~Wire::bus.holdMask;
            if ((done & (1u << 23)) && (mmio32(ctl4 + 0x100) & 4u))
                Wire::bus.latchedMerge = mmio32(0x0ae01000ULL + 0x50004);
            if ((done & ((1u << 20) | (1u << 14))) == ((1u << 20) | (1u << 14)))
                Wire::bus.latchedRight = mmio32(0x0ae01000ULL + 0x49000);
            pending &= Wire::bus.holdMask;
        }
        if (mmio32(ctl4 + 0x030u) & 1u) {
            mmio32(ctl4 + 0x030u) = 0u;
        }
    }
}
void IOSleep(unsigned int ms) {
    if (Wire::bus.stalledFlush && Wire::bus.lent && ms >= 50) {
        assert(!mmio32(0xae01000+0x150e8));
        if (++Wire::bus.drainRetries == 17) Wire::bus.stalledFlush = false;
        assert(Wire::bus.drainRetries <= 17);
    }
    IODelay(ms * 1000u);
}
void *IOMalloc(size_t n) { return std::calloc(1, n); }
void IOFree(void *p, size_t) { std::free(p); }
void *IOMallocData(size_t n) { return std::calloc(1, n); }
void IOFreeData(void *p, size_t) { std::free(p); }
uint64_t mach_absolute_time() { return 1000000ULL; }
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { if (r) *r = a; }
thread_t current_thread() { return nullptr; }
kern_return_t kernel_thread_start(thread_continuation_t, void *, thread_t *out) {
    if (out) *out = reinterpret_cast<thread_t>(0x1);
    return KERN_SUCCESS;
}
void thread_terminate(thread_t) {}
void thread_deallocate(thread_t) {}
wait_result_t assert_wait_timeout(event_t, wait_interrupt_t, uint32_t, uint32_t) { return THREAD_AWAKENED; }
kern_return_t clear_wait(thread_t, wait_result_t) { return KERN_SUCCESS; }
wait_result_t thread_block(thread_continuation_t) { return THREAD_AWAKENED; }
kern_return_t thread_wakeup(event_t) { return KERN_SUCCESS; }
bool PE_parse_boot_argn(const char *, void *, int) { return false; }

/* Helpers normally defined by Tb710fuOtg.cpp before including Tb710fuDp.h */
struct MmioRegion {
    IOMemoryMap *map;
    volatile uint32_t *va;
};
static inline void barrier() { __atomic_thread_fence(__ATOMIC_SEQ_CST); Wire::onWrite(); }
static bool mapMmio(MmioRegion &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}
static void unmapMmio(MmioRegion &r) {
    OSSafeReleaseNULL(r.map);
    r.va = nullptr;
}
namespace Usb3Phy {
struct { bool ready; } state = {false};
}

/* Kernel hooks used by Tb710fuDp*.h */
#include "Tb710fuDpApi.h"
static Tb710fuDpIrq top0;
extern "C" bool tb710fu_gop_lend_panel(bool acquire) {
    auto &bus = Wire::bus;
    assert(bus.lent != acquire);
    if (acquire && bus.noLend) return false;
    // Device model: two DSI timing engines, concurrent DP and DSI is invalid here.
    constexpr uint64_t base = 0xae01000;
    assert(!(mmio32(base+0x34000) & 1u));
    assert(mmio32(base+0x150e8)==15);
    for (auto off : {0x35000,0x36000}) {
        assert(mmio32(base+off) == unsigned(acquire));
        mmio32(base+off) = mmio32(base+off+0x26c) = !acquire;
    }
    if (!acquire) mmio32(base+0x15018) = 0;
    bus.lent = acquire;
    return true;
}
extern "C" uint32_t tb710fu_ext_vblank_count() { return top0.blanks; }
extern "C" uint32_t tb710fu_ext_underruns(bool *armed) {
    if (armed) *armed = gExtVblankEnabled;
    return top0.underruns;
}
extern "C" void tb710fu_ext_vblank_enable(bool on) {
    gExtVblankEnabled = on;
    gExtVblankEnableCalls++;
}
extern "C" void tb710fu_otg_usb3_quiesce_for_4lane(void) {
    gUsb3QuiesceCalls++;
}
extern "C" bool tb710fu_cdc_usb3_supply(int) __attribute__((weak));

// Mirror IOBufferMemoryDescriptor's prepare/complete and 4K segment contracts.
// Deliberately non-contiguous: using the first PA for the whole frame must fail.
using IOOptionBits = unsigned;
using addr64_t = uint64_t;
enum { kIODirectionInOut = 3, kIOMemoryMapperNone = 4, kIOReturnSuccess = 0 };
namespace BarsMemory {
static bool badPage, failMap, failUnmap;
static void (*duringAllocation)();
static unsigned pins, maps, unmaps;
static uint32_t *cleaned;
static size_t length;
}
class IOBufferMemoryDescriptor {
    std::vector<uint32_t> words;
    bool pinned = false;
public:
    static IOBufferMemoryDescriptor *withOptions(IOOptionBits options, IOByteCount n, IOByteCount align) {
        assert(options == 7 && !(n % 16384) && align == 16384);
        if (BarsMemory::duringAllocation) BarsMemory::duringAllocation();
        auto *b = new IOBufferMemoryDescriptor;
        b->words.assign(n / 4, 0xcdcdcdcdu);
        return b;
    }
    int prepare() { assert(!pinned); pinned = true; ++BarsMemory::pins; return 0; }
    void complete() { assert(pinned); pinned = false; --BarsMemory::pins; }
    void release() { assert(!pinned); delete this; }
    void *getBytesNoCopy() { assert(pinned); return words.data(); }
    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *len, IOOptionBits option) {
        assert(pinned && option == kIOMemoryMapperNone && offset < 4 * words.size() && !(offset % 4096));
        *len = BarsMemory::badPage && offset == 4096 ? 4095 : 4096;
        return 0x100000000ull + offset * 2;
    }
};
static bool DpCtrlLockHeldForTest();
extern "C" {
volatile uint32_t native_ufs_dpu_state = 0x80000000u;
void clean_dcache64(addr64_t va, unsigned n, int phys) {
    assert(!phys && BarsMemory::pins);
    BarsMemory::cleaned = reinterpret_cast<uint32_t *>(va);
    BarsMemory::length = n;
}
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    using namespace BarsMemory;
    assert(slot == 12 && pins && DpCtrlLockHeldForTest());
    if (count) {
        assert(cleaned && length == 4096u * count);
        for (unsigned i = 0; i < count; ++i) assert(pages[i] == 0x100000000ull + i * 8192);
        ++maps;
        if (failMap) return 0;
    } else {
        assert(!pages);
        if (failUnmap) return 0;
        ++unmaps;
        cleaned = nullptr;
    }
    return 0x10000000u + (slot << 25);
}
}

/* ---- Include the REAL production headers under test ---------------------- */
#include "Tb710fuDp.h"
#include "Tb710fuOtgDetach.h"
#include "Tb710fuPower/QcomUcsi.h"

extern "C" void tb710fu_governor_policy_changed(void) {
    // This synchronous observer must see a committed hardware transition.
    assert(!DpScanout::isStopping());
    if (tb710fu_dp_dpu_is_active()) ++gPolicyWakeActive;
    else ++gPolicyWakeInactive;
}

// Production keeps these mappings for the lifetime of the controller. The
// host replaces the backing register regions between scenarios instead.
static void releaseTestMappings() {
    auto &phy = DpPhy::gPhy;
    unmapMmio(phy.qmp);
    unmapMmio(phy.gccUsb);
    unmapMmio(phy.gccPhy);
    unmapMmio(phy.dispCc);
    unmapMmio(DpScanout::gScanout.dpu);
    unmapMmio(DpCtrl::gDp.dp);
    unmapMmio(Wcd939x::gWcd.i2c);
    phy.mapped = DpScanout::gScanout.mapped = false;
    DpCtrl::gDp.mapped = Wcd939x::gWcd.mapped = false;
}

extern "C" bool tb710fu_cdc_usb3_supply(int on) {
    assert(!Usb3Phy::state.ready && !Wire::bus.lent);
    if (on) ++Wire::bus.supplyOn;
    else ++Wire::bus.supplyOff;
    return true;
}
extern "C" uint32_t tb710fu_qup1_vote_update(uint32_t, uint32_t) { return 0u; }
extern "C" int tb710fu_geni_prepare(Tb710fuGeni *, const Tb710fuGeniIo *, uint8_t, int) { return 0; }
extern "C" int tb710fu_geni_write(Tb710fuGeni *geni, const uint8_t *buf, uint32_t len) {
    if (!geni || !buf || len != 2u || geni->phase != Tb710fuGeniIdle) return Tb710fuGeniErrState;
    const uint16_t fullReg = buf[0] ? static_cast<uint16_t>((gWcdRegs[0] << 8) | buf[0]) : 0;
    gWcdRegs[fullReg] = buf[1];
    gWcdWrites.push_back({fullReg, buf[1]});
    geni->phase = Tb710fuGeniWriteDone;
    return Tb710fuGeniOk;
}
extern "C" int tb710fu_geni_read(Tb710fuGeni *geni, const uint8_t *cmd, uint32_t cmdLen, uint32_t readLen) {
    if (geni && cmd && cmdLen == 1u && readLen) {
        uint8_t curPage = gWcdRegs.count(0x0000u) ? gWcdRegs[0x0000u] : 0u;
        for (uint32_t i = 0; i < readLen && i < 8u; ++i) {
            uint16_t fullReg = static_cast<uint16_t>((static_cast<uint16_t>(curPage) << 8) | (cmd[0] + i));
            geni->rx[i] = gWcdRegs.count(fullReg) ? gWcdRegs[fullReg] : 0u;
        }
        geni->phase = Tb710fuGeniReadDone;
        return Tb710fuGeniOk;
    }
    return Tb710fuGeniErrState;
}
extern "C" int tb710fu_geni_poll(Tb710fuGeni *geni) {
    if (!geni || geni->phase == Tb710fuGeniIdle) return Tb710fuGeniPending;
    assert(geni->phase == Tb710fuGeniWriteDone || geni->phase == Tb710fuGeniReadDone);
    geni->phase = Tb710fuGeniIdle;
    return Tb710fuGeniDone;
}
extern "C" int tb710fu_geni_timeout(Tb710fuGeni *geni) {
    if (geni) geni->phase = Tb710fuGeniIdle;
    return Tb710fuGeniOk;
}

static void makeTestEdid256(uint8_t out[256]) {
    std::memset(out, 0, 256);
    out[1] = out[2] = out[3] = out[4] = out[5] = out[6] = 0xffu;
    /* Manufacturer "HKC": H=8(01000), K=11(01011), C=3(00011) -> 0x2163 */
    out[8] = 0x21u; out[9] = 0x63u;
    out[10] = 0x76u; out[11] = 0x27u;
    out[18] = 1u; out[19] = 4u;
    out[21] = 60u; out[22] = 34u;
    out[126] = 1u;

    auto writeDtd = [](uint8_t *d, uint32_t pclkKhz, uint16_t ha, uint16_t hb,
                       uint16_t hfp, uint16_t hsw, uint16_t va, uint16_t vb,
                       uint16_t vfp, uint16_t vsw, uint8_t flags) {
        uint16_t p10 = static_cast<uint16_t>(pclkKhz / 10u);
        d[0] = p10 & 0xffu; d[1] = p10 >> 8;
        d[2] = ha & 0xffu; d[3] = hb & 0xffu;
        d[4] = static_cast<uint8_t>(((ha >> 4) & 0xf0u) | ((hb >> 8) & 0x0fu));
        d[5] = va & 0xffu; d[6] = vb & 0xffu;
        d[7] = static_cast<uint8_t>(((va >> 4) & 0xf0u) | ((vb >> 8) & 0x0fu));
        d[8] = hfp & 0xffu; d[9] = hsw & 0xffu;
        d[10] = static_cast<uint8_t>(((vfp & 0x0fu) << 4) | (vsw & 0x0fu));
        d[11] = static_cast<uint8_t>(((hfp >> 2) & 0xc0u) | ((hsw >> 4) & 0x30u) |
                                     ((vfp >> 2) & 0x0cu) | ((vsw >> 4) & 0x03u));
        d[17] = flags;
    };
    /* Block 0 DTD 0: 3840x2160@60 (533.25 MHz) */
    writeDtd(out + 54, 533250u, 3840, 160, 48, 32, 2160, 62, 3, 5, 0x1au);
    /* Block 0 Descriptor 1: Monitor name "P276MV" */
    out[72 + 3] = 0xfcu;
    std::memcpy(out + 72 + 5, "P276MV\n      ", 13);

    uint8_t s0 = 0;
    for (int i = 0; i < 127; ++i) s0 = static_cast<uint8_t>(s0 + out[i]);
    out[127] = static_cast<uint8_t>(256u - s0);

    /* Block 1: CEA-861 extension */
    uint8_t *b1 = out + 128;
    b1[0] = 0x02u; b1[1] = 0x03u; b1[2] = 0x04u; b1[3] = 0x00u;
    /* CEA DTD 0: 2560x1440@60 (241.50 MHz) */
    writeDtd(b1 + 4, 241500u, 2560, 160, 48, 32, 1440, 41, 3, 5, 0x1au);
    /* CEA DTD 1: 1920x1080@60 (148.50 MHz) */
    writeDtd(b1 + 22, 148500u, 1920, 280, 88, 44, 1080, 45, 4, 5, 0x1eu);
    uint8_t s1 = 0;
    for (int i = 0; i < 127; ++i) s1 = static_cast<uint8_t>(s1 + b1[i]);
    b1[127] = static_cast<uint8_t>(256u - s1);
}

static void testDpPhy() {
    initFakeRegions();
    DpPhy::gPhy = {};
    Usb3Phy::state.ready = false;

    /* 1. AUX init (2-lane combo mode): AUX_CFG0/3 == 0x00, PD_CTL == 0x67, PHY_MODE_CTRL == 0x03 */
    assert(DpPhy::initAux(false, false));
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x018u) == 0x67u);
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x020u) == 0x00u);
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x02cu) == 0x00u);
    assert(mmio32(0x088e8000ULL + 0x0000u + 0x000u) == 0x03u);

    /* 2. clearAuxPhyIrq must read QMP DP_PHY +0x0e0 and pulse +0x058 -> 0x00 */
    const uint32_t auxSt = DpPhy::clearAuxPhyIrq();
    assert(auxSt == 0x05u);
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x058u) == 0x00u);

    /* 3. 2-lane HBR2 normal vs flipped */
    assert(DpPhy::configureLink(5400u, 2u, false));
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x018u) == 0x75u); /* 2-lane normal */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x0c8u) == 0x12u); /* SPARE0: norm (0x10) | 2 lanes */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x070u) == 0x02u); /* VCO_DIV HBR2 */

    assert(DpPhy::configureLink(5400u, 2u, true));
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x018u) == 0x6du); /* 2-lane flipped: 0x65 | 0x08 */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x0c8u) == 0x22u); /* SPARE0: rev (0x20) | 2 lanes */

    /* 4. 4-lane C2DP mode (dpOnly4Lane=true): DP-only PHY_MODE_CTRL == 0x02, all 4 lanes PD_CTL == 0x7d */
    assert(DpPhy::initAux(false, true));
    assert(mmio32(0x088e8000ULL + 0x0000u + 0x000u) == 0x02u);
    assert(DpPhy::configureLink(8100u, 4u, false));
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x018u) == 0x7du); /* all 4 lanes: 0x65 | 0x08 | 0x10 */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x0c8u) == 0x14u); /* SPARE0: norm (0x10) | 4 lanes */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x070u) == 0x00u); /* VCO_DIV HBR3 */

    /* 4b. Live USB3 host + 4-lane C2DP: NEVER touch QSERDES_RXA (0x1200) or assert SW_USB3PHY_RESET */
    mmio32(0x088e8000ULL + 0x1200u + 0x000u) = 0xa5a55a5au;
    mmio32(0x088e8000ULL + 0x0000u + 0x01cu) = 0x03u; /* only DP reset bits set, USB3 reset bit 2 clear */
    Usb3Phy::state.ready = true;
    assert(DpPhy::initAux(true, true));
    assert(mmio32(0x088e8000ULL + 0x1200u + 0x000u) == 0xa5a55a5au);
    assert((mmio32(0x088e8000ULL + 0x0000u + 0x01cu) & 0x07u) == 0x00u);
    assert(mmio32(0x088e8000ULL + 0x0000u + 0x000u) == 0x02u);
    Usb3Phy::state.ready = false;

    /* 5. Pixel clock M/N/D math for widebus (pclk/2) from 1350 MHz VCO_DIV */
    uint32_t m = 0, n = 0;
    assert(DpPhy::configurePixelClock(148500u, 5400u, &m, &n));
    assert(m == 11u && n == 200u); /* 74250 / 1350000 = 11 / 200 exact */
    assert(mmio32(0x0af00000ULL + 0x818cu + 0x08u) == 11u);
    assert(mmio32(0x0af00000ULL + 0x818cu + 0x0cu) == ((~(200u - 11u)) & 0xffffu));
    assert(mmio32(0x0af00000ULL + 0x818cu + 0x10u) == ((~200u) & 0xffffu));

    assert(DpPhy::configurePixelClock(533250u, 5400u, &m, &n));
    assert(m > 0u && n > m);
    assert(std::fabs((double)m / (double)n - (266625.0 / 1350000.0)) < 1e-6);

    assert(DpPhy::configurePixelClock(25175u, 5400u, &m, &n));
    assert(m == 337u && n == 36143u); // closest 16-bit fraction to 1007/108000
    printf("[PASS] testDpPhy (AUX tuple fix, QMP v6 auxClear, 2L/4L SPARE0, widebus pixel MND)\n");
}

static void testDpScanout() {
    initFakeRegions();
    gExtVblankEnabled = false;
    gExtVblankEnableCalls = 0;
    gPolicyWakeActive = gPolicyWakeInactive = 0;
    DpScanout::gScanout = {};

    /* 1a. Stock Android SM8650 1080p60 (hFp=0, vFp=0) golden INTF_0 register bit-exact match */
    const Tb710fuDpTiming m1080Stock = {148500u, 1920, 280, 0, 44, 1080, 45, 0, 5, 60, 0, 0, 1, 0};
    assert(DpScanout::start(m1080Stock, 0x18000000u, 1920u * 4u, false));
    assert(DpScanout::gScanout.active == 1u);
    assert(gPolicyWakeActive == 1u && gPolicyWakeInactive == 0u);
    assert(!DpScanout::gScanout.dual);
    assert(gExtVblankEnabled);

    const uint64_t intf0 = 0x0ae01000ULL + 0x34000u;
    assert(mmio32(intf0 + 0x000u) == 1u);
    assert(mmio32(intf0 + 0x004u) == ((1u << 23) | (1u << 29) | (1u << 30)));
    assert(mmio32(intf0 + 0x008u) == 0x044c0016u);
    assert(mmio32(intf0 + 0x00cu) == 0x0012e1fcu);
    assert(mmio32(intf0 + 0x014u) == 0x0000157cu);
    assert(mmio32(intf0 + 0x01cu) == 0x0000c1e8u);
    assert(mmio32(intf0 + 0x024u) == 0x0012e1fbu);
    assert(mmio32(intf0 + 0x02cu) == 0x0000c1e8u);
    assert(mmio32(intf0 + 0x034u) == 0x0012e287u);
    assert(mmio32(intf0 + 0x03cu) == 0x044b008cu);
    assert(mmio32(intf0 + 0x040u) == 0x044b008cu);
    assert(mmio32(intf0 + 0x060u) == 0x01000011u);
    assert(mmio32(intf0 + 0x064u) == 0x044b008cu);
    assert(mmio32(intf0 + 0x090u) == 0x00002100u);
    assert(mmio32(intf0 + 0x25cu) == 0x000f0004u);

    /* 1b. CEA VIC 16 1080p60 (hFp=88, vFp=4) widebus timing math */
    const Tb710fuDpTiming m1080 = {148500u, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 1, 0};
    // Start with a dirty SSPP, not just a zeroed power-on image. Exclusion,
    // decimation and multirect are three separate controls (Linux dpu_hw_sspp).
    const uint64_t dma4 = 0x0ae01000ULL + 0x2c000u;
    for (unsigned off : {0x040u, 0x0b4u, 0x170u}) mmio32(dma4 + off) = 1u;
    assert(DpScanout::start(m1080, 0x18000000u, 1920u * 4u, false));
    assert(mmio32(dma4 + 0x040u) == 0u);
    assert(mmio32(dma4 + 0x170u) == 0u);
    assert(mmio32(dma4 + 0x0b4u) == 0u);
    assert(mmio32(intf0 + 0x01cu) == 0x0000c1e8u);
    assert(mmio32(intf0 + 0x024u) == 0x0012e1fbu);
    assert(mmio32(intf0 + 0x03cu) == 0x044b008cu);

    /* Verify DMA4 copied ABL-tuned SM8650 QoS/LUT/CLK registers from VIG0, keeps CDP prefetch OFF,
     * clears UBWC_STATIC_CTRL (0x44), and programs PE_OVERRIDE SW_PIX_EXT_*_REQ = sliceSize */
    assert(mmio32(dma4 + 0x014u) == 0x18000000u);
    assert(mmio32(dma4 + 0x03cu) == 0u);
    assert(mmio32(dma4 + 0x044u) == 0u);
    assert(mmio32(dma4 + 0x060u) == 0x11223344u);
    assert(mmio32(dma4 + 0x064u) == 0x55667788u);
    assert(mmio32(dma4 + 0x06cu) == 0x00000007u);
    assert(mmio32(dma4 + 0x074u) == 0xaaaa1111u);
    assert(mmio32(dma4 + 0x078u) == 0xbbbb2222u);
    assert(mmio32(dma4 + 0x108u) == ((1080u << 16) | 1920u));
    assert(mmio32(dma4 + 0x118u) == ((1080u << 16) | 1920u));
    assert(mmio32(dma4 + 0x128u) == ((1080u << 16) | 1920u));
    assert(mmio32(dma4 + 0x134u) == 0u);
    assert(mmio32(dma4 + 0x330u) == 0x00000001u);

    /* CRITICAL regression test: solidBlack=true or iova=0 MUST NEVER write 0u into SRC0_ADDR
     * (IOVA 0x0 is unmapped in shared DPU SMMU and poisons internal VIG0..3 reads!) */
    assert(DpScanout::flip(0u, 1920u * 4u, 1920u, 1080u, true));
    assert(mmio32(dma4 + 0x014u) == 0x18000000u);
    assert((mmio32(dma4 + 0x030u) & (1u << 22)) != 0u);
    assert((mmio32(dma4 + 0x038u) & (1u << 22)) == 0u);
    assert(DpScanout::start(m1080, 0x19c00000u, 1920u * 4u, true));
    assert(mmio32(dma4 + 0x014u) == 0x19c00000u);
    assert((mmio32(dma4 + 0x030u) & (1u << 22)) != 0u);
    assert((mmio32(dma4 + 0x038u) & (1u << 22)) == 0u);
    assert(DpScanout::flip(0x19c00000u, 7680, 1920, 1080, false));
    assert((mmio32(dma4 + 0x030u) & (1u << 22)) == 0u);
    assert((mmio32(dma4 + 0x038u) & (1u << 22)) == 0u);

    const uint64_t ctl4 = 0x0ae01000ULL + 0x19000u;
    assert(mmio32(ctl4 + 0x0fcu) == (1u << 4));
    assert(mmio32(ctl4 + 0x0e4u) == 0u);
    assert(mmio32(ctl4 + 0x0c8u) == 2u);

    /* 2. Dual-pipe 4K60 (3840x2160) */
    const Tb710fuDpTiming m4k = {533250u, 3840, 160, 48, 32, 2160, 62, 3, 5, 60, 0, 1, 1, 0};
    assert(DpScanout::start(m4k, 0x18800000u, 3840u * 4u, false));
    assert(DpScanout::gScanout.dual);
    const uint64_t dma5 = 0x0ae01000ULL + 0x2e000u;
    assert(mmio32(dma4 + 0x000u) == ((2160u << 16) | 1920u));
    assert(mmio32(dma4 + 0x008u) == 0u);
    assert(mmio32(dma5 + 0x000u) == ((2160u << 16) | 1920u));
    assert(mmio32(dma5 + 0x008u) == 1920u);
    assert(mmio32(dma5 + 0x060u) == 0x11223344u);
    assert(mmio32(0x0ae01000ULL + 0x49000u + 0x000u) == (1u << 31)); /* LM5 right half */
    assert(mmio32(0x0ae01000ULL + 0x50000u + 0x004u) == 3u);         /* MERGE_3D_2 H_ROW_INT */
    assert(mmio32(ctl4 + 0x0e4u) == (1u << 2));
    assert(mmio32(ctl4 + 0x0fcu) == ((1u << 4) | (1u << 5)));
    assert(mmio32(dma5 + 0x010u) == 1920u);
    assert(mmio32(ctl4 + 0x0c8u) == 0x22u && mmio32(ctl4 + 0x0ccu) == 0x22u);

    /* 3. Flip updates both pipes when dual */
    assert(DpScanout::flip(0x19000000u, 3840u * 4u, 3840u, 2160u, false));
    assert(mmio32(dma4 + 0x014u) == 0x19000000u);
    assert(mmio32(dma5 + 0x014u) == 0x19000000u);
    assert(mmio32(dma5 + 0x010u) == 1920u && mmio32(dma4 + 0x010u) == 0u);

    /* 4. Stop cleanly quiesces INTF_0, unbinds INTF_MUX, disables vblank */
    DpScanout::stop();
    assert(DpScanout::gScanout.active == 0u);
    assert(!gExtVblankEnabled);
    assert(mmio32(intf0 + 0x000u) == 0u);
    assert(mmio32(intf0 + 0x25cu) == 0xf000fu);
    assert(gPolicyWakeActive == 4u && gPolicyWakeInactive == 4u);

    /* 4b. Second stop() after active==0 (even with mapped==true) MUST NOT touch INTF_0/CTL_4
     *     (regression test: writing INTF_0 after pixel0_clk is off causes SM8650 NoC hang!) */
    mmio32(intf0 + 0x25cu) = 0xdeadbeefu;
    mmio32(ctl4 + 0x018u) = 0x12345678u;
    assert(DpScanout::stop());
    assert(mmio32(intf0 + 0x25cu) == 0xdeadbeefu);
    assert(mmio32(ctl4 + 0x018u) == 0x12345678u);
    assert(gPolicyWakeActive == 4u && gPolicyWakeInactive == 4u);

    /* 4c. Even when internal VIG0 is actively scanning UBWC4 with swapped R/B unpack pattern,
     *     external DMA4 MUST still program explicit linear BGRA8888 (0x000237ff / 0x03020001). */
    mmio32(0x0ae01000ULL + 0x04000u + 0x030u) = (2u << 30) | 0x000237ffu;
    mmio32(0x0ae01000ULL + 0x04000u + 0x034u) = 0x03000201u;
    mmio32(0x0ae01000ULL + 0x04000u + 0x038u) = 0x80000001u;
    assert(DpScanout::start(m1080, 0x18000000u, 1920u * 4u, false));
    assert(mmio32(dma4 + 0x030u) == 0x000237ffu);
    assert(mmio32(dma4 + 0x034u) == 0x03020001u);
    assert(mmio32(dma4 + 0x038u) == 0x80000000u);
    DpScanout::stop();
    assert(gPolicyWakeActive == 5u && gPolicyWakeInactive == 5u);

    /* 5. Ownership collision guard: if CTL_0 borrows DMA4, start() MUST refuse! */
    mmio32(0x0ae01000ULL + 0x15000u + 0x0fcu) = 0x03u | (1u << 4);
    assert(!DpScanout::start(m1080, 0x18000000u, 1920u * 4u, false));
    assert((DpScanout::gScanout.ownerGuardMask & 0x04u) != 0u);
    assert(DpScanout::gScanout.active == 0u);
    assert(gPolicyWakeActive == 5u && gPolicyWakeInactive == 5u);

    /* 6. Stop failure safety: pending stop retries while active MUST NOT wake governors. */
    mmio32(0x0ae01000ULL + 0x15000u + 0x0fcu) = 0x03u;
    assert(DpScanout::start(m1080, 0x18000000u, 1920u * 4u, false));
    assert(gPolicyWakeActive == 6u && gPolicyWakeInactive == 5u);
    Wire::bus.stalledFlush = true;
    assert(!DpScanout::stop());
    assert(DpScanout::isActive() && DpScanout::isStopping());
    assert(gPolicyWakeActive == 6u && gPolicyWakeInactive == 5u);
    Wire::bus.stalledFlush = false;
    assert(DpScanout::stop());
    assert(!DpScanout::isActive() && !DpScanout::isStopping());
    assert(gPolicyWakeActive == 6u && gPolicyWakeInactive == 6u);
    assert(DpScanout::stop());
    assert(gPolicyWakeActive == 6u && gPolicyWakeInactive == 6u);

    printf("[PASS] testDpScanout (1080p60 golden INTF_0, QoS/LUT, 4K dual-pipe MERGE_3D_2, ownership guard)\n");
}

static void testEdidStreamAndHotplug() {
    initFakeRegions();
    DpPhy::gPhy = {};
    DpScanout::gScanout = {};
    DpCtrl::gDp = {};
    DpCtrl::gDp.lock = IOLockAlloc();
    assert(DpPhy::initAux(false, false));
    assert(mapMmio(DpCtrl::gDp.dp, DpCtrl::kDpBase, DpCtrl::kDpBytes));
    DpCtrl::gDp.mapped = true;

    /* 1. Multi-block EDID parsing & bandwidth filtering */
    uint8_t edid[256];
    makeTestEdid256(edid);
    std::memcpy(DpCtrl::gDp.edidRaw, edid, sizeof(edid));
    DpCtrl::gDp.edidLen = 256u;
    DpCtrl::parseEdidIdentity(DpCtrl::gDp.edidRaw);
    assert(std::strcmp(DpCtrl::gDp.mfg, "HKC") == 0);
    assert(std::strcmp(DpCtrl::gDp.monitorName, "P276MV") == 0);
    assert(DpCtrl::gDp.productId == 0x2776u);
    assert(DpCtrl::gDp.widthCm == 60u && DpCtrl::gDp.heightCm == 34u);

    /* 2-lane HBR2 native DP (maxPclk ~342 MHz): 4K60 filtered out, 2560x1440@60 preferred */
    DpCtrl::gDp.trainedRateMbps = 5400u;
    DpCtrl::gDp.trainedLanes = 2u;
    DpCtrl::gDp.dpcd[1] = 0x14u;
    DpCtrl::gDp.dpcd[2] = 0x82u;
    DpCtrl::gDp.muxCtrl = 3u;
    DpCtrl::gDp.pinAssignment = 4u;
    DpCtrl::gDp.stage = 4;
    DpCtrl::gDp.isBranchConverter = false;
    DpCtrl::gDp.sinkMaxTmdsKhz = 0u;
    DpCtrl::collectModesForLink(2u, 5400u);
    assert(DpCtrl::gDp.modeCount >= 2u);
    assert(DpCtrl::gDp.activeMode.h_active == 2560u && DpCtrl::gDp.activeMode.v_active == 1440u);

    /* The dock is a bandwidth constraint, not a hardcoded VIC 16 preference. */
    DpCtrl::gDp.isBranchConverter = true;
    DpCtrl::gDp.sinkMaxTmdsKhz = 300000u;
    DpCtrl::collectModesForLink(2u, 5400u);
    assert(DpCtrl::gDp.activeMode.h_active == 2560u && DpCtrl::gDp.activeMode.v_active == 1440u);
    bool has1440 = false;
    for (unsigned i = 0; i < DpCtrl::gDp.modeCount; ++i) {
        if (DpCtrl::gDp.modes[i].h_active == 2560u && DpCtrl::gDp.modes[i].v_active == 1440u) has1440 = true;
    }
    assert(has1440);
    /* HDMI 1.4 165 MHz TMDS cap filters out 1440p60 cleanly */
    DpCtrl::gDp.sinkMaxTmdsKhz = 165000u;
    DpCtrl::collectModesForLink(2u, 5400u);
    for (unsigned i = 0; i < DpCtrl::gDp.modeCount; ++i) {
        assert(DpCtrl::gDp.modes[i].pixel_clock_khz <= 165000u);
    }
    DpCtrl::gDp.isBranchConverter = false;
    DpCtrl::gDp.sinkMaxTmdsKhz = 0u;

    /* 4-lane HBR2 (maxPclk ~685 MHz): 3840x2160@60 passes and is preferred! */
    DpCtrl::gDp.trainedLanes = 4u;
    DpCtrl::gDp.dpcd[2] = 0x84u;
    DpCtrl::gDp.muxCtrl = 2u;
    DpCtrl::gDp.pinAssignment = 5u;
    DpCtrl::collectModesForLink(4u, 5400u);
    assert(DpCtrl::gDp.activeMode.h_active == 3840u && DpCtrl::gDp.activeMode.v_active == 2160u);

    /* 2. Widebus DP stream programming: MVID/NVID full pclk, 32-symbol TU, P0 DATABUS_WIDEN */
    const Tb710fuDpTiming m1080 = {148500u, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 1, 0};
    DpCtrl::gDp.trainedLanes = 2u;
    DpCtrl::gDp.trainedRateMbps = 5400u;
    assert(DpPhy::configureLink(5400u, 2u, false));
    assert(DpCtrl::programStreamLocked(m1080, false, false));
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x010u) == 0x2333u); /* MVID = round(148500*32768/540000) */
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x018u) == 0x8000u); /* NVID */
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x04cu) == 31u);     /* DP_TU = 32 - 1 */
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x054u) == 0x2000u); /* HBR2_COMPLIANCE_SCRAMBLER_RESET */
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x180u) == 0u);      /* COMP_MODE_CTRL = 0 */
    assert(mmio32(0x088e8000ULL + 0x2a00u + 0x0c0u) == 0x01u);   /* DP_PHY_MISR_CTRL 0x3 -> 0x1 */
    assert((mmio32(0x0af54000ULL + 0x1000u + 0x034u) & 1u) == 1u);
    assert((mmio32(0x0af54000ULL + 0x2000u + 0x014u) & (1u << 4)) != 0u); /* DATABUS_WIDEN */
    assert((mmio32(0x0af54000ULL + 0x2000u + 0x010u) & 0x100u) != 0u);    /* P0 stream enable */

    /* 3. Hotplug callback retain/release + token deduplication */
    static int hpCalls = 0, hpLastPlug = -1, refCount = 0;
    hpCalls = 0; hpLastPlug = -1; refCount = 0;
    auto cb = [](bool plug, void *ctx) {
        const uint64_t tok = tb710fu_dp_hotplug_token(ctx, plug);
        assert(tb710fu_dp_hotplug_token_current(ctx, tok));
        hpCalls++;
        hpLastPlug = plug ? 1 : 0;
    };
    auto ret = [](void *) { refCount++; };
    auto rel = [](void *) { refCount--; };
    DpCtrl::gDp.hpdState = 1; DpCtrl::gDp.svid = 0xff01;
    int dummyCtx = 42;
    tb710fu_dp_set_hotplug_cb(cb, &dummyCtx, ret, rel);
    assert(hpCalls == 1 && hpLastPlug == 1 && refCount == 0);

    /* 4. Two-phase unplug: Phase 1 keeps pixel0_clk/link_clk alive while notifying ExternalDisplay,
     *    Phase 2 guards DP P0 / DP LINK register writes by pixelClkOn / linkClkOn (NoC hang fix).
     *    Also verify real altmode unplug path (retrainReq=true + hpd=0) does NOT pre-clear
     *    hotplugNotifiedPlug and swallow hotplug OUT! */
    assert(DpPhy::gPhy.pixelClkOn && DpPhy::gPhy.linkClkOn);
    DpCtrl::gDp.svid = 0u;
    DpCtrl::gDp.muxCtrl = 0u;
    DpCtrl::gDp.hpdState = 0u;
    DpCtrl::gDp.retrainReq = true;
    assert(DpCtrl::gDp.hotplugNotifiedPlug);
    assert(!tb710fu_dp_is_connected());
    bool finishDisconnect = false;
    DpCtrl::HotplugPending unplugNotify = DpCtrl::runBringupLocked(&finishDisconnect);
    assert(finishDisconnect);
    assert(unplugNotify.valid && !unplugNotify.plug);
    assert(DpPhy::gPhy.pixelClkOn && DpPhy::gPhy.linkClkOn);
    DpCtrl::dispatchHotplugUnlocked(unplugNotify);
    assert(hpCalls == 2 && hpLastPlug == 0 && refCount == 0);
    DpCtrl::finishDisconnectHardwareLocked();
    assert(!DpPhy::gPhy.pixelClkOn && !DpPhy::gPhy.linkClkOn && !DpPhy::gPhy.pllReady);

    /* 4b. With pixelClkOn=false & linkClkOn=false, finishDisconnectHardwareLocked MUST NOT touch P0/LINK */
    mmio32(0x0af54000ULL + 0x2000u + 0x004u) = 0xabcdef01u;
    mmio32(0x0af54000ULL + 0x1000u + 0x000u) = 0xabcdef02u;
    DpCtrl::finishDisconnectHardwareLocked();
    assert(mmio32(0x0af54000ULL + 0x2000u + 0x004u) == 0xabcdef01u);
    assert(mmio32(0x0af54000ULL + 0x1000u + 0x000u) == 0xabcdef02u);

    tb710fu_dp_clear_hotplug_cb(&dummyCtx);
    assert(refCount == 0);

    IOLockFree(DpCtrl::gDp.lock);
    DpCtrl::gDp.lock = nullptr;
    printf("[PASS] testEdidStreamAndHotplug (multi-block EDID 2L/4L filter, MVID/TU/VB2/widebus, hotplug token)\n");
}

static std::string readFileText(const char *path) {
    FILE *f = std::fopen(path, "rb");
    assert(f != nullptr && "expected repository source file to exist");
    std::string out;
    char buf[4096];
    for (;;) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n == 0) break;
        out.append(buf, n);
    }
    std::fclose(f);
    return out;
}

static void testGopSupportStartAndExtAbiInvariants() {
    /* 1. Verify Q32.32 getRefreshAttributes math for 60 / 120 / 144 Hz */
    for (uint32_t hz : {60u, 120u, 144u}) {
        auto m = DpCtrl::makeCeaMode(16);
        m.pixel_clock_khz = 2475u * hz;
        const auto cadence = tb710fuDpCadence(m);
        assert(cadence.hzQ16 == hz << 16);
        assert(cadence.periodQ32 == ((1ull << 32) + hz / 2u) / hz);
        assert(cadence.periodNs == (1000000000ull + hz / 2u) / hz);
    }

    /* 2. Verify shared SPI 83 bit 27 (internal INTF_1) & bit 25 (external INTF_0) mask isolation */
    constexpr uint32_t kInternalBit = 1u << 27;
    constexpr uint32_t kExternalBit = 1u << 25;
    constexpr uint32_t kBoth = kInternalBit | kExternalBit;
    assert((kInternalBit & kExternalBit) == 0u);
    assert(((kBoth & ~kInternalBit) & kExternalBit) == kExternalBit);
    assert(((kBoth & ~kExternalBit) & kInternalBit) == kInternalBit);

    /* 3. Verify GopDisplayStart.cpp & GopDisplaySupport.cpp & Tb710fuExternalDisplay.cpp ABI invariants */
    const std::string gopStart = readFileText("package/GopDisplayStart.cpp");
    const std::string gopSupp  = readFileText("package/GopDisplaySupport.cpp");
    const std::string extDisp  = readFileText("package/Tb710fuExternalDisplay.cpp");
    const std::string dpuPatch = readFileText("patches/ufs/0017-tb710fu-dpu-8slots.patch");

    /* Slot 382 hotPlug_notify exact 26C5035r uint64_t ABI across Start & Support */
    assert(gopStart.find("native_legacy_parent_hotplug_notify(void *display, uint64_t state)") != std::string::npos);
    assert(gopStart.find("legacyEntry<Fn>(382)(display, state)") != std::string::npos);
    assert(gopSupp.find("native_legacy_parent_hotplug_notify(void *display, uint64_t state)") != std::string::npos);
    /* Shared SPI 83 bit 25 external VSync dispatch wired in GopDisplaySupport */
    assert(gopSupp.find("gExtIrq.service(enabled, status)") != std::string::npos);
    assert(gopSupp.find("regs[kVblankClear / 4u] = fired;") != std::string::npos);
    assert(gopSupp.find("if (ext & Tb710fuDpIrq::vsync)") != std::string::npos);
    assert(gopSupp.find("tb710fu_dp_note_power(on ? \"wrangler-up\"") != std::string::npos);
    assert(extDisp.find("tb710fu_dp_note_power(\"ext-reused\")") != std::string::npos);
    assert(extDisp.find("tb710fu_dp_note_power(\"ext-restarted\")") != std::string::npos);
    assert(gopSupp.find("tb710fu_ext_vblank_register") != std::string::npos);
    assert(gopSupp.find("tb710fu_ext_vblank_enable") != std::string::npos);
    /* Independent dispext0 adoption & allocation wired in GopDisplayStart */
    assert(gopStart.find("native_tb710fu_ext_adopt") != std::string::npos);
    assert(gopStart.find("tb710fu_external_display_allocate") != std::string::npos);
    assert(gopStart.find("dispext0") != std::string::npos);
    /* External display MUST NOT advertise NativeRGB=16 (triggers 'b3a8' WindowServer crash) */
    assert(extDisp.find("native_legacy_ioav_color(2u, 8u, 0u, 0u, 0u, 1u, false") != std::string::npos);
    /* External display MUST use Q32.32 interval in getRefreshAttributes */
    assert(extDisp.find("const uint64_t interval = cadence.periodQ32") != std::string::npos);
    assert(extDisp.find("nanoseconds_to_absolutetime(cadence.periodNs, &vsyncInterval)") != std::string::npos);
    assert(extDisp.find("NativeFormatHorizontalPixels\", native.h_active") != std::string::npos);
    /* Slot 462 (collectCompletionReports) MUST dispatch swap_info + relbufinfo on macOS 26C5035r */
    const auto posCollect = extDisp.find("IOReturn collectCompletionReports(uint32_t swapID");
    const auto posCrc = extDisp.find("IOReturn notifyCrcReady(");
    const auto posSwapInfo = extDisp.find("native_legacy_swap_info_dispatch(this");
    const auto posRelbuf = extDisp.find("native_legacy_relbufinfo_notify_dispatch(this");
    assert(posCollect != std::string::npos && posCrc != std::string::npos);
    assert(posSwapInfo > posCollect && posSwapInfo < posCrc);
    assert(posRelbuf > posCollect && posRelbuf < posCrc);
    /* NEVER write CFBoolean to IOMFBDisplayRefresh or set +0x8c (kMacApiPowerOff) = 1 without slot 469 */
    assert(extDisp.find("setProperty(\"IOMFBDisplayRefresh\", kOSBooleanTrue)") == std::string::npos);
    assert(extDisp.find("[kMacApiPowerOff] = 1") == std::string::npos);
    /* bgColor MUST be read from kRequestMasks + 8, never kRequestOptions + 0 */
    assert(extDisp.find("bytes + kRequestMasks + 8") != std::string::npos);
    assert(extDisp.find("memcpy(&bgColor, bytes + kRequestOptions") == std::string::npos);
    /* 26C5035r reuses the disable word for layer readiness after validation. */
    const auto presentStart = extDisp.find("bool presentSwapRequestLocked(");
    const auto presentEnd = extDisp.find("void kickOnceLocked()", presentStart);
    assert(presentStart != std::string::npos && presentEnd != std::string::npos);
    const auto present = extDisp.substr(presentStart, presentEnd - presentStart);
    assert(present.find("kRequestMasks") == std::string::npos);
    assert(present.find("native_legacy_blank_state") == std::string::npos);
    // A new cached mapping and a slot hit share the same coherency boundary.
    // Keep the full clean after any diagnostic reads, just before DPU submit.
    const char *clean = "native_legacy_clean_direct_descriptor(";
    const auto direct = present.find("if (slotIdx >= 0)");
    const auto sample = present.find("samplePixelsOnce(", direct);
    const auto cached = present.find("if (!slot.uncached)", direct);
    const auto sync = present.find(clean, direct);
    const auto submit = present.find("submitFrameLocked(slotIdx", direct);
    assert(direct < sample && sample < cached && cached < sync && sync < submit && submit != std::string::npos);
    assert(extDisp.find(clean) == presentStart + sync && extDisp.rfind(clean) == presentStart + sync);
    /* Hardware INTF_0 VSync MUST be unmasked on hotplug IN & protected by IRQ spinlock */
    assert(extDisp.find("tb710fu_ext_vblank_enable(true)") != std::string::npos);
    assert(gopSupp.find("vblankLockIrq()") != std::string::npos);
    /* Exact 26C5035r 80-byte IOAVVideoTimingElement layout & timingStandard=4 (black-screen fix) */
    assert(extDisp.find("putW(8u,  m.h_active)") != std::string::npos);
    assert(extDisp.find("putW(40u, m.v_active)") != std::string::npos);
    assert(extDisp.find("putW(56u, tb710fuDpCadence(m).hzQ16)") != std::string::npos);
    assert(extDisp.find("putW(68u, m.pixel_clock_khz * 1000u)") != std::string::npos);
    assert(extDisp.find("native_legacy_ioav_timing(td, 2u, 4u)") != std::string::npos);
    /* Proper Chromaticity RGB + DefaultWhitePoint + PreferredTimingElements + NO bare IODisplayConnect child */
    assert(extDisp.find("putPoint(chromaticity, \"Red\"") != std::string::npos);
    assert(extDisp.find("\"DefaultWhitePoint\"") != std::string::npos);
    assert(extDisp.find("\"PreferredTimingElements\"") != std::string::npos);
    assert(extDisp.find("allocClassWithName(\"IODisplayConnect\")") == std::string::npos);
    assert(extDisp.find("setProperty(\"IOClass\", \"IODisplay\")") == std::string::npos);
    /* PR #332 deferred registration & PR #335 two-stage CTL_SW_RESET stop */
    assert(extDisp.find("ensureServiceRegistered(") != std::string::npos);
    assert(extDisp.find("tb710fu_ext_display_publish_dt") != std::string::npos);
    assert(extDisp.find("tryStopDpuAndReleaseSlotsLocked") != std::string::npos);
    assert(gopStart.find("tb710fu_ext_display_publish_dt") != std::string::npos);
    /* Internal blank-sleep backlight OFF MUST be debounced + guarded during ext hotplug */
    assert(gopSupp.find("kBlankOffDebounceMs") != std::string::npos);
    assert(gopSupp.find("kExtHotplugBlankGuardMs") != std::string::npos);
    assert(gopSupp.find("tb710fu_gop_note_ext_hotplug") != std::string::npos);
    assert(gopSupp.find("thread_call_enter_delayed(gBlankBacklightCall") != std::string::npos);
    assert(gopSupp.find("thread_call_cancel(gBlankBacklightCall)") != std::string::npos);
    const std::string dpHdr = readFileText("package/Tb710fuOtg/Tb710fuDp.h");
    assert(extDisp.find("(void)tb710fu_dp_dpu_flip") == std::string::npos);
    assert(dpHdr.find("if (gDp.mapped && DpPhy::gPhy.auxReady && DpPhy::gPhy.linkClkOn)") != std::string::npos);
    /* Default eager registration so WindowServer enumerates both FBs at boot */
    assert(extDisp.find("unsigned alwaysReg = 1u;") != std::string::npos);
    /* Slot 470 (are_timings_enabled) MUST NOT clear swap queue state */
    const auto posSlot470 = extDisp.find("bool cancelSwapsAfterTimeout() override {");
    const auto posApply = extDisp.find("int applyStateRequest(");
    assert(posSlot470 != std::string::npos && posApply != std::string::npos);
    const std::string slot470Body = extDisp.substr(posSlot470, posApply - posSlot470);
    assert(slot470Body.find("clearAllValidatedLocked") == std::string::npos);
    assert(slot470Body.find("finishInflightSwapLocked") == std::string::npos);
    /* 16-slot SMMU expansion + HUPCF (1<<8) + 64-page tail guard active in patch 0017 */
    assert(dpuPatch.find("kDpuSlots = 16") != std::string::npos);
    assert(dpuPatch.find("(1U << 8)") != std::string::npos);
    assert(dpuPatch.find("guardPte") != std::string::npos);
    /* NEVER call memory->map(..., kIOMapCopybackCache) on kernel IOSurface descriptors (+0x20 bug) */
    assert(extDisp.find("kIOMapCopybackCache") == std::string::npos);
    assert(extDisp.find("kIOMapInhibitCache") == std::string::npos);
    assert(extDisp.find("readDescriptorWordPhys") != std::string::npos);

    printf("[PASS] testGopSupportStartAndExtAbiInvariants (slot 382, hotplug, 16-slot SMMU)\n");
}

static void initStreamTest() {
    if (DpCtrl::gDp.lock) IOLockFree(DpCtrl::gDp.lock);
    initFakeRegions();
    Wcd939x::gWcd = {}; DpPhy::gPhy = {}; DpScanout::gScanout = {}; DpCtrl::gDp = {};
    auto &d = DpCtrl::gDp;
    d.lock = IOLockAlloc();
    assert(DpPhy::initAux(false, false));
    assert(mapMmio(d.dp, Wire::dp, 0x4000));
    d.mapped = true; d.stage = 4; d.trainedRateMbps = 5400; d.trainedLanes = 2;
    d.muxCtrl = 3; d.pinAssignment = 4; d.svid = 0xff01; d.hpdState = 1;
    assert(DpPhy::configureLink(5400, 2, false));
    Wire::bus.enabled = true;
    Wire::bus.frameUs = 16000;
}

// Exercise the actual native start, pipe selection, submit, latch and teardown.
// Expected register addresses below are independent of DpScanout constants.
static bool DpCtrlLockHeldForTest() { return DpCtrl::gDp.lock->locked != 0; }

static void testDockPattern() {
    using namespace BarsMemory;
    constexpr uint64_t mdp = 0x0ae01000ull, dma = mdp + 0x28000u, vig = mdp + 0x4000u;
    auto &d = DpCtrl::gDp;
    auto &s = DpScanout::gScanout;
    const auto m = DpCtrl::makeCeaMode(16);
    auto select = [](int n) {
        sysctl_req req{&n};
        return DpCtrl::dpPatternSysctl(nullptr, nullptr, 0, &req);
    };
    auto flip = [](bool blank = false) {
        IODelay(17000);
        assert(tb710fu_dp_dpu_flip(blank ? 0 : 0x22000000, 7680, 1920, 1080, blank, nullptr, !blank));
    };
    initStreamTest();
    assert(select(1) == 16);
    d.isBranchConverter = true;
    Wire::bus.train = true;
    mmio32(vig + 0x64) = 0x4321;
    mmio32(vig + 0x6c) = 0x18;
    assert(tb710fu_dp_dpu_start(&m, 0x26000000, 7680, true));
    const auto seq = d.streamAttempt, trains = d.trainingAttempts;
    const auto pulses = Wire::bus.pulses, resets = Wire::bus.resets;
    flip();
    assert(select(3) == 22 && select(-1) == 22 && select(8) == 22);
    assert(mmio32(dma + 0x14) == 0x22000000 && !s.requestedPattern);
    badPage = true;
    assert(select(1) && !maps && !pins);
    badPage = false; failMap = true;
    assert(select(1) && !s.requestedPattern && !pins && maps == 1);
    failMap = false;
    assert(!select(1) && pins == 1 && maps == 2 && s.requestedPattern == 1);
    assert(mmio32(dma + 0x14) == 0x22000000); // no out-of-band flip
    assert(length >= 1920u * 1080u * 4u && cleaned[0] == 0xffffffffu);
    const uint32_t expected[] = {0xffebebebu, 0xff00ebebu, 0xffebeb00u, 0xff00eb00u,
                                 0xffeb00ebu, 0xff0000ebu, 0xffeb0000u, 0xff101010u};
    for (uint32_t y = 0; y < 1080; ++y) for (uint32_t x = 0; x < 1920; ++x) {
        bool edge = y < 4 || y >= 1076 || x < 4 || x >= 1916;
        assert(cleaned[y * 1920 + x] == (edge ? 0xffffffffu : expected[x / 240]));
    }
    for (size_t i = 1920u * 1080; i < length / 4; ++i) assert(!cleaned[i]);
    flip();
    assert(mmio32(dma + 0x14) == 0x28000000 && !(mmio32(dma + 0x30) & (1u << 22)));
    assert(mmio32(dma + 0x64) == 0x4321 && s.appliedPattern == 1);
    mmio32(mdp + 0x48310) |= 0x200;
    mmio32(mdp + 0x34180) |= 0x200;
    assert(!DpScanout::pixelDiag().valid);
    IODelay(17000);
    assert(!DpScanout::pixelDiag().valid); // first full frame is still settling
    IODelay(17000);
    auto px = DpScanout::pixelDiag();
    assert(px.valid == 3 && px.applied == 1 && px.requested == 1 && px.addr == 0x28000000);
    assert(!select(5) && pins == 1 && maps == 2);
    flip();
    assert(mmio32(dma + 0x14) == 0x28000000 && mmio32(dma + 0x64) == 0xfff0);
    assert(mmio32(dma + 0x60) == 0xffff && mmio32(dma + 0x6c) == 0x19);
    assert(mmio32(dma + 0x74) == 0x44556666 && mmio32(dma + 0x78) == 0x112233);
    assert(!mmio32(dma + 0x134) && mmio32(vig + 0x64) == 0x4321);
    assert(!select(2));
    flip();
    assert(mmio32(dma + 0x14) == 0x26000000 && (mmio32(dma + 0x30) & (1u << 22)));
    assert(mmio32(dma + 0x3c) == 0xffff00ff && mmio32(dma + 0x64) == 0x4321);
    flip(true);
    assert(!s.appliedPattern && s.requestedPattern == 2 && !mmio32(dma + 0x3c));
    assert(!select(4));
    flip();
    assert(mmio32(dma + 0x14) == 0x22000000 && mmio32(dma + 0x64) == 0xfff0);
    assert(!select(0));
    flip();
    assert(!s.appliedPattern && !mmio32(dma + 0x3c) && mmio32(dma + 0x64) == 0x4321);
    assert(d.streamAttempt == seq && d.trainingAttempts == trains && !d.workPending && !d.retrainReq);
    assert(Wire::bus.pulses == pulses && Wire::bus.resets == resets && d.stage == 5);
    assert(!select(1));
    flip();
    Wire::bus.stalledFlush = true;
    assert(!tb710fu_dp_dpu_stop() && pins && select(0) == 16 && !unmaps);
    Wire::bus.stalledFlush = false;
    failUnmap = true;
    assert(!tb710fu_dp_dpu_stop() && pins && !unmaps && DpScanout::isStopping());
    failUnmap = false;
    assert(tb710fu_dp_dpu_stop() && !pins && unmaps == 1 && !s.requestedPattern && !s.appliedPattern);
    assert(DpCtrl::finishDisconnectHardwareLocked());
    initStreamTest();
    Wire::bus.train = true;
    assert(tb710fu_dp_dpu_start(&m, 0x26000000, 7680, true) && !s.dock && select(1) == 16);
    assert(DpCtrl::finishDisconnectHardwareLocked() && !pins && maps == 2);
    initStreamTest();
    d.isBranchConverter = true;
    Wire::bus.train = true;
    const auto hd = DpCtrl::makeCeaMode(4);
    assert(tb710fu_dp_dpu_start(&hd, 0x26000000, 5120, true));
    int n = 1;
    sysctl_req stale{&n, [] { ++DpCtrl::gDp.streamAttempt; }};
    assert(DpCtrl::dpPatternSysctl(nullptr, nullptr, 0, &stale) == 16 && !pins && maps == 2);
    duringAllocation = [] { assert(!DpCtrlLockHeldForTest()); ++DpCtrl::gDp.streamAttempt; };
    assert(select(1) == 16 && !pins && !s.barsIova && !s.requestedPattern && maps == 2);
    duringAllocation = nullptr;
    assert(!select(1) && pins == 1 && maps == 3);
    assert(tb710fu_dp_dpu_flip(0x22000000, 5120, 1280, 720, false, nullptr, true));
    assert(mmio32(dma + 0x24) == 5120 && cleaned[1280 * 360 + 640] == 0xffeb00ebu);
    IOLockLock(d.lock);
    assert(DpCtrl::finishDisconnectHardwareLocked() && !pins && unmaps == 2);
    IOLockUnlock(d.lock);
    printf("[PASS] testDockPattern (pinned bars, solid, blank, native QoS, stop, non-dock, stale)\n");
}

static void testDockFetch() {
    constexpr uint64_t mdp = 0x0ae01000ull, ctl = mdp + 0x19000, panel = mdp + 0x15000;
    constexpr uint64_t dma2 = mdp + 0x28000, dma4 = mdp + 0x2c000;
    constexpr uint64_t lm = mdp + 0x48310, intf = mdp + 0x34180;
    auto selectPipe = [](int n) {
        sysctl_req req{&n};
        return DpCtrl::dpPipeSysctl(nullptr, nullptr, 0, &req);
    };
    auto &d = DpCtrl::gDp;
    auto &s = DpScanout::gScanout;
    const auto m = DpCtrl::makeCeaMode(16);
    auto start = [&]() { return tb710fu_dp_dpu_start(&m, 0x2c000000u, 7680u, true); };
    uint32_t frame = 0;
    auto flip = [&](bool blank = false) {
        return tb710fu_dp_dpu_flip(blank ? 0u : 0x22000000u, 7680u, 1920u, 1080u, blank, &frame, !blank);
    };
    initStreamTest();
    Wire::bus.train = true;
    d.forceMode = 11;
    d.isBranchConverter = true;
    for (unsigned off : {0x40u, 0xb4u, 0x170u}) mmio32(dma2 + off) = 3u;
    mmio32(dma4 + 0x14) = 0x55aa55aau;
    assert(start());
    const auto seq = d.streamAttempt, trains = d.trainingAttempts;
    const auto pulse = Wire::bus.pulses, resets = Wire::bus.resets;
    assert(mmio32(ctl + 0xfc) == 4 && mmio32(ctl + 0x80) == 2 && !mmio32(ctl + 0xc8));
    assert(mmio32(dma4 + 0x14) == 0x55aa55aau && mmio32(dma2 + 0x14) == 0x2c000000u);
    assert(!mmio32(dma2 + 0x40) && !mmio32(dma2 + 0xb4) && !mmio32(dma2 + 0x170));
    assert(mmio32(lm) == 0x80000101u && mmio32(intf) == 0x81000101u);
    auto p = DpScanout::pixelDiag();
    assert(p.pipe == 2 && !p.valid && p.beforeExcl == 3 && p.beforeMulti == 3);
    mmio32(lm + 4) = 0x81234567; mmio32(intf + 4) = 0;
    mmio32(lm) |= 0x200;
    p = DpScanout::pixelDiag();
    assert(p.valid == 1 && p.lm == 0x81234567);
    mmio32(intf) |= 0x200;
    p = DpScanout::pixelDiag();
    assert(p.valid == 3 && !p.intf); // zero is a valid signature
    assert(selectPipe(3) == 22 && !selectPipe(4));
    assert(!tb710fu_dp_dpu_flip(0, 7680, 1920, 1080, false, nullptr, true));
    assert(flip(true) && s.pipe.id == 2 && s.requestedPipe == 4);
    assert(!DpScanout::pixelDiag().valid && (mmio32(ctl + 0x18) & (1u << 24)));
    IODelay(1000);
    assert(flip());
    assert(mmio32(dma4 + 0x14) == 0x22000000 && !(mmio32(dma4 + 0x30) & (1u << 22)));
    assert(mmio32(ctl + 0xfc) == 16 && !mmio32(ctl + 0x80) && mmio32(ctl + 0xc8) == 2);
    // First non-blank handoff retires BOTH SSPPs and latches the full path.
    assert(mmio32(ctl + 0x18) == ((1u<<24) | (1u<<13) | (1u<<10) | (1u<<17) |
                                  (1u<<23) | (1u<<30) | (1u<<31)));
    mmio32(ctl + 0x18) = 1u << 24; // old pipe pending; pin old and new IOVAs
    assert(!tb710fu_dp_dpu_latched_after(frame, false));
    IODelay(1000);
    assert(!DpScanout::flushPending());
    IODelay(16000);
    assert(tb710fu_dp_dpu_latched_after(frame, false));
    assert(!selectPipe(2));
    // Another active controller grabs rect1 between request and flip, even
    // though its FETCH mask doesn't yet include DMA2. Never write that pipe.
    mmio32(panel + 0x70) = 2u << 16;
    mmio32(dma2 + 0x14) = 0xdeadbeef;
    assert(flip() && s.pipe.id == 4 && s.requestedPipe == 4);
    assert(mmio32(dma2 + 0x14) == 0xdeadbeef && selectPipe(2) == 16);
    mmio32(panel + 0x70) = 0;
    IODelay(1000);
    assert(!selectPipe(2) && flip());
    assert(mmio32(dma2 + 0x14) == 0x22000000 && mmio32(ctl + 0x80) == 2 && !mmio32(ctl + 0xc8));
    uint32_t hw[6] = {};
    DpScanout::readHwDiag(hw);
    assert(hw[1] == 4 && hw[4] == 0x22000000 && hw[5] == 0x80000000);
    assert(d.streamAttempt == seq && d.trainingAttempts == trains && !d.workPending && !d.retrainReq);
    assert(Wire::bus.pulses == pulse && Wire::bus.resets == resets && d.stage == 5);
    IODelay(1000);
    assert(!selectPipe(4) && tb710fu_dp_dpu_stop());
    assert(!mmio32(lm) && !mmio32(intf) && !s.requestedPipe && selectPipe(2) == 16);
    assert(!DpScanout::pixelDiag().valid && !mmio32(ctl + 0x80) && !mmio32(ctl + 0xc8));
    assert(DpCtrl::finishDisconnectHardwareLocked());

    initStreamTest();
    Wire::bus.train = true;
    d.isBranchConverter = true;
    mmio32(panel + 0xfc) |= 4;
    mmio32(dma2 + 0x40) = 1;
    assert(start() && s.pipe.id == 4 && mmio32(dma2 + 0x40) == 1);
    assert(selectPipe(2) == 16 && DpCtrl::finishDisconnectHardwareLocked());

    // An independent writeback-only CTL may own the dock pipe without INTF.
    initStreamTest();
    Wire::bus.train = true;
    d.isBranchConverter = true;
    constexpr auto wb = panel + 0x1000;
    mmio32(wb + 0xf0) = 1;
    mmio32(wb + 0xfc) = 4;
    mmio32(dma2 + 0x170) = 3;
    const auto hd = DpCtrl::makeCeaMode(4);
    assert(tb710fu_dp_dpu_start(&hd, 0x2c000000u, 5120u, true));
    assert(s.dock && s.pipe.id == 4 && mmio32(dma2 + 0x170) == 3 && selectPipe(2) == 16);
    mmio32(wb + 0xf0) = 0;
    mmio32(ctl + 0xec) = 1;
    assert(selectPipe(2) == 16);
    mmio32(ctl + 0xec) = 0;
    int n = 2;
    sysctl_req stale{&n, [] { ++DpCtrl::gDp.streamAttempt; }};
    assert(DpCtrl::dpPipeSysctl(nullptr, nullptr, 0, &stale) == 16 && s.requestedPipe == 4);
    assert(!selectPipe(2));
    assert(tb710fu_dp_dpu_flip(0x22000000u, 5120u, 1280u, 720u, false, nullptr, true) && s.pipe.id == 2);
    Wire::bus.stalledFlush = true;
    assert(!tb710fu_dp_dpu_stop() && DpScanout::isActive() && DpPhy::gPhy.pixelClkOn);
    assert((mmio32(ctl + 0x18) & ((1u << 24) | (1u << 13))) == ((1u << 24) | (1u << 13)));
    assert(!DpScanout::pixelDiag().valid && selectPipe(4) == 16);
    Wire::bus.stalledFlush = false;
    assert(tb710fu_dp_dpu_stop() && !s.requestedPipe && DpCtrl::finishDisconnectHardwareLocked());
    initStreamTest();
    Wire::bus.train = true;
    assert(start() && !s.dock && s.pipe.id == 4);
    // Non-dock scanout needs both signature engines too, but not the right LM.
    assert(mmio32(lm) == 0x80000101u && mmio32(intf) == 0x81000101u);
    assert(!mmio32(DpScanout::kDpuBase + DpScanout::kRightMisr));
    assert(selectPipe(2) == 16 && DpCtrl::finishDisconnectHardwareLocked());
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testDockFetch (DMA2/4, guarded flip without retrain, LM/INTF signatures)\n");
}

// P276MV via the two-lane TMDS dock. 720p values are the v23.10 live
// DP/clock readback; 1080p uses the same HBR2 equations with CTA VIC 16.
static void testDockTiming() {
    using namespace Wire;
    auto &d = DpCtrl::gDp;
    const auto p0 = dp + 0x2000, link = dp + 0x1000;
    for (unsigned vic : {4u, 16u}) {
        const auto m = DpCtrl::makeCeaMode(vic);
        const bool hd = vic == 4;
        const unsigned total = hd ? 1650 : 2200, lines = hd ? 750 : 1125;
        const unsigned start = hd ? 260 : 192, pulse = hd ? 40 : 44;
        for (bool single : {false, true}) {
            const unsigned div = single ? 1u : 2u;
            const unsigned clocks = total / div, fp = (hd ? 110 : 88) / div;
            const unsigned sync = (clocks << 16) | (pulse / div);
            const unsigned hctl = ((clocks - fp - 1) << 16) | (start / div);
            const unsigned vstart = (hd ? 25 : 41) * clocks + start / div;
            const unsigned vend = (lines - (hd ? 5 : 4)) * clocks - fp - 1;
            for (bool tpg : {true, false}) {
                initStreamTest();
                bus.train = true;
                d.isBranchConverter = d.enhancedFraming = true;
                int cmd = (hd ? 2 : 1) + (single ? 10 : 0);
                sysctl_req req{&cmd};
                assert(!DpCtrl::dpModeSysctl(nullptr, nullptr, 0, &req));
            // A stale start cannot race the queued worker. Consume its flags as
            // dpWorker does before collecting timings for the rebuilt link.
            assert(d.workPending && d.retrainReq);
            assert(!tb710fu_dp_dpu_start(&m, 0x26000000u, m.h_active * 4u, true));
            d.workPending = d.retrainReq = false;
                DpCtrl::collectModesForLink(2, 5400);
                assert(d.modeCount == 1 && DpCtrl::sameTiming(m, d.activeMode));
                // Start with the opposite bus selected. No stale WIDEN/FLUSH bits.
                mmio32(p0 + 0x14) = single ? 0x10u : 0u;
                mmio32(p0 + 0x10) = single ? 0x100u : 0u;
                mmio32(link) = single ? 0x2000001u : 0x3800001u;
                if (tpg) {
                    assert(DpCtrl::programStreamLocked(m, true, true));
                    assert(mmio32(p0 + 0x18) == sync && mmio32(p0 + 0x1c) == clocks * lines);
                    assert(mmio32(p0 + 0x4c) == hctl && mmio32(p0 + 0x2c) == vstart);
                    assert(mmio32(p0 + 0x34) == vend && !DpScanout::isActive());
                } else {
                    assert(tb710fu_dp_dpu_start(&m, 0x26000000u, m.h_active * 4u, true));
                    assert(mmio32(intf + 8) == sync && mmio32(intf + 12) == clocks * lines);
                    const unsigned first = single ? vstart : m.v_blank * clocks + m.h_blank / div;
                    const unsigned last = single ? vend : lines * clocks - 1;
                    const unsigned window = single ? hctl : ((clocks - 1) << 16) | (m.h_blank / div);
                    assert(mmio32(intf + 0x3c) == window && mmio32(intf + 0x1c) == first);
                    assert(mmio32(intf + 0x24) == last);
                    assert(mmio32(intf + 0x60) == (single ? 0x10u : 0x01000011u));
                    assert(mmio32(intf + 0x90) == (single ? 0x213fu : 0x2100u));
                    // DP ACTIVE spans whole lines; DISPLAY stops at the last visible pixel.
                    assert(mmio32(intf + 0x2c) == first);
                    assert(mmio32(intf + 0x34) == first + (hd ? 720u : 1080u) * clocks - 1u);
                    assert(mmio32(intf + 0x34) - last == (hd ? 370u : 280u) / div);
                }
                assert(mmio32(link + 0x1c) == ((lines << 16) | total));
                assert(mmio32(link + 0x20) == (((hd ? 25u : 41u) << 16) | start));
                assert(mmio32(link + 0x28) == ((uint32_t(m.v_active) << 16) | m.h_active));
                assert(mmio32(link) == (single ? 0x3800001u : 0x2000001u));
                assert(mmio32(p0 + 0x10) == ((single ? 0u : 0x100u) | unsigned(tpg)));
                assert(mmio32(p0 + 0x14) == (single ? 0u : 0x10u));
                assert(mmio32(0x0af08190) == (single ? 0x2201u : 0x2200u));
                const unsigned den = (hd ? 200u : 100u) * div;
                assert(mmio32(0x0af08194) == 11u && mmio32(0x0af08198) == (0xffffu ^ (den - 11u)));
                assert(mmio32(0x0af0819c) == (0xffffu ^ den));
                assert(1350000000ull * 11 == uint64_t(den) * clocks * lines * 60u);
                if (single) {
                    assert(mmio32(link + 0x10) == (hd ? 8965u : 17985u));
                    assert(mmio32(link + 0x18) == (hd ? 65200u : 65400u));
                    assert(mmio32(link + 0x30) == (hd ? 0x58000du : 0x26000eu));
                    assert(mmio32(link + 0x34) == (hd ? 0u : 0x41001bu));
                    assert(uint64_t(mmio32(link + 0x10)) * 540000 == uint64_t(mmio32(link + 0x18)) * m.pixel_clock_khz);
                }
                assert(d.stage == 5 && bus.pulses == 1 && d.bistActive == tpg);
                uint32_t line, frame;
                DpCtrl::readStreamPeriodsLocked(line, frame);
                assert(line == clocks && frame == clocks * lines);
                // Verify the diagnostic reads MMIO, not the active mode struct.
                mmio32(tpg ? p0 + 0x1c : intf + 12) += 1u;
                DpCtrl::readStreamPeriodsLocked(line, frame);
                assert(frame == clocks * lines + 1u);
                assert(DpCtrl::finishDisconnectHardwareLocked() && !bus.droppedLive);
                DpCtrl::readStreamPeriodsLocked(line, frame);
                assert(!line && !frame);
            }
        }
    }
    for (unsigned i = 0; i < 10; ++i) {
        initStreamTest();
        d.isBranchConverter = i != 1;
        if (i == 2) d.trainedLanes = 4;
        if (i == 3) d.trainedRateMbps = 2700;
        if (i == 4) d.muxCtrl = 2;
        auto m = DpCtrl::makeCeaMode(i == 5 ? 63 : 16);
        if (i == 6) {
            ++m.h_front_porch;
            assert(!DpCtrl::modeFitsBudget(m, 2, 5400)); // no half-clock porches on widebus
            ++m.h_front_porch; // still not VIC 16; now representable in two-pixel clocks
        }
        if (i == 7) d.pinAssignment = 5;
        if (i == 8) d.pinAssignment = 6;
        if (i == 9) m = DpCtrl::makeCeaMode(4);
        assert(DpCtrl::programStreamLocked(m, false, false));
        const bool single = i == 0 || i == 8 || i == 9;
        assert(mmio32(p0 + 0x14) == (single ? 0u : 0x10u));
        assert(DpCtrl::finishDisconnectHardwareLocked());
    }
    initStreamTest();
    for (int invalid : {-1, 5, 10, 13}) {
        sysctl_req req{&invalid};
        assert(DpCtrl::dpModeSysctl(nullptr, nullptr, 0, &req) == 22);
        assert(!d.workPending && !d.forceMode);
    }
    d.isBranchConverter = true; d.forceMode = 12; bus.noReady = true;
    assert(!DpCtrl::programStreamLocked(DpCtrl::makeCeaMode(4), true, true));
    assert(d.lastErr == -124 && !d.bistActive && !mmio32(p0 + 0x10));
    assert(DpCtrl::finishDisconnectHardwareLocked());
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testDockTiming (CTA single/wide, P0 vs INTF0, matched clocks, HBR2 guard)\n");
}

static void testLinkRetrain() {
    using namespace Wire;
    auto &d = DpCtrl::gDp;
    const auto m = DpCtrl::makeCeaMode(16);
    auto start = [&]() { return tb710fu_dp_dpu_start(&m, 0x26000000u, 7680, true); };
    for (bool lose : {false, true}) {
        initStreamTest();
        d.tps3Capable = d.enhancedFraming = true;
        assert(start() && d.stage == 5);
        bus.train = true;
        bus.loseConfig = lose;
        mmio32(dp + 0x1040) = 0x8001u;
        mmio32(dp + 0x10) = 0x40u; // unrelated AHB control bits must survive the pulse
        assert(tb710fu_dp_dpu_stop());
        assert(start() && d.stage == 5 && bus.pulses == 2);
        assert(bus.clockedPulses == 1 && bus.patterns == 2 && !bus.droppedLive && !bus.badPattern);
        assert(bus.idleUs >= 2000);
        assert(mmio32(dp + 0x10) == 0x40u && (mmio32(dp + 0x1044) & 31u) == 8u);
        assert(DpCtrl::finishDisconnectHardwareLocked() && !bus.droppedLive && !DpPhy::gPhy.linkClkOn);
    }
    initStreamTest();
    assert(start() && tb710fu_dp_dpu_stop());
    bus.train = bus.freezePattern = true;
    mmio32(dp + 0x1040) = 0x8001u;
    assert(!start() && d.lastErr == -110 && d.stage == -4 && bus.pulses == 1);
    assert(!DpScanout::isActive() && !d.firstFrame && !d.sinkSyncValid && !d.lastIntr2);
    assert(d.tps1Timeouts == 1 && d.clockedResets == 1 && d.lastMlReady == 0x8001u);
    assert(DpCtrl::finishDisconnectHardwareLocked() && !bus.droppedLive);
    assert(bus.patterns == 1 && !bus.badPattern);
    // Force the first rate to time out. The next one must get a fresh pulse,
    // while keeping USB alive and not carrying a positive event across attempts.
    initStreamTest();
    bus.train = bus.failFirstPattern = true;
    d.bistWanted = true;
    d.orientation = 1;
    DpCtrl::processWork();
    assert(d.stage == 5 && d.bistActive && d.trainedRateMbps == 2700u && d.trainedLanes == 2);
    assert(d.trainingAttempts == 2 && d.clockedResets == 2 && d.tps1Timeouts == 1);
    assert(!bus.droppedLive && !bus.badPattern && bus.pulses == 1 && bus.patterns == 3);
    assert(Wcd939x::gWcd.lastRc == 0 && Wcd939x::gWcd.dbgEn == 0xf8u && Wcd939x::gWcd.dbgSel0 == 0x94u);
    assert(DpCtrl::finishDisconnectHardwareLocked() && Wcd939x::gWcd.dbgEn == 0x98u);
    initStreamTest();
    assert(DpCtrl::finishDisconnectHardwareLocked());
    assert(DpPhy::initAux(false, false));
    bus.train = bus.stuckLinkClock = true;
    mmio32(0x0af08048u) = 1u << 31;
    assert(!DpCtrl::trainLink(5400, 2, false, true, true) && d.lastErr == -101);
    assert(!DpPhy::gPhy.linkClkOn && !bus.clockedPulses && !bus.patterns && !bus.droppedLive);
    assert(DpCtrl::finishDisconnectHardwareLocked());
    mmio32(0x0af080a4u) = 1u << 31;
    assert(!DpPhy::enableCoreClocks() && !DpPhy::initAux(false, false) && !DpPhy::gPhy.auxReady);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testLinkRetrain (0x8001, clocked reset, AUX replay, TPS timeout, clock guard)\n");
}

// 00000h revision, lane cap and AUX interval from P276MV on the direct cable.
// The 02200h variants below exercise negotiation; they are NOT monitor captures.
static void testExtendedReceiver() {
    using namespace DpCtrl;
    initStreamTest();
    auto &d = gDp;
    auto &rx = d.rx;
    const uint8_t base[16] = {0x12,0x14,0xc4,0,0,0,1,0x80,2,0,0,0,0,0,0x81,0};
    uint8_t ext[16] = {0x14,0x1e,0xc4,0x80,0,0,1,0x80,2,0,0,0,0,0,3,0};
    unsigned mask = 0;
    int extCount = 16, dscCount = 16, fecCount = 1;
    auto probe = [&](uint8_t rev, uint8_t ri) {
        memcpy(d.dpcd, base, sizeof(base));
        d.dpcd[0] = rev; d.dpcd[14] = ri;
        mask = 0;
        probeReceiverCaps([&](unsigned addr, uint8_t *buf, unsigned size) {
            if (addr == 0x2200) {
                assert(size == 16 && !mask);
                mask |= 1; memcpy(buf, ext, size); return extCount;
            }
            if (addr == 0x60) {
                assert(size == 16 && (mask & 6) == 4);
                mask |= 2; buf[0] = 1; buf[1] = 0x21; buf[4] = 0xb;
                buf[9] = 1; buf[10] = 2; buf[12] = 8;
                return dscCount;
            }
            assert(addr == 0x90 && size == 1 && !(mask & 6));
            mask |= 4; *buf = 1; return fecCount;
        });
    };
    probe(0x12,0x81);
    assert(mask == 7 && rx.extended && rx.base[0] == 0x12 && rx.base[14] == 0x81);
    assert(!memcmp(ext,d.dpcd,16) && sinkSupportsTps4() && rx.early.dsc[0] && rx.early.fec);
    assert(trainingDelayUs(true) == 1000 && trainingDelayUs(false) == 12000);
    assert(!dpReceiverSysctl(nullptr,nullptr,0,nullptr));
    assert(lastSysctl.find("ri=81 ext=14.1e.c4.80 rc=16 used=1 tps4=1") != std::string::npos);
    assert(lastSysctl.find("dsc=1 rc=16 rev=1.2 slices=0b.00 width=2560") != std::string::npos);
    assert(lastSysctl.find("fec=1 fecRc=1") != std::string::npos);
    probe(0x12,0x01);
    assert(!mask && !rx.extended && !rx.early.fec && !rx.early.dsc[0] && !rx.extRc && !sinkSupportsTps4());
    assert(trainingDelayUs(true) == 4000 && trainingDelayUs(false) == 4000);
    for (int n : {-60, -11, 0, 15}) {
        extCount = n; probe(0x12,0x81);
        assert(mask == 1 && !rx.extended && !memcmp(d.dpcd,base,16));
    }
    extCount = 16;
    for (unsigned i : {0u,1u,2u}) {
        const auto orig = ext[i]; ext[i] = 0xff;
        probe(0x12,0x81);
        assert(!rx.extended && mask == 1 && d.dpcd[1] == 0x14);
        ext[i] = orig;
    }
    ext[0] = 0x13; dscCount = 15;
    probe(0x14,0x81);
    assert(!rx.extended && mask == 7 && !rx.early.dsc[0] && rx.early.dscRc < 0 && rx.early.fec);
    fecCount = -60; dscCount = 16; probe(0x14,0x00);
    assert(mask == 6 && !rx.extended && rx.early.dsc[0] && !rx.early.fec && rx.early.fecRc == -60);
    assert(finishDisconnectHardwareLocked() && !rx.early.dsc[0] && !rx.early.fecRc && !d.dpcd[0]);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testExtendedReceiver (02200h, 0060h, 0090h, short/error discard, epoch, delays)\n");
}

static void testHbr3Fallback() {
    using namespace Wire;
    using namespace DpCtrl;
    auto &d = gDp;
    for (bool reverse : {false,true}) for (unsigned n = 0; n < 7; ++n) {
        initStreamTest();
        assert(finishDisconnectHardwareLocked());
        assert(DpPhy::initAux(reverse, true));
        d.effectiveRev = reverse; d.pinAssignment = reverse ? 5u : 3u; d.muxCtrl = 2;
        d.dpcd[0] = 0x14; d.dpcd[1] = 0x1e; d.dpcd[2] = 0xc4;
        d.dpcd[3] = n == 2 ? 0 : 0x80;
        d.isBranchConverter = n == 3;
        bus.train = true; bus.failFirstPattern = n == 1;
        assert(trainBestLinkLocked(true, reverse));
        assert(d.trainedLanes == 4 && d.trainedRateMbps == ((n >= 1 && n <= 3) ? 5400 : 8100));
        assert(d.trainingAttempts == (n == 1 ? 2u : 1u));
        assert(d.rx.hbr3Error == (n == 1 ? -110 : 0));
        assert(bus.eqSource == (d.trainedRateMbps == 8100 ? 8u : 4u));
        assert(bus.eqSink == (d.trainedRateMbps == 8100 ? 7u : 0x23u));
        assert(!bus.badPattern && !bus.droppedLive && DpPhy::gPhy.dpOnly4Lane);
        d.stage = 4;
        const auto uhd = makeCeaMode(97);
        d.modes[0] = uhd; d.modeCount = 1;
        if (n == 5) d.modes[0].pixel_clock_khz = 800000; // published list needs HBR3
        if (n == 4 || n == 5) bus.dropEventPulse = 1;
        if (n == 6) bus.stalledFlush = true;
        const bool ok = tb710fu_dp_dpu_start(&uhd, 0x26000000u, 15360, true);
        assert(ok == (n < 5));
        if (n == 4) assert(d.trainedRateMbps == 5400 && d.rx.hbr3Error == -123 && bus.pulses == 2);
        if (n >= 5) assert(d.trainedRateMbps == 8100 && !d.rx.hbr3Error && d.trainingAttempts == 1);
        bus.stalledFlush = false;
        assert(finishDisconnectHardwareLocked() && !bus.droppedLive);
    }
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testHbr3Fallback (4 lanes TPS4, C/E, training/video downgrade, no unsafe drain)\n");
}

static int requestLease(int value) {
    sysctl_req req{&value};
    return DpCtrl::dpExclusiveSysctl(nullptr,nullptr,0,&req);
}

// HPD=1 P276MV, stream 7. 13 real IOAV timings before the panel quirk.
static constexpr uint8_t direct[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x31, 0x03, 0xfc, 0x90, 0x00, 0x00, 0x00, 0x00,
    0x15, 0x23, 0x01, 0x04, 0xb5, 0x3c, 0x22, 0x78, 0x1b, 0x23, 0x25, 0xaf, 0x4e, 0x38, 0xb9, 0x27,
    0x0b, 0x50, 0x54, 0xa5, 0x4b, 0x00, 0xd1, 0xc0, 0x61, 0x40, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58,
    0x4a, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30, 0x78, 0xff,
    0xff, 0x82, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x50,
    0x32, 0x37, 0x36, 0x4d, 0x56, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xff,
    0x00, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x01, 0xe3,
    0x02, 0x03, 0x3e, 0xf1, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x4e, 0x76, 0x61, 0x60,
    0x5f, 0x01, 0x02, 0x03, 0x04, 0x90, 0x11, 0x12, 0x13, 0x1f, 0x3f, 0xe2, 0x00, 0x7f, 0xe3, 0x05,
    0xc0, 0x01, 0xe6, 0x06, 0x07, 0x01, 0x8f, 0x8a, 0x00, 0x74, 0x1a, 0x00, 0x00, 0x03, 0x01, 0x30,
    0x78, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6a, 0x5e,
    0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x69,
};
// Windows DP capture of LHC 90fc: native QHD120 in CTA and a DisplayID
// extension. This is EDID only, not evidence of the tablet's DSC/FEC DPCD.
static constexpr uint8_t direct160[384] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x31, 0x03, 0xfc, 0x90, 0x00, 0x00, 0x00, 0x00,
    0x15, 0x23, 0x01, 0x04, 0xb5, 0x3c, 0x22, 0x78, 0x1b, 0x23, 0x25, 0xaf, 0x4e, 0x38, 0xb9, 0x27,
    0x0b, 0x50, 0x54, 0xa5, 0x4b, 0x00, 0xd1, 0xc0, 0x61, 0x40, 0x81, 0x80, 0x81, 0xc0, 0xa9, 0xc0,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58,
    0x6a, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30, 0xa0, 0xff,
    0xff, 0x95, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x50,
    0x32, 0x37, 0x36, 0x4d, 0x56, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xff,
    0x00, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x02, 0xe2,
    0x02, 0x03, 0x3d, 0xf1, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x4d, 0x01, 0x02, 0x03,
    0x04, 0x90, 0x11, 0x12, 0x13, 0x1f, 0x3f, 0x5f, 0x61, 0x76, 0xe2, 0x00, 0xff, 0xe3, 0x05, 0xe3,
    0x01, 0xe6, 0x06, 0x07, 0x01, 0x8f, 0x89, 0x08, 0x74, 0x1a, 0x00, 0x00, 0x03, 0x01, 0x30, 0xa0,
    0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd4, 0xbc, 0x00,
    0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0x6a,
    0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00,
    0x1a, 0xa6, 0x53, 0x0a, 0xa0, 0x50, 0x76, 0x25, 0x30, 0x30, 0x20, 0x35, 0x00, 0x55, 0x50, 0x21,
    0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60,
    0x70, 0x12, 0x79, 0x03, 0x00, 0x03, 0x01, 0x3c, 0x5f, 0xf2, 0x01, 0x04, 0xff, 0x0e, 0x9f, 0x00,
    0x2f, 0x80, 0x1f, 0x00, 0x6f, 0x08, 0x36, 0x00, 0x02, 0x00, 0x04, 0x00, 0xff, 0x22, 0x02, 0x04,
    0xff, 0x0e, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00, 0x6f, 0x08, 0x1b, 0x00, 0x02, 0x00, 0x04, 0x00,
    0x7f, 0x79, 0x00, 0x04, 0x1f, 0x06, 0x9f, 0x00, 0x2f, 0x00, 0x1f, 0x00, 0x37, 0x04, 0x2c, 0x00,
    0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfb, 0x90,
};
// Protocol test vector, not a capability dump from either input.
static constexpr uint8_t capability[16] = {1,0x21,0,7,8,3,1,0,0,1,2,1,8,0,0,0};

static void testCompressionProbe() {
    using namespace DpCtrl;
    initStreamTest();
    auto &d = gDp;
    d.dpcd[0] = 0x14; d.dpcd[1] = 0x1e; d.dpcd[2] = 0xc4;
    d.muxCtrl = 2; d.pinAssignment = 3; d.trainedLanes = 4; d.trainedRateMbps = 8100;
    unsigned calls = 0, badIndex = 99;
    int fecValue = 1, dscValue = 1, fecCount = 1, dscCount = 16;
    auto read = [&](unsigned addr, uint8_t *out, unsigned size) {
        const bool fec = (calls++ & 1u) == 0;
        assert(addr == (fec ? 0x90u : 0x60u) && size == (fec ? 1u : 16u));
        unsigned n = 0;
        const int rc = readAuxPayload(out, size, true, [&]() -> uint32_t {
            if (!n++) return 0xffff; // reply word is not byte zero
            unsigned i = n - 2;
            const unsigned val = fec ? fecValue : (i ? capability[i] : dscValue);
            return ((i == badIndex ? i+1 : i) << 16) | (val << 8);
        });
        assert(n == size+1); // even a bad index must drain the response
        return rc < 0 ? rc : (fec ? fecCount : dscCount);
    };
    auto check = [&](const char *reason, bool sampled = true) {
        calls = 0;
        probeTrainedCompression(read);
        assert(calls == (sampled ? 2u : 0u));
        collectModesForLink(d.trainedLanes,d.trainedRateMbps);
        unsigned high = 0;
        for (unsigned i = 0; i < d.modeCount; ++i) {
            const auto &m = d.modes[i];
            if (m.timing_key == 118) { ++high; assert(!m.preferred && m.refresh_hz == 120); }
            assert(m.refresh_hz <= 120);
        }
        assert(high == unsigned(!reason));
        assert(d.activeMode.refresh_hz == 60 && d.activeMode.h_active == 3840);
        assert(!dpReceiverSysctl(nullptr,nullptr,0,nullptr));
        assert(lastSysctl.find(std::string("block=") + (reason ? reason : "none") + " ") != std::string::npos);
        assert(lastSysctl.find(reason ? "ready=0" : "ready=1") != std::string::npos);
        assert(!d.fecRequested && !d.exclusive && !Wire::bus.lent);
    };
    for (bool pc : {false,true}) {
        d.edidLen = pc ? sizeof(direct160) : sizeof(direct);
        memcpy(d.edidRaw,pc ? direct160 : direct,d.edidLen);
        parseEdidIdentity(d.edidRaw);
        for (unsigned start = 0; start < d.edidLen; start += 128) {
            uint8_t sum = 0;
            for (unsigned j = 0; j < 128; ++j) sum += d.edidRaw[start+j];
            assert(!sum);
        }
        fecValue = dscValue = 0;
        d.rx.early = readCompressionCaps(read);
        check("both-off");
        fecValue = dscValue = 1;
        check(nullptr);
        assert(lastSysctl.find(pc ? "len=384 id=8ef2ac75" : "len=256 id=a3fca3cb") != std::string::npos);
        assert(lastSysctl.find("early=16:00210007080301000001020108000000/1:00 trained=16:01210007080301000001020108000000/1:01)") != std::string::npos);
        assert(d.qhdQuirk == !pc);
        d.rx.early = d.rx.trained; // do not retain or OR in earlier positive bits
        fecValue = 0; check("fec-off");
        dscValue = 0; fecValue = 1; check("dsc-off");
        dscValue = 1; dscCount = 15; check("dsc-read");
        dscCount = 16; fecCount = -60; check("fec-read");
        fecCount = 1; fecValue = 255; check("fec-read");
        fecValue = 1; dscValue = 255; check("dsc-read");
        dscValue = 1;
        for (unsigned fault : {0u, 1u, 15u}) {
            badIndex = fault; check("fifo-index");
            assert(d.rx.trained.dscRc == -100 && !d.rx.trained.dsc[0]);
        }
        badIndex = 99;
        // A different, checksum-preserving EDID is not either captured profile.
        ++d.edidRaw[26]; --d.edidRaw[27]; check("edid",false);
        --d.edidRaw[26]; ++d.edidRaw[27];
        d.dpcd[5] = 1; check("not-direct",false); d.dpcd[5] = 0;
        d.dpcd[2] = 0xc2; check("link",false); d.dpcd[2] = 0xc4;
        d.pinAssignment = 5; check(nullptr);
        d.pinAssignment = 3;
    }
    d.edidLen = 256; check("edid",false); // truncated DisplayID
    assert(finishDisconnectHardwareLocked() && !d.rx.trained.fecRc && !d.rx.early.dscRc);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testCompressionProbe (FEC first, FIFO index, isolated rounds, two EDIDs, fail closed)\n");
}

static void testOtgDetach() {
    using namespace OtgDetach;
    Cable cable = {};
    QcomUcsi u = {};
    auto status = [&](uint32_t raw) {
        uint8_t reply[8] = {};
        ucsi_put32(reply,raw);
        ucsi_parse_status(&u,reply,sizeof(reply));
        assert(u.status_valid && u.status == raw);
        return cable.update(u.connected != 0);
    };
    constexpr uint32_t empty = 0x0e0002a0, polling = 0x0e0002e0;
    assert(!cable.stillOut(0) && !status(0x807b0800) && !cable.detached);
    assert(status(0x5804) && cable.detached);
    const unsigned ticket = cable.epoch;
    assert(!status(0x5804) && cable.stillOut(ticket));
    Window w = {};
    for (unsigned i = 0; i < 10; ++i) assert(!w.observe(empty,polling,true));
    assert(w.observe(empty,polling,true) && cable.stillOut(ticket));
    assert(status(0x807b0800) && !cable.stillOut(ticket) && u.partner == 4 && u.usb);
    assert(status(0x5804) && !cable.stillOut(ticket));
    assert(!w.observe(empty,polling | 1u,true) && !w.samples);
    for (unsigned i = 0; i < 10; ++i) assert(!w.observe(empty,polling,true));
    assert(status(0x807b0800) && !cable.detached);
    for (unsigned busy : {1u,2u,16u,1u<<31}) {
        assert(!quiet(empty | busy,polling,true) && !quiet(empty,polling | busy,true));
        assert(!quiet(empty | busy,polling,false) && !quiet(empty,polling | busy,false));
    }
    assert(quiet(empty,0x0e0002b0,true) && quiet(empty,0x0e0002b0,false));
    assert(!quiet(empty,0x0e0002b2,true) && !quiet(empty,0x8e0002b0,true));
    for (unsigned pls = 0; pls < 16; ++pls)
        assert(quiet(empty,0x200 | (pls<<5),true) == (pls == 5 || pls == 7));
    assert(!quiet(0,polling,true) && !quiet(empty,polling & ~0x200u,true));
    // Same dock after the captured Device -> Host handoff (both hubs live).
    assert(!quiet(0xe000e03,0xe001203,true) && !quiet(~0u,~0u,true));
    printf("[PASS] testOtgDetach (UCSI capture, 100ms window, bounce, PR/PED/CCS/WPR, 16 PLS)\n");
}

static void testComboHandoff() {
    using namespace DpCtrl;
    initStreamTest();
    auto &d = gDp;
    auto &bus = Wire::bus;
    assert(!parkForUsb() && !d.usbParked);
    assert(finishDisconnectHardwareLocked() && !DpPhy::gPhy.rail);
    assert(bus.supplyOn == 1 && bus.supplyOff == 1);
    DpPhy::gPhy.rail = true; // partial bring-up before AUX ready
    assert(!parkForUsb());
    DpPhy::gPhy.rail = false;
    // During CDC ownership HPD may race the host reset. Store the most
    // recent request without touching an unclocked PHY, then replay once.
    assert(parkForUsb() && d.usbParked);
    const auto resets = bus.resets;
    d.hpdState = 1; d.workPending = true;
    processWork();
    assert(!d.workPending && !outputWantedLocked() && bus.resets == resets);
    assert(!DpPhy::gPhy.auxReady && !d.lock->locked && bus.supplyOn == 1);
    Usb3Phy::state.ready = true;
    resumeAfterUsb();
    assert(d.workPending && d.retrainReq && outputWantedLocked());
    d.workPending = d.retrainReq = false;
    resumeAfterUsb();
    assert(!d.workPending);
    // The active SS host owns LDOG3. No common reset and no extra vote.
    assert(DpPhy::initAux(true,false) && DpPhy::gPhy.reverse);
    assert(!parkForUsb() && finishDisconnectHardwareLocked() && parkForUsb());
    assert(bus.supplyOn == 1 && bus.supplyOff == 1 && !DpPhy::gPhy.rail);
    d.hpdState = 0; d.workPending = true;
    processWork();
    Usb3Phy::state.ready = false;
    resumeAfterUsb();
    assert(!d.workPending && !d.usbParked);
    // No stale vote when the next cable needs DP-only power.
    assert(DpPhy::initAux(false,true) && !DpPhy::gPhy.reverse);
    DpPhy::powerOff(true);
    assert(bus.supplyOn == 2 && bus.supplyOff == 1 && !parkForUsb());
    assert(finishDisconnectHardwareLocked() && parkForUsb() && bus.supplyOff == 2);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testComboHandoff (deferred HPD, USB3 shared power, CDC park, DP-only reacquire)\n");
}

static void testDscProfile() {
    assert(DpDsc::supported(capability));
    for (unsigned field : {0,1,4,6,9,10,11,12}) {
        uint8_t bytes[16]; memcpy(bytes,capability,16); bytes[field] = 0;
        assert(!DpDsc::supported(bytes));
    }
    uint32_t pps[22], ecc[6];
    DpDsc::packet(pps,ecc);
    assert(pps[0] == 0x89000012 && pps[1] == 0x70088030 && pps[2] == 0x6c00000f);
    assert(pps[3] == 0xc003c003 && pps[4] == 0x58030002 && pps[10] == 0x330b0b06);
    assert(DpDsc::parity(0x10)==0x23 && DpDsc::parity(0x7f)==0xa2);
    assert(!DpScanout::Quad::panel.owned);
    printf("[PASS] testDscProfile (four slices, DSC1.2 RGB, header ECC, full picture)\n");
}

static void testExclusive() {
    using namespace DpCtrl;
    constexpr uint64_t mdp = 0xae01000, link = Wire::dp+0x1000, p0 = Wire::dp+0x2000;
    auto &d = gDp;
    auto &bus = Wire::bus;
    uint32_t pps[22], ecc[6];
    DpDsc::packet(pps,ecc);
    for (unsigned trial = 0; trial < 19; ++trial) {
        const unsigned rate = trial & 1 ? 8100 : 5400;
        initStreamTest();
        assert(finishDisconnectHardwareLocked() && DpPhy::initAux(false,true));
        bus.train = true;
        d.dpcd[0] = 0x14; d.dpcd[1] = rate / 270; d.dpcd[2] = 0xc4; d.dpcd[3] = 0x80;
        d.muxCtrl = 2; d.pinAssignment = 3;
        assert(trainBestLinkLocked(true,false));
        d.stage = 4;
        const bool pc = trial >= 13;
        d.edidLen = pc ? sizeof(direct160) : sizeof(direct);
        memcpy(d.edidRaw,pc ? direct160 : direct,d.edidLen);
        parseEdidIdentity(d.edidRaw);
        auto &c = d.rx.trained;
        c.dscRc = 16; c.fecRc = 1; memcpy(c.dsc,capability,16);
        collectModesForLink(4,rate);
        const unsigned baseCount = pc ? 13u : 14u;
        assert(d.modeCount == baseCount && !canCompress(4,rate));
        c.fec = 1;
        collectModesForLink(4,rate);
        assert(d.modeCount == baseCount+1 && d.qhdQuirk == !pc);
        const auto old = d.activeMode, high = d.modes[baseCount];
        assert(high.timing_key == 118 && !high.preferred);
        assert(old.refresh_hz==60 && !canCompress(2,rate) && !canCompress(4,2700));
        assert(tb710fu_dp_dpu_start(&old,0x26000000,15360,false));
        assert(requestLease(1)!=0);
        assert(tb710fu_dp_dpu_flip(0x28000000,15360,3840,2160,false,nullptr,true));
        assert(tb710fu_dp_dpu_confirm(&old,nullptr));
        assert(!tb710fu_dp_dpu_start(&high,0x26000000,15360,true));
        if (trial == 18) {
            bus.lostCaps = true;
            assert(requestLease(1)!=0 && !d.exclusive && !bus.lent && !d.fecRequested);
            assert(sameTiming(d.activeMode,old) && d.desktopLatched);
            bus.lostCaps = false;
        }
        assert(requestLease(3)!=0 && requestLease(1)==0 && requestLease(1)!=0);
        mmio32(mdp+0x150e8) = 15;
        mmio32(mdp+0x44004) = 0x07d00320;
        mmio32(mdp+0x80134) = 0x07d00640;
        mmio32(mdp+0x80f04) = 0x1801;
        mmio32(mdp+0x35000) = mmio32(mdp+0x36000) = 1;
        mmio32(link+0x200) = 0xaabbccdd;
        if (trial==2) bus.noFec = true;
        if (trial==15) bus.failedLinks = bus.clockedPulses + 1;
        if (trial==16) bus.floatStatus = true;
        if (trial==17) bus.dropEventPulse = bus.pulses + 1;
        if (trial==3) mmio32(mdp+0x160f4) = 8;
        if (trial==4) bus.noLend = true;
        if (trial==12) mmio32(mdp+0x15070) = 0x20; // DMA3 staged with stale FETCH
        if (trial==5) {
            checkLeaseLocked(d.renewed+15000000000ull);
            assert(!d.exclusive && !d.workPending);
            continue;
        }
        bus.frameUs = 8333;
        const bool ok = tb710fu_dp_dpu_start(&high,0x26000000,15360,true);
        if (trial==15 || trial==17) {
            assert(ok && d.trainedRateMbps == 5400 && d.trainedLanes == 4);
            assert(d.rx.hbr3Error == (trial==15 ? -110 : -123));
            assert(!bus.droppedLive && bus.lent && d.fecConfirmed);
        }
        if ((trial>=2 && trial<=4) || trial==12 || trial==16) {
            assert(!ok && !d.exclusive && d.rollbacks==1 && sameTiming(d.activeMode,old));
            assert(d.exclusiveError==((trial==2 || trial==16) ? -142 : -127));
        } else {
            assert(ok && d.exclusive==2 && bus.lent && d.fecConfirmed && !d.desktopLatched);
            assert(!parkForUsb() && !d.usbParked && bus.lent);
            assert(requestLease(3)!=0 && mmio32(mdp+0x190e8)==15 && !mmio32(mdp+0x150e8));
            assert(mmio32(link+0x4c)==52 && mmio32(link+0x30)==(d.trainedRateMbps==5400 ? 0x001f001eu : 0x002b0014u));
            assert(mmio32(p0+0x84)==639 && mmio32(p0+0x7c)==0x30109 && mmio32(link+0x180)==0x03c02861);
            assert(mmio32(mdp+0x34064)==((919u<<16)|280) && mmio32(mdp+0x34068)==mmio32(mdp+0x34064));
            for (unsigned i = 0; i < 22; ++i) assert(mmio32(link+0x1a8+4*i)==pps[i]);
            assert(mmio32(link+0x200)==0xaabbccdd);
            assert(tb710fu_dp_dpu_flip(0x2a000000,15360,3840,2160,false,nullptr,true));
            assert(tb710fu_dp_dpu_confirm(&high,nullptr) && !requestLease(3));
            for (unsigned i = 0; i < 4; ++i) {
                auto dma = mdp+0x28000+0x2000*i;
                assert(mmio32(dma+0x14)==0x2a000000 && mmio32(dma+8)==i*960);
                assert(mmio32(mdp+0x80134+0x1000*(i/2)+0x100*(i%2))==0x08700780);
            }
            IODelay(9000);
            checkLeaseLocked(d.renewed+100000000ull);
            assert(d.exclusive==3 && !d.workPending && !d.stalls);
            if (trial==8) {
                d.hpdState=0;
                bus.stalledFlush=true;
                processWork();
                assert(bus.drainRetries==17 && !DpScanout::isActive());
            } else if (trial==9) {
                for (unsigned i = 1; i <= 3; ++i) checkLeaseLocked(d.renewed+i*100000000ull);
                assert(!d.exclusive && d.retrainReq && d.workPending && bus.lent);
                assert(finishDisconnectHardwareLocked());
            } else if (trial==10) {
                tb710fu_dp_exit_exclusive();
                assert(!bus.lent && d.workPending && !DpScanout::isActive());
            } else if (trial==11) {
                assert(!requestLease(0) && d.workPending && !d.exclusive);
                assert(finishDisconnectHardwareLocked());
            } else if (trial==6) {
                bus.stalledFlush = true;
                assert(!tb710fu_dp_dpu_stop() && bus.lent && !mmio32(mdp+0x150e8));
                assert(!parkForUsb() && !d.usbParked);
                bus.stalledFlush = false;
                assert(tb710fu_dp_dpu_stop());
            } else if (trial==7) {
                d.hpdState=0; processWork(); assert(!d.exclusive && !DpScanout::isActive());
            } else if (!trial) {
                checkLeaseLocked(d.renewed+15000000000ull);
                assert(d.retrainReq && d.workPending && !d.exclusive);
                assert(finishDisconnectHardwareLocked());
            } else assert(tb710fu_dp_dpu_start(&old,0x26000000,15360,true));
        }
        assert(!bus.lent && !d.fecRequested && !d.fecConfirmed && !d.exclusive);
        assert(mmio32(mdp+0x150e8)==15 && mmio32(mdp+0x44004)==0x07d00320);
        assert(mmio32(mdp+0x80134)==0x07d00640 && mmio32(mdp+0x80f04)==0x1801);
        assert(finishDisconnectHardwareLocked());
    }
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testExclusive (handback, FEC rejection, contention, expiry, HPD loss, deferred drain)\n");
}

static void testDirectHighRefresh() {
    using namespace DpCtrl;
    auto &d = gDp;
    for (unsigned rate : {5400u,8100u}) {
        initStreamTest();
        assert(finishDisconnectHardwareLocked());
        assert(DpPhy::initAux(false, true));
        Wire::bus.train = true;
        d.dpcd[0] = 0x14; d.dpcd[1] = rate / 270; d.dpcd[2] = 0xc4; d.dpcd[3] = 0x80;
        d.muxCtrl = 2; d.pinAssignment = 3;
        assert(trainBestLinkLocked(true, false) && d.trainedLanes == 4 && d.trainedRateMbps == rate);
        d.stage = 4;
        memcpy(d.edidRaw,direct,sizeof(direct)); d.edidLen = sizeof(direct);
        parseEdidIdentity(direct);
        collectModesForLink(4,rate);
        assert(d.vic118 && d.qhdQuirk && d.modeCount == 14 && d.activeMode.timing_key == 128);
        const auto cta = makeCeaMode(118);
        assert(cta.h_active == 3840 && cta.v_active == 2160 && cta.pixel_clock_khz == 1188000);
        assert(tb710fuDpCadence(cta).hzQ16 == (120u << 16) && !modeFitsBudget(cta,4,rate));
        assert(!tb710fu_dp_dpu_start(&cta,0x26000000,15360,true));
        const auto q = d.modes[13];
        assert(q.timing_key == 192 && !q.preferred && tb710fuDpCadence(q).periodNs == 8333501);
        const auto alone = tb710fuDpIntervals(q, nullptr, 0);
        assert(alone.shortest.periodQ32 == alone.longest.periodQ32 && alone.shortest.periodNs == 8333501);
        const auto initial = d.activeMode;
        const auto qLimits = tb710fuDpIntervals(q,d.modes,d.modeCount);
        assert(qLimits.shortest.periodNs == 8333501 && qLimits.longest.periodNs == 16666612);
        const auto uLimits = tb710fuDpIntervals(initial,d.modes,d.modeCount);
        assert(uLimits.shortest.hzQ16 == (60u << 16) && uLimits.longest.hzQ16 == (30u << 16));
        const auto hd = makeCeaMode(63);
        const auto hLimits = tb710fuDpIntervals(makeCeaMode(16),d.modes,d.modeCount);
        assert(hLimits.shortest.hzQ16 == (120u << 16) && hLimits.longest.hzQ16 == (50u << 16));
        for (unsigned i = 0; i < d.modeCount; ++i) {
            const auto &m = d.modes[i];
            DpTu::Registers tu;
            assert(m.timing_key != 118 && DpTu::calculate(m,4,rate,tu));
            for (unsigned j = 0; j < i; ++j) assert(tb710fuDpTimingID(m) != tb710fuDpTimingID(d.modes[j]));
        }
        for (auto m : {initial,hd,q,initial}) {
            Wire::bus.frameUs = m.refresh_hz == 120 ? 8300u : 16600u;
            assert(tb710fu_dp_dpu_start(&m,0x26000000,m.h_active*4,true));
            assert(sameTiming(d.activeMode,m) && d.trainedRateMbps == rate && d.firstFrame);
        }
        assert(tb710fu_dp_dpu_stop());
        assert(!memcmp(d.edidRaw,direct,sizeof(direct)));
        assert(!dpReceiverSysctl(nullptr,nullptr,0,nullptr));
        assert(lastSysctl.find(rate == 5400 ? "vic118=1 rgbMaxKHz=684000 qhdQuirk=1" :
                                           "vic118=1 rgbMaxKHz=1026000 qhdQuirk=1") != std::string::npos);
        d.muxCtrl = 3; collectModesForLink(4,rate); assert(!d.qhdQuirk && d.modeCount == 13);
        d.muxCtrl = 2; d.isBranchConverter = true; collectModesForLink(4,rate); assert(!d.qhdQuirk);
        d.isBranchConverter = false; collectModesForLink(2,rate); assert(!d.qhdQuirk);
        d.productId ^= 1; collectModesForLink(4,rate); assert(!d.qhdQuirk);
        d.productId ^= 1; d.edidRaw[78] = 60; collectModesForLink(4,rate); assert(!d.qhdQuirk);
        d.edidRaw[78] = 120; d.forceMode = 3; collectModesForLink(4,rate);
        assert(!d.qhdQuirk && d.modeCount == 1 && d.activeMode.refresh_hz == 60);
        assert(finishDisconnectHardwareLocked());
    }
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testDirectHighRefresh (P276MV DP, HBR2/3, 4K60 -> FHD120 -> QHD120 -> 4K60, VIC118 guarded)\n");
}

static void testDirectDpTraining() {
    using namespace Wire;
    auto &d = DpCtrl::gDp;
    // Capture the transmitter state and the first native write in EQ separately.
    for (unsigned pattern : {4u, 3u, 2u}) {
        initStreamTest();
        bus.train = true;
        d.dpcd[0] = 0x14u;
        d.dpcd[3] = pattern == 4u ? 0x80u : 0u;
        assert(DpCtrl::trainLink(pattern == 4u ? 8100u : 5400u, 2, false, true, pattern != 2u));
        assert(bus.eqSource == (1u << (pattern - 1u)));
        assert(bus.eqSink == (pattern == 4u ? 0x07u : (0x20u | pattern)));
        assert(bus.patterns == 2 && !bus.badPattern && !bus.droppedLive);
        assert(DpCtrl::finishDisconnectHardwareLocked());
    }
    initStreamTest();
    bus.train = bus.rejectPatternOff = true;
    d.trainedLanes = d.trainedRateMbps = 0;
    assert(!DpCtrl::trainLink(5400, 2, false, true, true));
    assert(!d.trainedLanes && !d.trainedRateMbps && !d.firstFrame && d.lastErr == -113);
    assert(bus.eqSink == 0x23u && mmio32(dp + 0x1004) == 0);
    assert(DpCtrl::finishDisconnectHardwareLocked());
    initStreamTest();
    bus.train = true;
    d.dpcd[0] = 0x12u; // do not interpret the reserved TPS4 bit for a 1.2 sink
    d.dpcd[3] = 0x80u;
    assert(DpCtrl::trainLink(2700, 2, false, true, true));
    assert(bus.eqSource == 4u && bus.eqSink == 0x23u);
    assert(DpCtrl::finishDisconnectHardwareLocked());
    for (unsigned pin : {3u, 5u}) for (unsigned rev : {0u, 1u}) {
        for (unsigned failures : {0u, 2u}) {
            initStreamTest();
            d.muxCtrl = 2;
            d.pinAssignment = pin;
            d.orientation = rev;
            bus.train = true;
            bus.failedLinks = failures;
            DpCtrl::processWork();
            const unsigned lanes = failures ? 2u : 4u;
            // Two failed four-lane attempts must not settle for 4xRBR
            // before trying 2xHBR2. The physical connector stays DP-only.
            assert(d.stage == 4 && d.activeModeValid && !d.isBranchConverter);
            assert(d.trainedLanes == lanes && d.trainedRateMbps == 5400);
            assert(d.trainingAttempts == failures + 1 && d.tps1Timeouts == failures);
            assert(DpPhy::gPhy.dpOnly4Lane && !bus.badPattern && !bus.droppedLive);
            assert(mmio32(0x088e8000) == 2u);
            assert(mmio32(0x088eaac8) == ((rev ? 0x20u : 0x10u) | lanes));
            assert(mmio32(0x088eaa18) == (failures ? (rev ? 0x6du : 0x75u) : 0x7du));
            assert(!DpCtrl::singlePixelDock(d.activeMode));
            assert(tb710fu_dp_dpu_start(&d.activeMode, 0x26000000u, 7680u, true));
            assert(d.stage == 5 && d.firstFrame && !d.bistActive);
            d.hpdState = 0;
            DpCtrl::processWork();
            assert(!d.stage && !d.trainedLanes && !d.activeModeValid);
            assert(!DpScanout::isActive() && !DpPhy::gPhy.dpOnly4Lane && !bus.droppedLive);
        }
    }
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testDirectDpTraining (TPS2/3/4 source and sink, C/E, both orientations, 4->2 and unplug)\n");
}

static void testStreamGuards() {
    using namespace Wire;
    const auto m = DpCtrl::makeCeaMode(16);
    auto &d = DpCtrl::gDp;
    auto start = [&]() { return tb710fu_dp_dpu_start(&m, 0x26000000u, 7680, true); };
    initStreamTest();
    bus.noReady = true;
    assert(!start() && d.stage < 0 && d.lastErr && !DpScanout::isActive());
    initStreamTest();
    bus.frameUs = 0;
    assert(!start() && d.stage < 0 && !bus.pulses);
    initStreamTest();
    bus.noEvent = true;
    mmio32(dp + 0x24) = 1u; // stale completion from a previous stream
    mmio32(dp + 0x1040) = 1u;
    assert(!start() && d.stage < 0);
    initStreamTest();
    bus.stuckEvent = true;
    mmio32(dp + 0x24) = 1u;
    assert(!start() && d.stage < 0 && !bus.pulses);
    initStreamTest();
    assert(start() && d.stage == 5 && d.sinkSync205 == 1 && bus.pulses == 1);
    assert(bus.reads205 == 1 && (d.lastMlReady & 1) && (d.lastIntr2 & 1));
    initStreamTest();
    d.sinkSync205 = 1; bus.fail205 = true;
    assert(start() && !d.sinkSyncValid && d.sinkSync205 == 0xff && bus.reads205 == 1);
    initStreamTest();
    bus.frameUs = 33334;
    const auto slow = DpCtrl::makeCeaMode(95);
    assert(tb710fu_dp_dpu_start(&slow, 0x26000000u, 15360, true));
    assert(DpScanout::frameCount() && d.stage == 5);
    initStreamTest();
    bus.noReady = true;
    assert(!DpCtrl::programStreamLocked(m, true, true) && d.stage < 0 && !d.bistActive);
    initStreamTest();
    assert(DpCtrl::programStreamLocked(m, true, true) && d.bistActive && d.stage == 5);
    assert(!DpScanout::isActive());
    initStreamTest();
    d.sinkMaxTmdsKhz = 100000u;
    assert(!DpCtrl::programStreamLocked(m, true, true) && !bus.pulses);
    initStreamTest();
    assert(start());
    DpScanout::gScanout.inFlip = 1;
    const auto before = mmio32(dp + 0x1004);
    assert(!tb710fu_dp_dpu_stop() && DpScanout::isActive());
    assert(mmio32(dp + 0x1004) == before && !DpScanout::gScanout.detachSubmitted);
    assert(!tb710fu_dp_dpu_flip(0x20000000u, 7680, 1920, 1080, false, nullptr, true));
    assert(!DpScanout::gScanout.liveFlips);
    DpScanout::gScanout.inFlip = 0;
    assert(tb710fu_dp_dpu_stop() && !DpScanout::isActive());
    initStreamTest();
    assert(start());
    mmio32(intf + 0x26c) = 1;
    bool phase2 = false;
    DpCtrl::runBringupLocked(&phase2);
    assert(!bus.resets && DpScanout::isActive() && DpPhy::gPhy.pixelClkOn);
    d.stage = -3; d.hpdState = 0; d.svid = 0; d.muxCtrl = 0;
    DpCtrl::runBringupLocked(&phase2);
    assert(phase2 && !d.hotplugNotifiedPlug);
    mmio32(intf + 0x26c) = 0;
    DpCtrl::finishDisconnectHardwareLocked();
    assert(!DpScanout::isActive() && !DpPhy::gPhy.pixelClkOn);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testStreamGuards (video edge, first frame, sink, TPG, drain, failed retrain)\n");
}

// P276MV via the TB710FU dock. Serial fields redacted, base checksum recomputed.
static void testP276Modes() {
    static constexpr uint8_t edid[256] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x31, 0x03, 0xfc, 0x90, 0x00, 0x00, 0x00, 0x00,
        0x15, 0x23, 0x01, 0x03, 0x80, 0x3c, 0x22, 0x78, 0x0b, 0x23, 0x25, 0xaf, 0x4e, 0x38, 0xb9, 0x27,
        0x0b, 0x50, 0x54, 0xa5, 0x4b, 0x00, 0x81, 0x80, 0x81, 0xc0, 0xa9, 0xc0, 0xd1, 0xc0, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xe2, 0xd1, 0x00, 0x8c, 0xf0, 0x70, 0x5a, 0x80, 0x68, 0x08,
        0x8a, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30,
        0xa0, 0x6c, 0xff, 0x95, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
        0x00, 0x50, 0x32, 0x37, 0x36, 0x4d, 0x56, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0x12,
        0x02, 0x03, 0x43, 0xf3, 0x4e, 0x01, 0x02, 0x03, 0x04, 0x90, 0x11, 0x12, 0x13, 0x1f, 0x3f, 0x00,
        0x61, 0x00, 0x5f, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x67, 0x03, 0x0c, 0x00, 0x10,
        0x00, 0x38, 0x42, 0x6d, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x63, 0x00, 0x00, 0x00, 0xc3, 0x64,
        0x21, 0xe3, 0x05, 0xc0, 0x01, 0xe6, 0x06, 0x07, 0x01, 0x8f, 0x89, 0x09, 0xe2, 0x00, 0xff, 0xe3,
        0x0f, 0x00, 0x2c, 0x6a, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x55,
        0x50, 0x21, 0x00, 0x00, 0x1a, 0x6f, 0xc2, 0x00, 0xa0, 0xa0, 0xa0, 0x55, 0x50, 0x30, 0x20, 0x35,
        0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0xa6, 0x53, 0x0a, 0xa0, 0x50, 0x76, 0x25, 0x30, 0x30,
        0x20, 0x35, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
    };
    auto &d = DpCtrl::gDp;
    unmapMmio(d.dp);
    d = {};
    std::memcpy(d.edidRaw, edid, sizeof(edid));
    d.edidLen = sizeof(edid);
    d.isBranchConverter = true;
    d.sinkMaxTmdsKhz = 600000;
    for (unsigned off : {0u, 128u}) {
        uint8_t sum = 0;
        for (unsigned i = 0; i < 128; i++) sum += edid[off + i];
        assert(!sum);
    }
    DpCtrl::collectModesForLink(2, 5400);
    assert(d.activeModeValid && d.activeMode.pixel_clock_khz == 241700);
    assert(d.activeMode.h_active == 2560 && d.activeMode.v_active == 1440);
    auto count = [&](unsigned w, unsigned h, unsigned hz) {
        unsigned hits = 0, preferred = 0;
        for (unsigned i = 0; i < d.modeCount; ++i) {
            const auto &m = d.modes[i];
            hits += m.h_active == w && m.v_active == h && m.refresh_hz == hz;
            preferred += m.preferred;
            assert(!m.preferred || DpCtrl::sameTiming(m, d.activeMode));
        }
        assert(preferred == 1);
        return hits;
    };
    assert(count(3840, 2160, 60) == 0 && count(2560, 1440, 120) == 0);
    assert(count(3840, 2160, 30) == 1 && count(1920, 1080, 120) == 1);
    assert(count(1280, 720, 50) == 1 && count(1920, 1080, 50) == 1);
    assert(count(1920, 1080, 60) == 1 && count(1280, 720, 60) == 1);
    d.lock = IOLockAlloc();
    Tb710fuDpTiming list[TB710FU_DP_MAX_MODES] = {}, native = {};
    const unsigned n = tb710fu_dp_get_modes(list, TB710FU_DP_MAX_MODES, &native);
    assert(n == d.modeCount && n && native.h_active == 3840 && native.v_active == 2160);
    assert(native.pixel_clock_khz == 537300 && DpCtrl::edidTmdsKhz() == 600000);
    IOLockFree(d.lock); d.lock = nullptr;
    const auto qhdID = tb710fuDpTimingID(d.activeMode);
    const auto qhd = tb710fuDpCadence(d.activeMode);
    assert(qhd.hzQ16 == 3932173 && qhd.periodNs == 16666612);
    for (unsigned i = 0; i < n; ++i) {
        assert(list[i].pixel_clock_khz <= 342000 && list[i].timing_key);
        for (unsigned j = 0; j < i; ++j) {
            assert(tb710fuDpTimingID(list[i]) != tb710fuDpTimingID(list[j]));
            assert(!DpCtrl::sameTiming(list[i], list[j]));
        }
    }
    // A diagnostic force changes the transmitted mode, never the panel's native geometry.
    d.forceMode = 11;
    DpCtrl::collectModesForLink(2, 5400);
    assert(d.modeCount == 1 && d.activeMode.h_active == 1920 && d.nativeMode.h_active == 3840);
    d.forceMode = 0;
    d.sinkMaxTmdsKhz = 165000;
    DpCtrl::collectModesForLink(2, 5400);
    assert(DpCtrl::sameTiming(d.activeMode, DpCtrl::makeCeaMode(16)));
    assert(!count(1920, 1080, 120) && !count(2560, 1440, 60));
    d.isBranchConverter = false;
    d.sinkMaxTmdsKhz = 0;
    DpCtrl::collectModesForLink(4, 5400);
    assert(d.activeMode.pixel_clock_khz == 537300 && count(2560, 1440, 120) == 1);
    assert(!count(1290, 886, 160));
    bool qhdFound = false;
    for (unsigned i = 0; i < d.modeCount; ++i) {
        const auto &m = d.modes[i];
        if (m.pixel_clock_khz == 241700) {
            assert(qhdID == tb710fuDpTimingID(m));
            qhdFound = true;
        }
        if (m.pixel_clock_khz == 497750) {
            const auto rate = tb710fuDpCadence(m);
            assert(rate.hzQ16 != (120u << 16));
            assert(rate.periodNs == 8333501);
        }
    }
    assert(qhdFound);
    // Use an advertised-only 4K base DTD: no invented 1080p fallback.
    d.edidLen = 128;
    DpCtrl::collectModesForLink(2, 5400);
    assert(!d.modeCount && !d.activeModeValid);
    // Next sink: CTA native bit + reserved aliases + Y420-only. Don't leak native 4K.
    d = {};
    d.edidLen = 256;
    const uint8_t cea[] = {2,3,13,0, 0x45,0x90,0xdf,0xe1,2,3, 0xe2,0x0e,97};
    std::memcpy(d.edidRaw + 128, cea, sizeof(cea));
    DpCtrl::collectModesForLink(4, 5400);
    assert(d.modeCount == 2 && d.nativeMode.h_active == 1920);
    assert(count(1920,1080,60) == 1 && count(720,480,60) == 1);
    const auto ntsc = tb710fuDpCadence(DpCtrl::makeCeaMode(2));
    assert(ntsc.hzQ16 == 3928232 && ntsc.periodNs == 16683333);
    assert(ntsc.periodQ32 == 71654371ull);
    // Never manufacture RGB timings for an EDID containing only Y420 video.
    d.edidRaw[130] = 7;
    std::memcpy(d.edidRaw + 132, cea + 10, 3);
    DpCtrl::collectModesForLink(2, 5400);
    assert(!d.modeCount && !d.activeModeValid);

    // Independent Linux v6.18 dp_ctrl.c RGB888/HBR2 + dpu_encoder_phys_vid
    // and dpu_hw_intf reference in captured EDID order. Include both 4K60 DTDs.
    struct Reference { unsigned lanes, khz, tu, vb, vb2, start, end; };
    constexpr Reference expected[] = {
        {2, 25175, 0x3cu, 0xd00005u, 0xb40009u, 18080, 209999},
        {2, 27000, 0x27u, 0x750003u, 0x0u, 19374, 225224},
        {2, 74250, 0x3eu, 0x58000du, 0x0u, 41510, 1229139},
        {2, 148500, 0x1fu, 0x26000eu, 0x41001bu, 90392, 2466111},
        {2, 27000, 0x27u, 0x750003u, 0x0u, 21240, 269999},
        {2, 74250, 0x3eu, 0x58000du, 0x0u, 30050, 742499},
        {2, 148500, 0x1fu, 0x26000eu, 0x41001bu, 59760, 1484999},
        {2, 297000, 0x27u, 0xf0021u, 0x0u, 49640, 1237499},
        {2, 297000, 0x27u, 0xf0021u, 0x0u, 198280, 4949999},
        {2, 241700, 0x21u, 0x1a0017u, 0x15002du, 55840, 2014159},
        {4, 537300, 0x23u, 0x13001bu, 0x2d0035u, 179170, 4477499},
        {4, 25175, 0x3cu, 0xd20003u, 0xd20005u, 18080, 209999},
        {4, 27000, 0x27u, 0x9f0002u, 0x110003u, 19374, 225224},
        {4, 74250, 0x3du, 0x6c0007u, 0x32000du, 24935, 618749},
        {4, 148500, 0x27u, 0x370009u, 0x310011u, 49640, 1237499},
        {4, 27000, 0x27u, 0x9f0002u, 0x110003u, 21240, 269999},
        {4, 74250, 0x3du, 0x6c0007u, 0x32000du, 30050, 742499},
        {4, 148500, 0x27u, 0x370009u, 0x310011u, 59760, 1484999},
        {4, 297000, 0x1fu, 0x1f000eu, 0x41001bu, 49640, 1237499},
        {4, 594000, 0x27u, 0xb0021u, 0x0u, 198280, 4949999},
        {4, 297000, 0x1fu, 0x1f000eu, 0x41001bu, 198280, 4949999},
        {4, 241700, 0x21u, 0x2c000cu, 0x750017u, 55840, 2014159},
        {4, 497750, 0x24u, 0x19001au, 0x8b0033u, 115680, 2073999},
    };
    unsigned sample = 0;
    // Drive every published mode through the actual clock, MSA, DPU and
    // first-frame code, not just through the EDID bandwidth predicate.
    for (unsigned lanes : {2u, 4u}) {
        initStreamTest();
        d.trainedLanes = lanes;
        d.isBranchConverter = lanes == 2;
        d.muxCtrl = lanes == 2 ? 3 : 2;
        d.pinAssignment = lanes == 2 ? 4 : 5;
        Wire::bus.train = d.enhancedFraming = true;
        std::memcpy(d.edidRaw, edid, sizeof(edid));
        d.edidLen = sizeof(edid);
        DpCtrl::collectModesForLink(lanes, 5400);
        assert(d.modeCount == (lanes == 2 ? 10u : 13u));
        for (unsigned i = 0; i < d.modeCount; ++i) {
            const auto &m = d.modes[i];
            const unsigned total = m.h_active + m.h_blank;
            const unsigned lines = m.v_active + m.v_blank;
            const unsigned div = (lanes == 2 && (m.timing_key == 4 || m.timing_key == 16)) ? 1 : 2;
            Wire::bus.frameUs = (tb710fuDpCadence(m).periodNs + 999) / 1000;
            assert(tb710fu_dp_dpu_start(&m, 0x26000000u, (m.h_active * 4u + 63u) & ~63u, true));
            assert(d.stage == 5 && d.firstFrame && DpCtrl::sameTiming(m, d.activeMode));
            bool scanning = false;
            assert(!tb710fu_dp_dpu_confirm(&m, &scanning) && scanning);
            const uint32_t ticket = tb710fu_dp_dpu_waiting(&m);
            uint32_t submitted;
            assert(ticket && tb710fu_dp_dpu_flip(0x20000000, m.h_active * 4u, m.h_active,
                                                  m.v_active, false, &submitted, true));
            assert(d.surfacePending && !d.desktopLatched && !tb710fu_dp_dpu_latched_after(submitted, false));
            IODelay(Wire::bus.frameUs + 1u);
            assert(tb710fu_dp_dpu_latched_after(submitted, true) && d.desktopLatched);
            assert(tb710fu_dp_dpu_confirm(&m, &scanning) && scanning && !tb710fu_dp_dpu_reannounce(&m, ticket));
            assert(mmio32(Wire::dp + 0x101c) == ((lines << 16) | total));
            assert(mmio32(Wire::dp + 0x1028) == ((unsigned(m.v_active) << 16) | m.h_active));
            assert(sample < sizeof(expected) / sizeof(expected[0]));
            const auto &ref = expected[sample++];
            assert(ref.lanes == lanes && ref.khz == m.pixel_clock_khz);
            assert(mmio32(Wire::dp + 0x104c) == ref.tu && mmio32(Wire::dp + 0x1030) == ref.vb &&
                   mmio32(Wire::dp + 0x1034) == ref.vb2);
            assert(mmio32(Wire::intf + 0x1c) == ref.start && mmio32(Wire::intf + 0x24) == ref.end);
            const unsigned left = (m.h_blank - (div == 1 ? m.h_front_porch : 0)) / div;
            const unsigned window = ((left + m.h_active / div - 1) << 16) | left;
            for (auto reg : {0x3c, 0x40, 0x64}) assert(mmio32(Wire::intf + reg) == window);
            assert(mmio32(Wire::intf + 0x0c) == (total / div) * lines);
            assert(mmio32(Wire::intf + 0x34) - mmio32(Wire::intf + 0x24) == m.h_blank / div);
            const uint64_t programmed = uint64_t(mmio32(0x0af08194)) * 1350000u * div;
            const uint64_t requested = uint64_t(0xffffu ^ mmio32(0x0af0819c)) * m.pixel_clock_khz;
            const auto error = programmed > requested ? programmed - requested : requested - programmed;
            assert(requested && error * 1000000ull <= requested);
            assert(tb710fu_dp_dpu_stop() && !DpScanout::isActive() && !Wire::bus.droppedLive);
        }
        assert(DpCtrl::finishDisconnectHardwareLocked());
    }
    IOLockFree(d.lock); d.lock = nullptr;
    assert(sample == sizeof(expected) / sizeof(expected[0]));
    printf("[PASS] testP276Modes (23 Linux TU/INTF0 vectors, captured EDID, budgets, exact timings)\n");
}

static void testTimingGuards() {
    auto &d = DpCtrl::gDp;
    unmapMmio(d.dp);
    d = {}; d.isBranchConverter = true; d.sinkMaxTmdsKhz = 165000;
    makeTestEdid256(d.edidRaw); d.edidLen = 256;
    // Block 0 CVT-RB 1080p has the same rounded rate as Block 1 CTA VIC16.
    uint8_t *x = d.edidRaw + 54;
    x[0] = 0x1a; x[1] = 0x36; x[2] = 0x80; x[3] = 160; x[4] = 0x70;
    x[5] = 56; x[6] = 31; x[7] = 0x40; x[8] = 48; x[9] = 32; x[10] = 0x35; x[11] = 0;
    d.edidRaw[127] = 0;
    for (unsigned i = 0; i < 127; ++i) d.edidRaw[127] -= d.edidRaw[i];
    DpCtrl::collectModesForLink(2, 5400);
    assert(d.activeModeValid && d.activeMode.pixel_clock_khz == 148500 && d.activeMode.h_blank == 280);
    unsigned rb = 0, cea = 0, pref = 0;
    for (unsigned i = 0; i < d.modeCount; ++i) {
        rb += d.modes[i].pixel_clock_khz == 138500;
        cea += d.modes[i].pixel_clock_khz == 148500;
        pref += d.modes[i].preferred;
    }
    assert(rb == 1 && cea == 1 && pref == 1);
    d.edidLen = 0; d.sinkMaxTmdsKhz = 0;
    DpCtrl::collectModesForLink(1, 1620);
    assert(!d.activeModeValid && d.modeCount == 0);
    makeTestEdid256(d.edidRaw); d.edidLen = 256;
    d.forceMode = 3;
    DpCtrl::collectModesForLink(2, 5400);
    assert(d.modeCount == 1 && d.activeMode.h_active == 2560 && d.activeMode.v_active == 1440);
    d.sinkMaxTmdsKhz = 165000;
    DpCtrl::collectModesForLink(2, 5400);
    assert(!d.modeCount && !d.activeModeValid);
    d.forceMode = 2;
    DpCtrl::collectModesForLink(2, 5400);
    assert(d.modeCount == 1 && d.activeMode.pixel_clock_khz == 74250);
    printf("[PASS] testTimingGuards (exact timing, budget, forced modes)\n");
}

static void testValidatedSwapSource() {
    struct Request { uint32_t updated, disabled, background; };
    using Swaps = Tb710fuDpValidatedSwaps<Request, uint32_t>;
    Swaps swaps = {};
    const uint32_t surfaces[] = {40, 43};
    Request frames[] = {{1, 0, 0}, {15, 14, 0}, {0x80000001u, 0x80000000u, 0xff000000u},
                        {0x8000000fu, 0x8000000eu, 0xff000000u}};
    for (unsigned i = 0; i < 4; ++i) {
        auto &r = frames[i];
        assert((r.updated & ~r.disabled) == 1u);
        assert(swaps.accept(&r, &surfaces[i % 2], r.background));
        r.disabled |= 1u; // Both 26C5035r completion paths set the layer-0 ready bit.
        assert(r.updated == r.disabled);
    }
    Request black{}, color{};
    assert(swaps.accept(&black, nullptr, 0));
    assert(swaps.accept(&color, nullptr, 0x123456u));
    assert(swaps.find(&black)->sourceFor(nullptr) == Swaps::Source::Fill);
    assert(swaps.find(&black)->fillArgb == 0xff000000u);
    assert(swaps.find(&color)->fillArgb == 0xff123456u);
    assert(swaps.find(&color)->sourceFor(&surfaces[0]) == Swaps::Source::Invalid);
    for (unsigned i = 0; i < 4; ++i) {
        auto *r = &frames[i];
        assert(!swaps.accept(r, nullptr, 0));
        const auto *swap = swaps.find(r);
        assert(swap && swap->sourceFor(&surfaces[i % 2]) == Swaps::Source::Layer);
        assert(swap->sourceFor(nullptr) == Swaps::Source::Invalid);
        assert(swap->sourceFor(&surfaces[(i + 1) % 2]) == Swaps::Source::Invalid);
        swaps.forget(r);
        assert(!swaps.find(r));
    }
    swaps.clear();
    assert(!swaps.find(&black) && !swaps.find(&color) && !swaps.find(nullptr));
    Request queue[17] = {};
    for (unsigned i = 0; i < 16; ++i) assert(swaps.accept(queue + i, surfaces, 0));
    assert(!swaps.accept(queue + 16, nullptr, 0));
    assert(swaps.accept(queue, surfaces, 0));
    swaps.forget(queue);
    assert(swaps.accept(queue, nullptr, 0));
    assert(swaps.find(queue)->sourceFor(nullptr) == Swaps::Source::Fill);
    printf("[PASS] testValidatedSwapSource (ready masks, fill, identity, drain and reuse)\n");
}

static void testDirectSlotLifetime() {
    struct Backing {
        unsigned completions, releases;
        void complete() { ++completions; }
        void release() { ++releases; }
    } surface{}, memory{}, other{};
    Tb710fuDpDirectSlot<Backing, Backing> slot{&surface, &memory, 0x22000000u, 42u, true};
    Tb710fuDpPresentation p{};
    unsigned attempts = 0;
    auto unmap = [&](unsigned id, const uint64_t *pages, unsigned n) -> uint32_t {
        assert(id == 9 && !pages && !n && !memory.releases && !surface.releases);
        return ++attempts == 3 ? 0x22000000u : 0u;
    };
    p.shown = 1; p.pending = 2;
    assert(!slot.retire(p, 1, 8, unmap));
    p.shown = 2; p.pending = 1;
    assert(!slot.retire(p, 1, 8, unmap));
    assert(!attempts && slot.matches(&surface, &memory) && !slot.matches(&other, &memory));
    p.pending = -1;
    for (unsigned i = 0; i < 2; ++i) {
        assert(!slot.retire(p, 1, 8, unmap));
        assert(!slot.matches(&surface, &memory) && slot.surface == &surface && slot.memory == &memory);
        assert(!slot.iova && !memory.completions && !memory.releases && !surface.releases);
    }
    assert(slot.retire(p, 1, 8, unmap) && slot.retire(p, 1, 8, unmap));
    assert(attempts == 3 && !slot.memory && !slot.surface && !slot.iova);
    assert(memory.completions == 1 && memory.releases == 1 && surface.releases == 1);
    printf("[PASS] testDirectSlotLifetime (pin, failed unmap, cache miss, release once)\n");
}

static void testSubmissionAndWork() {
    using namespace Wire;
    auto &d = DpCtrl::gDp;
    initStreamTest();
    const auto mode = DpCtrl::makeCeaMode(16);
    assert(tb710fu_dp_dpu_start(&mode, 0x26000000u, 7680, true));
    Tb710fuDpPresentation present = {};
    present.reset();
    present.shown = 0;
    assert(!present.submit(1, 0u, 7680, 1920, 1080, false, 1u, true));
    assert(present.shown == 0 && present.pending == -1 && !DpScanout::gScanout.liveFlips);
    assert(present.submit(1, 0x20000000u, 7680, 1920, 1080, false, 2u, true));
    assert(!present.latch(false));
    bus.stalledFlush = true;
    IODelay(17000);
    assert(mmio32(intf + 0xac) != present.frame && !present.latch(true));
    bus.stalledFlush = false;
    assert(present.shown == 0 && present.pending == 1);
    IODelay(17000);
    assert(present.latch(true));
    assert(present.shown == 1 && present.pending == -1);
    mmio32(intf + 0xac) = 0xffffffffu;
    assert(present.submit(-1, 0x26000000u, 7680, 1920, 1080, true, 3u, false));
    IODelay(17000);
    assert(mmio32(intf + 0xac) == 0u && present.latch(true));
    assert(present.shown == -1 && present.pending == -1);

    // Exercise the actual worker body and sysctl handlers. A real OUT must
    // precede retrain, no native IN for TPG, and no callback under gDp.lock.
    int events = 0;
    auto cb = [](bool plug, void *ctx) {
        assert(DpCtrl::gDp.lock->locked == 0);
        int &history = *static_cast<int *>(ctx);
        history = history * 10 + (plug ? 1 : 2);
        if (!plug) {
            assert(DpPhy::gPhy.linkClkOn && DpPhy::gPhy.pixelClkOn);
            assert(tb710fu_dp_dpu_stop());
        } else if (DpCtrl::gDp.stage == 4) {
            const auto m = DpCtrl::gDp.activeMode;
            assert(tb710fu_dp_dpu_start(&m, 0x26000000u, m.h_active * 4u, true));
        }
    };
    tb710fu_dp_set_hotplug_cb(cb, &events, nullptr, nullptr);
    assert(events == 1);
    int cmd = 1;
    sysctl_req req{&cmd};
    bus.train = true;
    assert(!DpCtrl::dpBistSysctl(nullptr, nullptr, 0, &req));
    DpCtrl::processWork();
    assert(events == 12 && d.bistActive && !DpScanout::isActive() && !tb710fu_dp_is_connected());
    cmd = 2;
    assert(!DpCtrl::dpModeSysctl(nullptr, nullptr, 0, &req));
    DpCtrl::processWork();
    assert(events == 12 && d.bistActive && d.activeMode.v_active == 720);
    cmd = 0;
    assert(!DpCtrl::dpBistSysctl(nullptr, nullptr, 0, &req));
    DpCtrl::processWork();
    assert(events == 121 && !d.bistActive && d.stage == 5 && DpScanout::isActive());
    tb710fu_dp_stream_fault(-131);
    assert(d.workPending && !tb710fu_dp_is_connected());
    DpCtrl::processWork();
    assert(events == 1212 && d.stage < 0 && d.lastErr == -131 && !DpPhy::gPhy.linkClkOn);
    cmd = 1;
    assert(!DpCtrl::dpRetrainSysctl(nullptr, nullptr, 0, &req));
    DpCtrl::processWork();
    assert(events == 12121 && d.stage == 5 && !d.faultHold);
    cmd = 4;
    assert(!DpCtrl::dpModeSysctl(nullptr, nullptr, 0, &req));
    DpCtrl::processWork();
    assert(events == 121212 && d.stage == 0 && !DpScanout::isActive() && !DpPhy::gPhy.linkClkOn);
    cmd = 5;
    assert(DpCtrl::dpModeSysctl(nullptr, nullptr, 0, &req) == 22 && !d.workPending);
    assert(!DpCtrl::isTmdsPort(1) && DpCtrl::isTmdsPort(2) && DpCtrl::isTmdsPort(3));
    tb710fu_dp_clear_hotplug_cb(&events);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testSubmissionAndWork (reject, flush, latch, wrap, TPG, replug, retry, off)\n");
}

static void testFittedDesktop() {
    // A scaled 1080p desktop must fill *both* halves of a 4K HDMI timing.
    const Tb710fuDpImage src = {1920, 1080, 7680, 1920ull * 1080 * 4};
    const Tb710fuDpImage dst = {3840, 2160, 15360, 3840ull * 2160 * 4};
    std::vector<uint32_t> in(src.length / 4), out(dst.length / 4);
    for (uint32_t i = 0; i < in.size(); ++i) in[i] = i | 0xff000000u;
    assert(tb710fuDpFitImage(out.data(), dst, in.data(), src, nullptr));
    for (uint32_t y = 0; y < dst.height; ++y)
        for (uint32_t x = 0; x < dst.width; ++x)
            assert(out[y * dst.width + x] == in[(y / 2) * src.width + x / 2]);
    // Compare both axes against exact pixel-centre selection; guard row padding.
    for (const unsigned w : {2u, 3u, 4u, 5u, 8u, 13u, 16u}) {
        for (const unsigned n : {1u, 3u, 4u, 5u, 7u, 15u}) {
            std::vector<uint32_t> grid((n + 1) * n, 0xdeadc0deu);
            const Tb710fuDpImage square = {w, w, w * 4, w * w * 4};
            const Tb710fuDpImage fitted = {n, n, (n + 1) * 4, grid.size() * 4};
            assert(tb710fuDpFitImage(grid.data(), fitted, in.data(), square, nullptr));
            for (uint32_t y = 0; y < n; ++y) {
                const auto sy = (2 * y + 1) * w / (2 * n);
                for (uint32_t x = 0; x < n; ++x) {
                    const auto sx = (2 * x + 1) * w / (2 * n);
                    assert(grid[y * (n + 1) + x] == in[sy * w + sx]);
                }
                assert(grid[y * (n + 1) + n] == 0xdeadc0deu);
            }
        }
    }
    // Independent centre sampling over 3:2 and 4:3 active rectangles. Each
    // row has guard words. Include odd pillarboxing and a short last row.
    for (const unsigned srcW : {2u, 3u, 12u, 1920u, 2560u}) {
        const unsigned w = srcW % 3u ? srcW * 3u / 2u : srcW * 4u / 3u;
        for (const unsigned pad : {0u, 3u}) {
            constexpr unsigned srcH = 6;
            const unsigned h = srcH * w / srcW;
            const unsigned dw = w + pad, stride = dw + 1;
            const Tb710fuDpImage source{srcW, srcH, srcW * 4u, uint64_t(srcW) * srcH * 4u};
            const Tb710fuDpImage target{dw, h, stride * 4u, uint64_t(stride * h - 1u) * 4u};
            std::vector<uint32_t> guarded(stride * h, 0xdeadc0deu);
            if (dw > 3840u) {
                assert(!tb710fuDpFitImage(guarded.data(), target, in.data(), source, nullptr));
                for (auto pixel : guarded) assert(pixel == 0xdeadc0deu);
                continue;
            }
            assert(tb710fuDpFitImage(guarded.data(), target, in.data(), source, nullptr));
            for (unsigned y = 0; y < h; ++y) {
                const unsigned sy = (2u * y + 1u) * srcH / (2u * h);
                for (unsigned x = 0; x < dw; ++x) {
                    const unsigned dx = x - pad / 2u;
                    const unsigned sx = dx < w ? (2u * dx + 1u) * srcW / (2u * w) : 0u;
                    assert(guarded[y * stride + x] == (dx < w ? in[sy * srcW + sx] : 0xff000000u));
                }
                assert(guarded[y * stride + dw] == 0xdeadc0deu);
            }
        }
    }
    Tb710fuDpHalfTable lut;
    auto &table = lut.code;
    // Independent synthetic transition points, including a non-zero first
    // code boundary. Poison uninitialised entries before checking every word.
    uint16_t thresholds[255];
    for (unsigned i = 0; i < 255; ++i) thresholds[i] = (i + 1u) * 60u;
    memset(table, 0xa5, sizeof(table));
    lut.build(thresholds);
    for (unsigned bits = 0; bits < 65536; ++bits) {
        const unsigned v = bits / 60u;
        assert(table[bits] == (bits > 0x7c00u ? 0u : (v > 255u ? 255u : v)));
    }
    table[1] = 0xff; table[2] = 0x88;
    const uint16_t rgba[] = {1, 0x8000, 2, 1, 2, 1, 0, 1};
    const Tb710fuDpImage fp = {2, 1, 16, sizeof(rgba)};
    const Tb710fuDpImage box = {4, 4, 16, 64};
    assert(tb710fuDpFitImage(out.data(), box, rgba, fp, &lut));
    for (unsigned x = 0; x < 4; ++x) {
        assert(out[x] == 0xff000000u && out[x + 12] == 0xff000000u);
        assert(out[x + 4] == out[x + 8]);
        assert(out[x + 4] == (x < 2 ? 0xffff0088u : 0xff88ff00u));
    }
    // All half bit patterns, unaligned source and a final row with no padding.
    // Check 1:1, 2:1 and nonintegral scaling against an independent scalar oracle.
    constexpr unsigned side = 256u, pitch = side * 8u + 3u;
    const Tb710fuDpImage raw = {side, side, pitch, side * pitch - 3u};
    std::vector<uint8_t> data(raw.length + 1u, 0xadu);
    for (uint32_t x = 0; x < 32768; ++x) table[x] = uint8_t((x * 29u + 3u) >> 3);
    for (uint32_t j = 0; j < side * side; ++j) {
        uint16_t v[] = {uint16_t(j), uint16_t(~j), uint16_t(j ^ 0x7c00u), uint16_t(j * 5u)};
        memcpy(data.data() + 1u + (j / side) * pitch + (j % side) * 8u, v, sizeof(v));
    }
    for (const unsigned n : {256u, 512u, 384u, 385u, 193u}) {
        std::vector<uint32_t> pixels((n + 1u) * n, 0xbad0c0deu);
        Tb710fuDpImage to{n, n, (n + 1u) * 4u, (pixels.size() - 1u) * 4u};
        assert(tb710fuDpFitImage(pixels.data(), to, data.data() + 1u, raw, &lut));
        for (unsigned y = 0; y < n; ++y) {
            const auto sy = (2u * y + 1u) * side / (2u * n);
            for (unsigned x = 0; x < n; ++x) {
                const unsigned j = sy * side + (2u * x + 1u) * side / (2u * n);
                auto code = [&table](uint16_t c) -> uint32_t { return c < 32768u ? table[c] : 0u; };
                const auto expected = 0xff000000u | code(j) << 16 | code(~j) << 8 | code(j ^ 0x7c00u);
                assert(pixels[y * (n + 1u) + x] == expected);
            }
            assert(pixels[y * (n + 1u) + n] == 0xbad0c0deu);
        }
    }
    // Force the 3 -> 4 path on unaligned RGhA with odd top/bottom margins.
    const Tb710fuDpImage wide{255u, 3u, pitch, 2u * pitch + 255u * 8u};
    const Tb710fuDpImage framed{340u, 7u, 341u * 4u, (341u * 7u - 1u) * 4u};
    std::vector<uint32_t> fit(341u * 7u, 0xbad0c0deu);
    assert(tb710fuDpFitImage(fit.data(), framed, data.data() + 1u, wide, &lut));
    for (unsigned y = 0; y < 7; ++y) {
        for (unsigned x = 0; x < 340; ++x) {
            uint32_t expected = 0xff000000u;
            if (y >= 1 && y <= 4) {
                const auto j = (2 * (y - 1) + 1) * 3 / 8 * side + (2 * x + 1) * 255 / 680;
                expected |= uint32_t(table[j]) << 16 | table[j ^ 0x7c00u];
            }
            assert(fit[y * 341u + x] == expected);
        }
        assert(fit[y * 341u + 340u] == 0xbad0c0deu);
    }
    // Check reductions, centre ties and odd tails with a padded unaligned input.
    // Keep the reference division independent of the production stepping code.
    const unsigned sizes[][2] = {{3840, 2560}, {3840, 1920},
                                  {2560, 1920}, {3839, 3840}, {3840, 3839}, {3200, 1728},
                                  {2047, 1371}, {1365, 911}, {2048, 409}, {37, 11}, {13, 1}};
    for (const auto &dims : sizes) {
        const unsigned sw = dims[0], dw = dims[1], sh = 13;
        const unsigned dh = (dw * sh + sw - 1) / sw, rows = dw * sh / sw;
        for (const unsigned bpp : {4u, 8u}) {
            const unsigned srcPitch = sw * bpp + 1u;
            std::vector<uint8_t> image(srcPitch * sh, 0x35);
            const Tb710fuDpImage from{sw, sh, srcPitch, image.size() - 1};
            const Tb710fuDpImage dest{dw, dh, (dw + 1) * 4, (dw + 1) * dh * 4ull};
            std::vector<uint32_t> check((dw + 1) * dh, 0xdecafbadu);
            for (unsigned j = 0; j < image.size(); ++j) image[j] = uint8_t(j * 109 + (j >> 7));
            assert(tb710fuDpFitImage(check.data(), dest, image.data() + 1, from, bpp == 8 ? &lut : nullptr));
            for (unsigned y = 0; y < dh; ++y) {
                for (unsigned x = 0; x < dw; ++x) {
                    uint32_t expected = 0xff000000u;
                    if (y < rows) {
                        const auto *srcPixel = image.data() + 1 + srcPitch * ((2 * y + 1) * sh / (2 * rows))
                                             + bpp * ((2 * x + 1) * sw / (2 * dw));
                        if (bpp == 4) memcpy(&expected, srcPixel, 4);
                        else {
                            uint16_t rgb[3];
                            memcpy(rgb, srcPixel, sizeof(rgb));
                            for (unsigned c = 0; c < 3; ++c)
                                if (rgb[c] < 0x8000u) expected |= uint32_t(table[rgb[c]]) << (16 - 8 * c);
                        }
                    }
                    assert(check[y * (dw + 1) + x] == expected);
                }
                assert(check[y * (dw + 1) + dw] == 0xdecafbadu);
            }
        }
    }
    auto shortFrame = fp;
    --shortFrame.length;
    assert(!tb710fuDpFitImage(out.data(), box, rgba, shortFrame, &lut));
    assert(!tb710fuDpFitImage(out.data(), {4, 4, 12, 64}, rgba, fp, &lut));
    assert(!tb710fuDpFitImage(out.data(), {4, 4, 16, 63}, rgba, fp, &lut));
    assert(!tb710fuDpFitImage(out.data(), box, nullptr, fp, &lut));
    printf("[PASS] testFittedDesktop (1080p -> 4K, odd ratios, FP16, margins, padding and bounds)\n");
}

static void testRouteTransitions() {
    using namespace Wire;
    constexpr uint64_t base = 0x0ae01000ull, ctl = base + 0x19000, merge = base + 0x50000;
    constexpr uint64_t right = base + 0x2e000, lm5 = base + 0x49000;
    auto start = [](const Tb710fuDpTiming &m) {
        bus.frameUs = (tb710fuDpCadence(m).periodNs + 999u) / 1000u;
        return tb710fu_dp_dpu_start(&m, 0x26000000u, m.h_active * 4u, true);
    };
    const auto uhd = DpCtrl::makeCeaMode(95), hd = DpCtrl::makeCeaMode(16);
    const Tb710fuDpTiming qhd = {241700u,2560,160,48,32,1440,41,3,5,60,0,1,1,0};
    for (const auto &next : {hd, qhd, DpCtrl::makeCeaMode(63)}) {
        initStreamTest();
        bus.train = DpCtrl::gDp.isBranchConverter = true;
        assert(start(uhd) && bus.latchedMerge == 3 && bus.latchedRight == 0x80000000u);
        assert(tb710fu_dp_dpu_stop());
        assert(start(next));
        assert(!bus.latchedMerge && !bus.latchedRight);
        assert(!mmio32(ctl + 0xcc) && !mmio32(ctl + 0xe4) && !mmio32(merge + 4));
        assert(mmio32(base + 0x48004) == ((uint32_t(next.v_active) << 16) | next.h_active));
        assert(start(uhd) && bus.latchedMerge == 3 && bus.latchedRight == 0x80000000u);
        assert(mmio32(right + 8) == 1920u && mmio32(right + 0x10) == 1920u);
        assert(mmio32(ctl + 0xc8) == 0x22u && mmio32(ctl + 0xcc) == 0x22u);
        assert(mmio32(lm5 + 4) == 0x08700780u);
        assert(!tb710fu_dp_dpu_flip(0x20000000, 7680, 1920, 1080, false, nullptr, true));
        assert(tb710fu_dp_dpu_stop());
    }
    for (uint32_t mask : {1u << 23, 1u << 30, 1u << 31, 1u << 20, 1u << 14}) {
        initStreamTest();
        bus.holdMask = mask;
        assert(!start(uhd) && !bus.pulses && !DpCtrl::gDp.firstFrame);
        bus.holdMask = 0;
        assert(tb710fu_dp_dpu_stop());
    }
    // A right-side fault must not retire either IOSurface. Replay at most
    // once and require a new hardware frame, without retraining the link.
    initStreamTest();
    bus.train = true;
    assert(start(uhd));
    auto &d = DpCtrl::gDp;
    assert(!tb710fu_dp_dpu_confirm(&hd, nullptr));
    const auto seq = d.trainingAttempts;
    // Even a geometrically valid solid-fill scan is not a desktop latch.
    assert(!tb710fu_dp_dpu_confirm(&uhd, nullptr));
    mmio32(ctl + 0xcc) = 0;
    assert(!tb710fu_dp_dpu_confirm(&uhd, nullptr) && mmio32(ctl + 0xcc) == 0x22u);
    assert(d.trainingAttempts == seq);
    bus.frameUs = 0;
    assert(!tb710fu_dp_dpu_confirm(&uhd, nullptr));
    bus.frameUs = 33333;
    uint32_t submitted = 0;
    assert(tb710fu_dp_dpu_flip(0x20000000, 15360, 3840, 2160, false, &submitted, true));
    IODelay(35000);
    mmio32(ctl + 0xcc) = 0;
    assert(!tb710fu_dp_dpu_latched_after(submitted, true));
    assert(mmio32(ctl + 0xcc) == 0x22 && !tb710fu_dp_dpu_latched_after(submitted, true));
    IODelay(35000);
    assert(tb710fu_dp_dpu_latched_after(submitted, true) && d.trainingAttempts == seq);
    assert(tb710fu_dp_dpu_confirm(&uhd, nullptr));
    mmio32(right + 0x10) = 37;
    assert(!tb710fu_dp_dpu_latched_after(submitted, true));
    assert(mmio32(right + 0x10) == 1920u && mmio32(ctl + 0xc8) == 0x22u);
    IODelay(35000);
    assert(tb710fu_dp_dpu_latched_after(submitted, true));
    mmio32(right + 8) = 0;
    assert(!tb710fu_dp_dpu_latched_after(submitted, true));
    IODelay(35000);
    mmio32(right + 8) = 0;
    assert(!tb710fu_dp_dpu_latched_after(submitted, true) && !mmio32(ctl + 0x18));
    assert(tb710fu_dp_dpu_stop());
    initStreamTest();
    bus.train = true;
    assert(start(hd));
    assert(tb710fu_dp_dpu_flip(0x20000000, 7680, 1920, 1080, false, nullptr, true));
    IODelay(20000);
    bus.dropEventPulse = bus.pulses + 1u;
    assert(!start(uhd));
    assert(d.stage == 5 && d.activeMode.h_active == 1920 && DpScanout::isActive());
    assert(DpScanout::gScanout.curIova == 0x20000000 && !DpScanout::gScanout.solid);
    assert(!bus.latchedMerge && !bus.latchedRight && bus.pulses == bus.dropEventPulse + 1u);
    assert(d.rollbacks == 1u && d.rollbackReason < 0 && tb710fu_dp_dpu_confirm(&hd, nullptr));
    assert(!tb710fu_dp_dpu_confirm(&uhd, nullptr));
    bus.noEvent = true;
    const unsigned attempts = d.streamAttempt;
    assert(!start(uhd) && d.streamAttempt == attempts + 2u && !DpScanout::isActive());
    assert(!tb710fu_dp_dpu_confirm(&hd, nullptr) && d.rollbacks == 1u);
    assert(tb710fu_dp_dpu_stop());
    IOLockFree(DpCtrl::gDp.lock); DpCtrl::gDp.lock = nullptr;
    printf("[PASS] testRouteTransitions (live 4K -> HD/QHD -> 4K, full commit, partial inputs)\n");
}

static void testEarlyLatch() {
    using namespace Wire;
    constexpr uint64_t ctl = 0x0ae01000ull + 0x19000u;
    initStreamTest();
    const auto mode = DpCtrl::makeCeaMode(95);
    bus.train = true;
    bus.frameUs = 33333;
    assert(tb710fu_dp_dpu_start(&mode, 0x26000000, 15360, true));
    auto &s = DpScanout::gScanout;
    Tb710fuDpPresentation p = {};
    p.reset(); p.shown = 0;
    assert(p.submit(1, 0x20000000, 15360, 3840, 2160, false, 100, true));
    const unsigned repairs = s.repairs;
    bus.delayUs = 0;
    IODelay(2000);  // CTL has cleared but INTF0 has not advanced
    assert(!mmio32(ctl + 0x18) && mmio32(intf + 0xac) == p.frame);
    mmio32(ctl + 0xcc) = 0;  // transient shadow on the right
    for (unsigned i = 0; i < 20; ++i) {
        assert(!p.latch(false));
        assert(p.pins(0) && p.pins(1) && s.repairs == repairs);
        IODelay(1500);
    }
    // A stalled counter still gets a bounded repair once a full period elapsed.
    mmio32(intf) = 0;
    assert(!p.latch(true));
    assert(s.repairs == repairs + 1 && (mmio32(intf) & 1u) && mmio32(ctl + 0xcc) == 0x22);
    assert(p.pins(0) && p.pins(1));
    IODelay(34000);
    assert(p.latch(true));
    assert(!p.pins(0) && p.pins(1) && s.repairs == repairs + 1);
    assert(tb710fu_dp_dpu_stop());
    IOLockFree(DpCtrl::gDp.lock); DpCtrl::gDp.lock = nullptr;
    printf("[PASS] testEarlyLatch (same frame, pinned pair, stopped counter, right replay)\n");
}

static void testDiagnosticAux() {
    using namespace Wire;
    initStreamTest();
    auto &d = DpCtrl::gDp;
    auto query = []() {
        sysctl_req req{};
        const unsigned count = bus.diagReads;
        assert(!DpCtrl::dpDiagSysctl(nullptr, nullptr, 0, &req));
        assert(!DpCtrlLockHeldForTest());
        return bus.diagReads - count;
    };
    bus.diag = true;
    d.dpcd[0] = 0x14; d.dpcd[5] = 0x15; d.dpcd[14] = 0x03;
    assert(query() == 3u); // downstream capability and training interval already in DPCD
    assert(lastSysctl.find("ds=15.00.00.00 ri=03 pwr=01") != std::string::npos);
    assert(lastSysctl.find("post=07.07.07.") != std::string::npos);
    assert(lastSysctl.find("auxdiag=(valid=f rc=0)") != std::string::npos);
    // Never reuse sink status or power, even on back-to-back sysctl queries.
    bus.post = 0x36;
    assert(query() == 3u && lastSysctl.find("post=36.36.36.") != std::string::npos);
    ++d.altNotifyCount; // HPD IRQ without retraining: old capability epoch
    assert(query() == 4u && lastSysctl.find("ds=22.22.22.22 ri=22") != std::string::npos);
    d.retrainReq = true;
    assert(query() == 0u);
    d.retrainReq = false;
    d.hpdState = 0;
    assert(query() == 0u);
    d.hpdState = 1;
    bus.fault = 1u << 9;
    assert(query() == 1u && lastSysctl.find("auxdiag=(valid=0 rc=-60)") != std::string::npos);
    bus.fault = 1u << 12;
    assert(query() == 2u && lastSysctl.find("auxdiag=(valid=0 rc=-11)") != std::string::npos);
    // Do not change the retry contract of functional link training.
    uint8_t st[6] = {};
    unsigned n = bus.diagReads;
    assert(DpCtrl::auxDpcdRead(0x202, st, sizeof(st)) == -11 && bus.diagReads == n + 7);
    bus.fault = 0;
    assert(query() == 4u && lastSysctl.find("auxdiag=(valid=f rc=0)") != std::string::npos);
    DpPhy::gPhy.linkClkOn = false;
    assert(!query() && lastSysctl.find("idle stage=") == 0);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testDiagnosticAux (3 live reads, epoch guard, first failure, independent training retries)\n");
}

static void testFirstDesktop() {
    using namespace Wire;
    const auto hd = DpCtrl::makeCeaMode(16), uhd = DpCtrl::makeCeaMode(95);
    initStreamTest();
    auto &d = DpCtrl::gDp;
    auto &s = DpScanout::gScanout;
    bus.train = d.isBranchConverter = true;
    auto start = [&] {
        assert(tb710fu_dp_dpu_start(&hd, 0x26000000, 7680, true));
        assert(d.firstFrame && !d.surfacePending && !d.desktopLatched && !d.desktopRetry);
        return tb710fu_dp_dpu_waiting(&hd);
    };
    d.streamAttempt = ~0u;
    const auto first = start();
    bool scanning = true;
    assert(first && !tb710fu_dp_dpu_confirm(&uhd, &scanning) && !scanning);
    assert(!tb710fu_dp_dpu_confirm(&hd, &scanning) && scanning);
    assert(!tb710fu_dp_dpu_reannounce(&uhd, first) && !tb710fu_dp_dpu_reannounce(&hd, 0));
    assert(!tb710fu_dp_dpu_waiting(&uhd));
    // A flip count, even a nonblack background fill in scratch, is not an IOSurface.
    Tb710fuDpPresentation p = {};
    p.reset();
    auto submit = [&](bool black, bool surface) {
        assert(p.submit(1, 0x20000000, 7680, 1920, 1080, black, 100, surface));
        assert(!p.latch(false));
        IODelay(bus.frameUs + 1u);
    };
    for (bool black : {true, false}) {
        submit(black, false);
        assert(p.latch(true) && !d.desktopLatched && s.firstContent);
        assert(tb710fu_dp_dpu_waiting(&hd) == first);
    }
    int pattern = 2;
    sysctl_req req{&pattern};
    assert(!DpCtrl::dpPatternSysctl(nullptr, nullptr, 0, &req));
    submit(false, true);
    assert(p.latch(true) && !d.desktopLatched && s.firstContent);
    assert(!tb710fu_dp_dpu_waiting(&hd) && !tb710fu_dp_dpu_reannounce(&hd, first));
    assert(tb710fu_dp_dpu_stop() && !tb710fu_dp_dpu_reannounce(&hd, first));
    const auto next = start();
    assert(next && next != first && !tb710fu_dp_dpu_reannounce(&hd, first));
    for (auto flag : {&d.retrainReq, &d.bistWanted, &d.workPending}) {
        *flag = true;
        assert(!tb710fu_dp_dpu_waiting(&hd) && !tb710fu_dp_dpu_reannounce(&hd, next));
        *flag = false;
    }
    d.faultHold = -131;
    assert(!tb710fu_dp_dpu_reannounce(&hd, next));
    d.faultHold = 0;
    d.hpdState = 0;
    assert(!tb710fu_dp_dpu_reannounce(&hd, next) && !tb710fu_dp_dpu_confirm(&hd, &scanning) && !scanning);
    d.hpdState = 1;
    DpPhy::gPhy.pixelClkOn = false;
    assert(!tb710fu_dp_dpu_reannounce(&hd, next));
    DpPhy::gPhy.pixelClkOn = true;
    const auto attempts = d.trainingAttempts, pulses = bus.pulses;
    assert(tb710fu_dp_dpu_reannounce(&hd, next) && d.desktopRetry);
    assert(!tb710fu_dp_dpu_reannounce(&hd, next) && !tb710fu_dp_dpu_waiting(&hd));
    assert(d.trainingAttempts == attempts && bus.pulses == pulses && d.streamAttempt == next);
    const auto live = start();
    submit(false, true);
    assert(d.surfacePending && !d.desktopLatched && !s.firstContent && !tb710fu_dp_dpu_reannounce(&hd, live));
    mmio32(dp + 0x1040) &= ~1u;
    assert(!p.latch(true) && d.surfacePending && !d.desktopLatched);
    IODelay(bus.frameUs + 1u);
    assert(p.latch(true) && !d.surfacePending && d.desktopLatched);
    assert(tb710fu_dp_dpu_confirm(&hd, &scanning) && scanning && !tb710fu_dp_dpu_reannounce(&hd, live));
    assert(tb710fu_dp_dpu_stop() && !d.desktopLatched && !tb710fu_dp_dpu_waiting(&hd));
    // A failed switch can also restore a staging buffer, not a desktop.
    const auto staging = start();
    bus.dropEventPulse = bus.pulses + 1;
    assert(!tb710fu_dp_dpu_start(&uhd, 0x26000000, 15360, true) && d.rollbacks == 1);
    assert(!tb710fu_dp_dpu_confirm(&hd, &scanning) && scanning && s.firstContent);
    assert(tb710fu_dp_dpu_waiting(&hd) && !tb710fu_dp_dpu_reannounce(&hd, staging));
    submit(false, true);
    assert(p.latch(true) && d.desktopLatched);
    d.hpdState = 0;
    assert(DpCtrl::finishDisconnectHardwareLocked());
    assert(!d.desktopLatched && !d.currentSurface && !d.surfacePending && !d.desktopRetry);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testFirstDesktop (staging, fills, source, link, stale tickets and one retry)\n");
}

static void testIntfPowerHistory() {
    using namespace Wire;
    // Independent TOP0 bits: INTF0 underrun, INTF0 vsync, INTF1 vsync, foreign.
    constexpr unsigned u = 1u << 24, v = 1u << 25, panel = 1u << 27, other = 8;
    top0 = {};
    assert(top0.service(~0u, panel | other) == 0);
    assert(top0.service(v, u) == 0 && top0.service(u, v) == 0);
    assert(top0.service(~0u, u | other) == u && !top0.blanks && top0.underruns == 1);
    assert(top0.service(~0u, u | v | panel) == (u | v) && top0.blanks == 1 && top0.underruns == 2);
    assert(top0.service(~0u, v) == v && top0.blanks == 2 && top0.underruns == 2);
    initStreamTest();
    auto &d = DpCtrl::gDp;
    const auto m = DpCtrl::makeCeaMode(16);
    bus.train = true;
    auto begin = [&] { return tb710fu_dp_dpu_start(&m, 0x26000000u, 7680, true); };
    auto last = [&]() -> const DpCtrl::PowerSample & {
        return d.power[(d.powerNext + DpCtrl::kPowerDepth - 1) % DpCtrl::kPowerDepth];
    };
    tb710fu_dp_note_power("not-started");
    assert(!d.powerCount);
    top0.underruns = 0xffffffffu;
    assert(begin() && last().live && last().armed && !last().underruns);
    const unsigned stream = d.streamAttempt, trains = d.trainingAttempts, pulses = bus.pulses;
    const unsigned aux = bus.reads205, delays = bus.delayUs;
    top0.service(u, u);
    mmio32(dp + 0x1040) = 0x801;
    tb710fu_dp_note_power("ext-verify");
    assert(last().underruns == 1 && last().ml == 0x801 && last().hctl == 0x044b008c);
    assert(last().stream == stream && !last().desktop && last().timing == 1 && last().frame);
    IOLockLock(d.lock);
    tb710fu_dp_note_power("contended");
    assert(d.powerMissed == 1 && d.lock->locked == 1 && d.powerCount == 2);
    IOLockUnlock(d.lock);
    // Poison the DP mapping: no live reads when clocks disappear or OUT wins.
    auto *va = d.dp.va;
    d.dp.va = nullptr;
    DpPhy::gPhy.pixelClkOn = false;
    tb710fu_dp_note_power("clock-off");
    assert(!last().live && !last().ml && !last().frame && !last().pixel);
    DpPhy::gPhy.pixelClkOn = true;
    d.retrainReq = true;
    tb710fu_dp_note_power("retrain");
    assert(!last().live && !last().ml);
    d.retrainReq = false;
    d.hpdState = 0;
    tb710fu_dp_note_power("unplug");
    assert(d.powerCount == 4 && bus.reads205 == aux && bus.delayUs == delays);
    d.hpdState = 1; d.dp.va = va;
    assert(d.streamAttempt == stream && d.trainingAttempts == trains && bus.pulses == pulses);
    uint32_t frame;
    assert(tb710fu_dp_dpu_flip(0x20000000, 7680, 1920, 1080, false, &frame, true));
    IODelay(18000);
    assert(tb710fu_dp_dpu_latched_after(frame, true) && last().desktop);
    assert(!std::strcmp(last().event, "desktop"));
    assert(tb710fu_dp_dpu_stop() && !gExtVblankEnabled);
    assert(tb710fu_dp_set_sink_power(false) && !last().live && !last().armed);
    assert(tb710fu_dp_set_sink_power(true) && begin());
    assert(d.streamAttempt != stream && !last().underruns && last().armed);
    sysctl_req req{};
    assert(!DpCtrl::dpPowerSysctl(nullptr, nullptr, 0, &req));
    assert(lastSysctl.find("event=D3 ") < lastSysctl.find("event=D0 ") &&
           lastSysctl.find("event=D0 ") < lastSysctl.rfind("event=video "));
    for (unsigned i = 0; i < DpCtrl::kPowerDepth; ++i) {
        top0.service(u, u);
        tb710fu_dp_note_power(i == 0 ? "blank-off" : "wrangler-up");
    }
    assert(DpCtrl::finishDisconnectHardwareLocked());
    d.dp.va = nullptr;
    assert(!DpCtrl::dpPowerSysctl(nullptr, nullptr, 0, &req));
    assert(lastSysctl.find("count=16 missed=1") == 0 && lastSysctl.find("event=video") == std::string::npos);
    assert(lastSysctl.find("blank-off") < lastSysctl.find("wrangler-up") && lastSysctl.find("underruns=16 ") != std::string::npos);
    d.dp.va = va;
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testIntfPowerHistory (TOP0 ownership, wrap, stream epochs, gated reads and D3/D0)\n");
}

static void testTransferAndPorch() {
    using namespace Wire;
    const auto hd = DpCtrl::makeCeaMode(16), uhd = DpCtrl::makeCeaMode(95);
    const Tb710fuDpTiming qhd = {241700,2560,160,48,32,1440,41,3,5,60,0,1,1,0};
    DpTu::Registers tu = {};
    for (unsigned lanes : {1u, 2u, 4u}) for (unsigned rate : {1620u, 2700u, 5400u, 8100u}) {
        for (auto m : {DpCtrl::makeCeaMode(1), hd, qhd, uhd}) {
            if (m.pixel_clock_khz * 3u > lanes * rate * 95u) continue;
            assert(DpTu::calculate(m, lanes, rate, tu));
            const unsigned size = tu.tu + 1, upper = tu.boundary & 0xffff, delay = tu.boundary >> 16;
            const unsigned high = tu.boundary2 ? (tu.boundary2 >> 16) & 15 : 1;
            const unsigned low = tu.boundary2 >> 20;
            assert(size >= 32 && size <= 64 && upper && upper <= size && delay <= 1023);
            assert(!tu.boundary2 || (high && low && low <= 15 && (tu.boundary2 & 65535) == upper * 2 - 1));
            assert(uint64_t(upper * (high + low) - low) * lanes * rate * 100 >=
                   uint64_t(size) * (high + low) * 3u * m.pixel_clock_khz);
            assert(uint64_t(delay) * m.pixel_clock_khz <= uint64_t(m.h_blank - 4) * rate * 100);
        }
    }
    assert(!DpTu::calculate(hd, 0, 5400, tu) && !DpTu::calculate(hd, 3, 5400, tu));
    assert(!DpTu::calculate(hd, 2, 0, tu) && !DpTu::calculate(uhd, 1, 2700, tu));
    auto invalid = hd;
    invalid.pixel_clock_khz = 0;
    assert(!DpTu::calculate(invalid, 2, 5400, tu));
    invalid = hd; invalid.h_blank = 6; invalid.h_front_porch = invalid.h_sync_width = 2;
    assert(!DpTu::calculate(invalid, 2, 5400, tu));

    initStreamTest();
    auto &d = DpCtrl::gDp;
    bus.train = true;
    assert(!DpCtrl::programStreamLocked(invalid, false, false) && d.lastErr == -128 && !bus.pulses);
    assert(!mmio32(dp + 0x104c) && !mmio32(intf));
    initStreamTest();
    bus.train = true;
    auto set = [](int val) { sysctl_req req{&val}; return DpCtrl::dpPorchSysctl(nullptr, nullptr, 0, &req); };
    auto start = [&](const Tb710fuDpTiming &m) { return tb710fu_dp_dpu_start(&m, 0x26000000u, m.h_active * 4, true); };
    assert(set(-1) == 22 && set(2) == 22 && !d.legacyPorch);
    assert(start(hd) && mmio32(intf + 0x1c) == 0xc1e8);
    const unsigned stream = d.streamAttempt, trains = d.trainingAttempts;
    assert(!set(1) && d.legacyPorch && !DpScanout::gScanout.legacyPorch);
    assert(!d.workPending && !d.retrainReq && d.streamAttempt == stream && d.trainingAttempts == trains);
    assert(mmio32(intf + 0x1c) == 0xc1e8 && start(hd));
    assert(mmio32(intf + 0x1c) == 0xb08c && mmio32(intf + 0x24) == 0x12d09f);
    assert(mmio32(intf + 0x3c) == 0x041f0060 && mmio32(dp + 0x104c) == 31);
    assert(!set(0));
    bus.dropEventPulse = bus.pulses + 1;
    assert(!start(uhd) && d.rollbacks == 1 && DpScanout::gScanout.legacyPorch);
    assert(mmio32(intf + 0x1c) == 0xb08c && !d.legacyPorch);
    assert(start(hd) && mmio32(intf + 0x1c) == 0xc1e8);
    assert(DpCtrl::finishDisconnectHardwareLocked());
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testTransferAndPorch (link budgets, staging, failed start and exact rollback)\n");
}

static void testSameStreamLayout() {
    using namespace Wire;
    constexpr uint64_t base = 0x0ae01000ull, ctl = base + 0x19000u;
    constexpr uint64_t dma4 = base + 0x2c000u, dma5 = base + 0x2e000u;
    constexpr uint64_t lm5 = base + 0x49000u, merge = base + 0x50004u;
    const Tb710fuDpTiming qhd = {241700u,2560,160,48,32,1440,41,3,5,60,0,1,1,0};
    const auto uhd = DpCtrl::makeCeaMode(95), hd = DpCtrl::makeCeaMode(16);
    initStreamTest();
    auto &d = DpCtrl::gDp;
    auto &s = DpScanout::gScanout;
    bus.train = d.isBranchConverter = true;
    auto set = [](int value) {
        sysctl_req q{&value};
        return DpCtrl::dpLayoutSysctl(nullptr, nullptr, 0, &q);
    };
    auto start = [&](const Tb710fuDpTiming &m) {
        bus.frameUs = (tb710fuDpCadence(m).periodNs + 999u) / 1000u;
        assert(tb710fu_dp_dpu_start(&m, 0x26000000, m.h_active * 4, true));
    };
    uint32_t frame = 0;
    auto flip = [&](const Tb710fuDpTiming &m, bool blank = false) {
        assert(tb710fu_dp_dpu_flip(0x20000000, m.h_active * 4, m.h_active, m.v_active, blank, &frame, !blank));
        IODelay(bus.frameUs + 1u);
        assert(tb710fu_dp_dpu_latched_after(frame, true));
    };
    assert(set(2) == 16);
    start(qhd);
    const auto trains = d.trainingAttempts, stream = d.streamAttempt;
    const auto pulses = bus.pulses;
    assert(!s.dual && set(4) == 22 && set(-1) == 22);
    assert(set(2) == 0 && !s.dual);
    flip(qhd, true);
    assert(!s.dual && mmio32(ctl + 0xcc) == 0);
    assert(tb710fu_dp_dpu_flip(0x26000000, 10240, 2560, 1440, false, &frame, false));
    IODelay(bus.frameUs + 1u);
    assert(tb710fu_dp_dpu_latched_after(frame, true) && !s.dual && s.firstContent);
    assert(s.requestedLayout == DpScanout::Shared && !d.desktopLatched);
    // Another CTL acquires the right source between copyin and the swap.
    const auto other = base + 0x15000;
    mmio32(other + 0xf4) = 2;
    mmio32(other + 0xfc) = 1u << 5;
    assert(set(2) == 16);
    flip(qhd);
    assert(!s.dual && DpScanout::layout() == s.requestedLayout);
    mmio32(other + 0xfc) = 0;
    assert(!set(2));
    flip(qhd);
    assert(s.dual && mmio32(dma4 + 0x10) == 0 && mmio32(dma5 + 0x10) == 1280);
    assert(mmio32(ctl + 0xc8) == 0x22 && mmio32(ctl + 0xcc) == 0x22);
    assert(mmio32(lm5 + 4) == 0x05a00500 && bus.latchedMerge == 3 && mmio32(merge) == 3);
    assert(!set(3));
    flip(qhd);
    assert(s.dual && mmio32(ctl + 0xc8) == 2 && mmio32(ctl + 0xcc) == 0x20);
    assert(mmio32(dma5 + 8) == 1280 && !mmio32(dma5 + 16));
    mmio32(dma5 + 0x10) = 17;
    assert(!tb710fu_dp_dpu_latched_after(frame, true));
    IODelay(bus.frameUs + 1u);
    assert(tb710fu_dp_dpu_latched_after(frame, true) && !mmio32(dma5 + 0x10));
    assert(!set(1));
    flip(qhd);
    assert(!s.dual && !bus.latchedMerge && !bus.latchedRight && !mmio32(ctl + 0xcc));
    assert(mmio32(dma4 + 12) == 0x05a00a00 && !mmio32(merge));
    assert(d.streamAttempt == stream && d.trainingAttempts == trains && bus.pulses == pulses);
    int n = 2;
    sysctl_req stale{&n, [] { ++DpCtrl::gDp.streamAttempt; }};
    assert(DpCtrl::dpLayoutSysctl(nullptr,nullptr,0,&stale) == 16 && s.requestedLayout == DpScanout::Single);
    start(uhd);
    assert(set(1) == 22 && !set(3));
    flip(uhd);
    assert(mmio32(dma5 + 8) == 1920 && !mmio32(dma5 + 16));
    bus.dropEventPulse = bus.pulses + 1;
    assert(!tb710fu_dp_dpu_start(&qhd, 0x26000000u, 10240, true));
    assert(d.rollbacks == 1 && DpScanout::layout() == DpScanout::Local && !mmio32(dma5 + 16));
    assert(!set(0));
    flip(uhd);
    assert(mmio32(dma5 + 16) == 1920);
    start(hd);
    assert(set(2) == 22 && !s.dual);
    start(qhd);
    assert(!set(2));
    flip(qhd);
    assert(!set(1));
    assert(tb710fu_dp_dpu_flip(0x20000000, 10240, 2560, 1440, false, &frame, true));
    bus.stalledFlush = true;
    assert(!tb710fu_dp_dpu_stop() && set(2) == 16);
    assert((mmio32(ctl + 0x18) & 0x104000u) == 0x104000u);
    bus.stalledFlush = false;
    assert(tb710fu_dp_dpu_stop() && !s.dual && s.requestedLayout == DpScanout::Single);
    IOLockFree(d.lock); d.lock = nullptr;
    printf("[PASS] testSameStreamLayout (shared/local/solo, guarded commit, rollback, unplug)\n");
}

int main() {
    testDiagnosticAux();
    testIntfPowerHistory();
    testTransferAndPorch();
    testSameStreamLayout();
    testFirstDesktop();
    testEarlyLatch();
    testFittedDesktop();
    testRouteTransitions();
    testDpPhy();
    testDockTiming();
    testDockFetch();
    testDockPattern();
    testStreamGuards();
    testLinkRetrain();
    testDirectDpTraining();
    testExtendedReceiver();
    testHbr3Fallback();
    testDirectHighRefresh();
    testCompressionProbe();
    testDscProfile();
    testOtgDetach();
    testComboHandoff();
    testExclusive();
    testValidatedSwapSource();
    testDirectSlotLifetime();
    testSubmissionAndWork();
    testP276Modes();
    testTimingGuards();
    testDpScanout();
    testEdidStreamAndHotplug();
    testGopSupportStartAndExtAbiInvariants();
    releaseTestMappings();
    printf("ALL TB710FU EXTERNAL DP TESTS PASSED!\n");
    return 0;
}
