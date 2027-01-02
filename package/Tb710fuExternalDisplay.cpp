/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TB710FU (SM8650) Native macOS 27.3 External DisplayPort/HDMI Display Driver
 *
 * Registers a second genuine IOMobileFramebufferLegacy service under /arm-io/dispext0
 * with isMainDisplay() == false so WindowServer / CoreDisplay treats the external
 * USB-C DP / HDMI monitor as an independent native macOS display (extended desktop
 * or mirror, real EDID monitor name & modes, live resolution/refresh switching).
 *
 * Hardware ownership (strictly disjoint from the 4-pipe internal panel):
 *   - DPU 10.0: CTL_4 + DMA4(/DMA5) + LM_4(/LM_5) + PP_4(/PP_5) + MERGE_3D_2 + INTF_0
 *   - DPU SMMU: 8..10 direct; 11 and 13 staged frames (12 belongs to DPU test bars).
 *   - VSync IRQ: MDSS SPI 83 bit 25 (INTF_0 VSYNC), dispatched by GopDisplaySupport
 *   - Runtime vtable adoption: native_tb710fu_ext_adopt() merges 28 owned legacy slots
 *     + 6 IOService slots with the live 26C5035r IOMobileFramebufferLegacy vtable.
 */

#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "NativeHalfCodes.h"
#include "Tb710fuDpApi.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void clean_dcache64(addr64_t addr, unsigned count, int phys);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
uint64_t mach_continuous_time(void);

const OSMetaClass *native_tb710fu_legacy_parent(void);
void native_tb710fu_ext_adopt(void *object);

IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface);
uint64_t native_legacy_surface_width(OSObject *surface);
uint64_t native_legacy_surface_height(OSObject *surface);
uint64_t native_legacy_surface_stride(OSObject *surface);
uint64_t native_legacy_surface_allocation(OSObject *surface);
uint32_t native_legacy_surface_format(OSObject *surface);
uint32_t native_legacy_surface_planes(OSObject *surface);
OSObject *native_legacy_default_surface_create(OSObject *root, uint32_t width, uint32_t height);

void tb710fu_external_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_swap_info_dispatch(void *display, void *blob);
void native_legacy_hotplug_notify(void *display, uint64_t state);

OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                   uint32_t range, uint32_t eotf, uint32_t colorimetry,
                                   bool wide, const OSDictionary *primaries, const OSDictionary *gamma,
                                   const OSDictionary *matrix, const OSSet *capabilities);

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
extern volatile uint32_t native_ufs_dpu_state;
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
vm_offset_t phystokv(uint64_t pa);
boolean_t pmap_valid_address(uint64_t physical);

IOService *tb710fu_external_display_allocate(void);
void tb710fu_ext_display_stats(uint32_t out[23]);
}

class Tb710fuExternalDisplay;

namespace {

constexpr unsigned kExtSmmuSlotBase       = 8u;    /* slots 8..10: zero-copy direct BGRA scanout */
constexpr unsigned kExtDirectSlots        = 3u;
constexpr unsigned kExtScratchSlot[2]     = {11u, 13u};  // never alias DPU test bars (12)
constexpr unsigned kExtMaxPages           = 8192u; /* 32 MiB per SMMU slot (>= 3840x2160x4) */
constexpr unsigned kExtColorID            = 0x2000u;
constexpr unsigned kIOAVElementID         = 16u;
constexpr unsigned kIOAVElementScore      = 24u;
constexpr size_t   kRelbufClientsOffset   = 0x2098u;
constexpr size_t   kControllerPowerOffset = 0x21d4u;
constexpr size_t   kPanelPowerOffset      = 0x21d8u;
constexpr unsigned kSwapInfoRing          = 16u;
constexpr uint32_t kFormatBGRA            = 0x42475241u;
constexpr uint32_t kFormatBGRAWide        = 0x26424741u; /* '&BGA' */
constexpr uint32_t kFormatRGhA            = 0x52476841u;

struct ExtAsyncHelper : public IOUserClient {
    static IOReturn sendAsync(io_user_reference_t *reference, IOReturn result,
                              io_user_reference_t *args, UInt32 count, IOOptionBits options) {
        return IOUserClient::sendAsyncResult64WithOptions(reference, result, args, count, options);
    }
};

struct ExtSwapInfo {
    uint32_t swapID;
    uint32_t pad;
    uint64_t words[5];
};
static_assert(sizeof(ExtSwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");

static OSDictionary *makePoint(uint32_t x, uint32_t y) {
    OSDictionary *d = OSDictionary::withCapacity(3);
    OSNumber *nx = OSNumber::withNumber(x, 32);
    OSNumber *ny = OSNumber::withNumber(y, 32);
    if (!d || !nx || !ny || !d->setObject("X", nx) || !d->setObject("Y", ny)) {
        OSSafeReleaseNULL(d);
    }
    OSSafeReleaseNULL(nx);
    OSSafeReleaseNULL(ny);
    return d;
}

static bool putPoint(OSDictionary *dict, const char *key, uint32_t x, uint32_t y) {
    OSDictionary *pt = makePoint(x, y);
    if (!pt) return false;
    const bool ok = dict->setObject(key, pt);
    pt->release();
    return ok;
}

static bool putNum(OSDictionary *dict, const char *key, uint64_t val, unsigned bits = 32u) {
    OSNumber *n = OSNumber::withNumber(val, bits);
    if (!n) return false;
    const bool ok = dict->setObject(key, n);
    n->release();
    return ok;
}

static bool putStr(OSDictionary *dict, const char *key, const char *str) {
    OSString *s = OSString::withCString(str);
    if (!s) return false;
    const bool ok = dict->setObject(key, s);
    s->release();
    return ok;
}

static uint32_t eisaMfgId(const char mfg[4]) {
    if (!mfg[0] || !mfg[1] || !mfg[2]) return 0x1149u; /* fallback "DPX" */
    const uint32_t c0 = static_cast<uint32_t>((mfg[0] - 'A' + 1) & 0x1f);
    const uint32_t c1 = static_cast<uint32_t>((mfg[1] - 'A' + 1) & 0x1f);
    const uint32_t c2 = static_cast<uint32_t>((mfg[2] - 'A' + 1) & 0x1f);
    return (c0 << 10) | (c1 << 5) | c2;
}

static OSData *buildSyntheticEdid(const Tb710fuDpTiming &m, const char mfg[4],
                                  uint16_t productId, uint8_t wCm, uint8_t hCm,
                                  const char name[16]) {
    uint8_t e[128] = {};
    e[1] = e[2] = e[3] = e[4] = e[5] = e[6] = 0xffu;
    const uint32_t id = eisaMfgId(mfg);
    e[8] = static_cast<uint8_t>((id >> 8) & 0xffu);
    e[9] = static_cast<uint8_t>(id & 0xffu);
    e[10] = static_cast<uint8_t>(productId & 0xffu);
    e[11] = static_cast<uint8_t>((productId >> 8) & 0xffu);
    e[16] = 1u;
    e[17] = 36u; /* year 2026 */
    e[18] = 1u;
    e[19] = 4u;  /* EDID 1.4 */
    e[20] = 0xa5u; /* digital 8bpc DisplayPort */
    e[21] = wCm ? wCm : 60u;
    e[22] = hCm ? hCm : 34u;
    e[23] = 120u; /* gamma 2.2 */
    e[24] = 0x06u;
    e[25] = 0xeeu; e[26] = 0x91u; e[27] = 0xa3u; e[28] = 0x54u; e[29] = 0x4cu;
    e[30] = 0x99u; e[31] = 0x26u; e[32] = 0x0fu; e[33] = 0x50u; e[34] = 0x54u;
    const uint32_t pclk10k = m.pixel_clock_khz / 10u;
    e[54] = static_cast<uint8_t>(pclk10k & 0xffu);
    e[55] = static_cast<uint8_t>((pclk10k >> 8) & 0xffu);
    e[56] = static_cast<uint8_t>(m.h_active & 0xffu);
    e[57] = static_cast<uint8_t>(m.h_blank & 0xffu);
    e[58] = static_cast<uint8_t>(((m.h_active >> 4) & 0xf0u) | ((m.h_blank >> 8) & 0x0fu));
    e[59] = static_cast<uint8_t>(m.v_active & 0xffu);
    e[60] = static_cast<uint8_t>(m.v_blank & 0xffu);
    e[61] = static_cast<uint8_t>(((m.v_active >> 4) & 0xf0u) | ((m.v_blank >> 8) & 0x0fu));
    e[62] = static_cast<uint8_t>(m.h_front_porch & 0xffu);
    e[63] = static_cast<uint8_t>(m.h_sync_width & 0xffu);
    e[64] = static_cast<uint8_t>(((m.v_front_porch & 0x0fu) << 4) | (m.v_sync_width & 0x0fu));
    e[65] = static_cast<uint8_t>(((m.h_front_porch >> 2) & 0xc0u) |
                                 ((m.h_sync_width >> 4) & 0x30u) |
                                 ((m.v_front_porch >> 2) & 0x0cu) |
                                 ((m.v_sync_width >> 4) & 0x03u));
    const uint32_t wMm = (wCm ? wCm : 60u) * 10u;
    const uint32_t hMm = (hCm ? hCm : 34u) * 10u;
    e[66] = static_cast<uint8_t>(wMm & 0xffu);
    e[67] = static_cast<uint8_t>(hMm & 0xffu);
    e[68] = static_cast<uint8_t>(((wMm >> 4) & 0xf0u) | ((hMm >> 8) & 0x0fu));
    e[71] = static_cast<uint8_t>(0x18u | (m.v_sync_neg ? 0u : 0x04u) | (m.h_sync_neg ? 0u : 0x02u));
    e[75] = 0xfcu;
    const char *label = (name && name[0]) ? name : "External DP";
    size_t len = strlen(label);
    if (len > 13u) len = 13u;
    memcpy(e + 77, label, len);
    if (len < 13u) {
        e[77 + len] = '\n';
        for (size_t i = len + 1u; i < 13u; ++i) e[77 + i] = ' ';
    }
    e[93] = 0x10u;
    e[111] = 0x10u;
    uint8_t sum = 0u;
    for (int i = 0; i < 127; ++i) sum = static_cast<uint8_t>(sum + e[i]);
    e[127] = static_cast<uint8_t>(256u - sum);
    return OSData::withBytes(e, sizeof(e));
}

static const Tb710fuDpHalfTable *extHalfTable() {
    static Tb710fuDpHalfTable *table = nullptr;
    auto *current = __atomic_load_n(&table, __ATOMIC_ACQUIRE);
    if (current) return current;
    auto *made = static_cast<Tb710fuDpHalfTable *>(IOMalloc(sizeof(Tb710fuDpHalfTable)));
    if (!made) return nullptr;
    made->build(native_half::kLinear);
    if (__atomic_compare_exchange_n(&table, &current, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return made;
    IOFree(made, sizeof(*made));
    return current;
}

struct ExtScratch {
    IOBufferMemoryDescriptor *buf;
    uint32_t iova;
    uint64_t bytes;
};

/* 8=accepted, 9=returned, 20=latched, 21=submit failed, 22=latch timeout. */
static volatile uint32_t gExtStats[23];

using ExtDirectSlot = Tb710fuDpDirectSlot<OSObject, IOMemoryDescriptor>;

} // namespace

class Tb710fuExternalDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(Tb710fuExternalDisplay)

    /* IOKit objects are zero-initialized; keep all members POD-zero-safe */
    IOTimerEventSource *vblankTimer;
    IOTimerEventSource *fallbackVsyncTimer;
    IOTimerEventSource *latchTimer;
    IOTimerEventSource *fenceTimer;
    IOTimerEventSource *reannounceTimer;
    IOTimerEventSource *stopRetryTimer;

    OSObject *defaultSurface;
    ExtScratch scratch[2];
    uint32_t scratchStride;
    uint64_t *pageList;

    ExtDirectSlot directSlots[kExtDirectSlots];
    uint64_t directClock;
    Tb710fuDpPresentation presentation;

    using ValidatedSwaps = Tb710fuDpValidatedSwaps<OriginalLegacySwapRequest, OSObject>;
    ValidatedSwaps validated;
    const OriginalLegacySwapRequest *activeSwapRequest;
    const OriginalLegacySwapRequest *fencedRequest;
    uint32_t fencedTarget;
    uint64_t fenceStartAbs;

    Tb710fuDpTiming modes[TB710FU_DP_MAX_MODES];
    unsigned modeCount;
    unsigned activeModeIdx;
    Tb710fuDpTiming activeMode;
    uint32_t activeColorID;
    uint32_t activeTimingID;
    uint32_t activeWidth;
    uint32_t activeHeight;
    uint32_t nativeWidth;
    uint8_t activeWidthCm;
    uint32_t vsyncHz;
    uint64_t vsyncInterval;
    Tb710fuDpCadence cadence;
    Tb710fuDpIntervals selectable;
    uint32_t colorRemapMode;

    ExtSwapInfo swapInfo[kSwapInfoRing];
    unsigned swapInfoRead;
    unsigned swapInfoWrite;

    bool logicalPM;
    bool hardwareStarted;
    bool connected;
    bool pendingDpuStop;
    bool serviceRegistered_;
    bool allowServiceRegister_;
    IOOptionBits deferredRegOptions_;
    bool powered;
    bool stopping;
    bool swapInFlight;
    bool draining;
    bool outputFailed;
    uint32_t reannounceTicket;
    bool clientOpened;

    volatile uint64_t irqLastAbs;
    volatile uint64_t irqLastCont;
    volatile uint32_t irqSeq;
    uint32_t handledIrqSeq;
    uint64_t lastVsyncSent;

    static void extVblankIrqCallback(uint64_t absTime, uint64_t contTime, void *ctx) {
        auto *self = static_cast<Tb710fuExternalDisplay *>(ctx);
        if (!self || __atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) || !self->vblankTimer) return;
        __atomic_store_n(&self->irqLastAbs, absTime, __ATOMIC_RELAXED);
        __atomic_store_n(&self->irqLastCont, contTime, __ATOMIC_RELAXED);
        __atomic_fetch_add(&self->irqSeq, 1u, __ATOMIC_RELEASE);
        self->vblankTimer->setTimeoutUS(1u);
    }

    static void dpHotplugStatic(bool plug, void *ctx) {
        auto *self = static_cast<Tb710fuExternalDisplay *>(ctx);
        if (!self || __atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) return;
        const uint64_t token = tb710fu_dp_hotplug_token(ctx, plug);
        if (!token) return;
        IOWorkLoop *loop = self->getWorkLoop();
        if (!loop) return;
        loop->runAction([](OSObject *owner, void *a0, void *a1, void *, void *) -> IOReturn {
            static_cast<Tb710fuExternalDisplay *>(owner)->handleHotplugOnGate(
                a0 != nullptr, reinterpret_cast<uint64_t>(a1));
            return kIOReturnSuccess;
        }, self, reinterpret_cast<void *>(plug ? 1ull : 0ull), reinterpret_cast<void *>(token));
    }

    static void dpRetainStatic(void *ctx) {
        if (ctx) static_cast<Tb710fuExternalDisplay *>(ctx)->retain();
    }

    static void dpReleaseStatic(void *ctx) {
        if (ctx) static_cast<Tb710fuExternalDisplay *>(ctx)->release();
    }

    void setPowerWords(uint32_t on) {
        auto *obj = reinterpret_cast<unsigned char *>(this);
        memcpy(obj + kControllerPowerOffset, &on, sizeof(on));
        memcpy(obj + kPanelPowerOffset, &on, sizeof(on));
    }

    void announcePowered(bool on = true) {
        const uint32_t v = on ? 1u : 0u;
        setPowerWords(v);
        OriginalLegacyStateRequest req = {0u, v, 0u, v, 1u, {}};
        (void)applyStateRequest(&req, false);
    }

    void publishOneLayer() {
        OSDictionary *layers = OSDictionary::withCapacity(1);
        if (layers && putNum(layers, "MaxNumLayers", 1u)) {
            setProperty("IOMFBNumLayers", layers);
        }
        OSSafeReleaseNULL(layers);
    }

    void publishBaselineLimits() {
        OSDictionary *transport = OSDictionary::withCapacity(2);
        OSDictionary *source = OSDictionary::withCapacity(8);
        OSDictionary *scaling = OSDictionary::withCapacity(2);
        if (transport && putStr(transport, "Upstream", "DisplayPort") && putStr(transport, "Downstream", "DisplayPort")) {
            setProperty("Transport", transport);
        }
        if (source &&
            putNum(source, "MaxSrcBufferWidth", 16384u) &&
            putNum(source, "MaxSrcBufferHeight", 16384u) &&
            putNum(source, "MaxSrcRectWidth", 8192u) &&
            putNum(source, "MaxSrcRectTotal", 0u) &&
            putNum(source, "IOMFBMaxCompressedSizeInBytes", 32u * 1024u * 1024u) &&
            putNum(source, "IOMFBCompressionSupport", 0u) &&
            putNum(source, "IOMFBAsyncRGBCompressionSupport", 0u)) {
            setProperty("IOMFBMaxSrcPixels", source);
        }
        if (scaling && putNum(scaling, "RGBLayer_MinScaleFraction", 1u) && putNum(scaling, "RGBLayer_MaxScale", 1u)) {
            setProperty("IOMFBScalingLimits", scaling);
        }
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling);
    }

    static uint32_t outputStride(uint32_t width) { return (width * 4u + 63u) & ~63u; }

    bool releaseScratchLocked(unsigned index) {
        auto &b = scratch[index];
        if (!b.buf) return true;
        b.iova = 0; // Keep buf pinned, but require a successful unmap before reuse.
        if (!native_ufs_dpu_map(kExtScratchSlot[index], nullptr, 0u)) return false;
        b.buf->complete();
        OSSafeReleaseNULL(b.buf);
        b = {};
        return true;
    }

    bool ensureScratchLocked(unsigned index, uint64_t bytes) {
        if (pendingDpuStop || !bytes || !(native_ufs_dpu_state >> 31)) return false;
        auto &b = scratch[index];
        bytes = (bytes + 4095ull) & ~4095ull;
        if (bytes > static_cast<uint64_t>(kExtMaxPages) * 4096ull) return false;
        if (b.buf && b.iova && b.bytes >= bytes) return true;
        if (!pageList) {
            pageList = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * kExtMaxPages));
            if (!pageList) return false;
        }
        // Slot 11 is also the safe address for solid fill. It is never
        // resized while the old mode could be restored after a failed cut.
        if (b.buf && tb710fu_dp_dpu_is_active() &&
            (!index || presentation.pins(kExtDirectSlots + index))) return false;
        if (!releaseScratchLocked(index)) return false;
        uint64_t allocBytes = bytes;
        if (allocBytes < (8ull << 20)) allocBytes = (8ull << 20);
        if (allocBytes > static_cast<uint64_t>(kExtMaxPages) * 4096ull) {
            allocBytes = static_cast<uint64_t>(kExtMaxPages) * 4096ull;
        }
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
            allocBytes, 4096u);
        if (!buf) return false;
        if (buf->prepare() != kIOReturnSuccess) {
            buf->release();
            return false;
        }
        void *va = buf->getBytesNoCopy();
        if (va) {
            bzero(va, allocBytes);
            clean_dcache64(reinterpret_cast<addr64_t>(va), static_cast<unsigned>(allocBytes), 0);
        }
        unsigned count = 0u;
        bool ok = va != nullptr;
        for (IOByteCount off = 0; off < allocBytes && ok; ) {
            IOByteCount segLen = 0;
            const addr64_t pa = buf->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfffu) || !segLen || pa >= (1ULL << 36) ||
                (segLen < allocBytes - off && (segLen & 0xfffu))) {
                ok = false;
                break;
            }
            for (IOByteCount at = 0; at < segLen && off + at < allocBytes; at += 4096u) {
                if (count >= kExtMaxPages) { ok = false; break; }
                pageList[count++] = pa + at;
            }
            off += segLen;
        }
        const uint32_t iova = ok ? native_ufs_dpu_map(kExtScratchSlot[index], pageList, count) : 0u;
        if (!iova) {
            buf->complete();
            buf->release();
            return false;
        }
        b = {buf, iova, allocBytes};
        return true;
    }

    // Size the safe surface once, before scanout starts. Direct swaps keep
    // their zero-copy path. A second CPU target is only needed for back-to-back
    // conversions. Do not write a surface while the controller reads it.
    bool reserveModesLocked() {
        uint64_t peak = 0;
        for (unsigned i = 0; i < modeCount; ++i) {
            const uint64_t n = uint64_t(outputStride(modes[i].h_active)) * modes[i].v_active;
            if (n > peak) peak = n;
        }
        scratchStride = outputStride(activeWidth);
        return ensureScratchLocked(0, peak);
    }

    bool startCurrentLocked() {
        if (!scratch[0].iova || !tb710fu_dp_dpu_start(&activeMode, scratch[0].iova, scratchStride, true))
            return false;
        presentation.reset();
        presentation.shown = kExtDirectSlots;
        tb710fu_ext_vblank_enable(true);
        return true;
    }

    void releaseAllDirectSlotsLocked() {
        presentation.reset();
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            if (!directSlots[k].retire(presentation, k, kExtSmmuSlotBase, native_ufs_dpu_map))
                printf("TB710FU ExtDisplay: retained mapped direct slot %u\n", k);
        }
    }

    int mapDirectSurfaceLocked(OSObject *surface, IOMemoryDescriptor *memory) {
        if (!surface || !memory || !pageList || !(native_ufs_dpu_state >> 31)) return -1;
        ++directClock;
        int pick = -1;
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            auto &cached = directSlots[k];
            if (cached.matches(surface, memory)) {
                cached.used = directClock;
                return static_cast<int>(k);
            }
            if (presentation.pins(k)) continue;
            // Retry a retained descriptor in its own slot. Do not prepare it
            // a second time if the previous mapping cannot be retired.
            if (cached.memory == memory) { pick = int(k); break; }
            if (pick < 0 || !cached.surface ||
                (directSlots[pick].surface && cached.used < directSlots[pick].used))
                pick = int(k);
        }
        if (pick < 0) return -1;
        ExtDirectSlot &slot = directSlots[pick];
        if (!slot.retire(presentation, unsigned(pick), kExtSmmuSlotBase, native_ufs_dpu_map)) return -1;

        const IOByteCount memLen = memory->getLength();
        if (!memLen || memLen > static_cast<IOByteCount>(kExtMaxPages) * 4096u) return -1;
        if (memory->prepare() != kIOReturnSuccess) return -1;

        unsigned count = 0u;
        bool ok = true;
        for (IOByteCount off = 0; off < memLen && ok; ) {
            IOByteCount segLen = 0;
            const addr64_t pa = memory->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfffu) || !segLen || pa >= (1ULL << 36) ||
                (segLen < memLen - off && (segLen & 0xfffu))) {
                ok = false;
                break;
            }
            for (IOByteCount at = 0; at < segLen && off + at < memLen; at += 4096u) {
                if (count >= kExtMaxPages) { ok = false; break; }
                pageList[count++] = pa + at;
            }
            off += segLen;
        }
        const uint32_t iova = ok ? native_ufs_dpu_map(kExtSmmuSlotBase + static_cast<unsigned>(pick), pageList, count) : 0u;
        if (!iova) {
            memory->complete();
            return -1;
        }
        surface->retain();
        memory->retain();
        slot.surface = surface;
        slot.memory = memory;
        slot.iova = iova;
        slot.used = directClock;
        // Mapping only pins pages. The common submit path performs the full
        // cache clean once for both the first frame and later slot hits.
        slot.uncached = native_legacy_pages_uncached(pageList, count);
        return pick;
    }

    void publishChildDisplayEdidLocked(OSData *edidData, uint32_t, uint32_t, const char *) {
        /* Publish raw EDID directly onto this framebuffer service; do NOT allocate a bare
         * IODisplayConnect child on macOS 27.3 (26C5035r) where WindowServer reads DisplayAttributes,
         * TimingElements, ColorElements, and NativeDisplayEDID directly. */
        if (edidData) setProperty("NativeDisplayEDID", edidData);
    }

    bool tryStopDpuAndReleaseSlotsLocked() {
        if (tb710fu_dp_dpu_stop()) {
            pendingDpuStop = false;
            if (stopRetryTimer) stopRetryTimer->cancelTimeout();
            releaseAllDirectSlotsLocked();
            return true;
        }
        pendingDpuStop = true;
        if (!stopping && stopRetryTimer) stopRetryTimer->setTimeoutMS(100u);
        return false;
    }

    void recordSampleValues(uint32_t px0, uint32_t pxMid, uint32_t nz) {
        __atomic_fetch_add(&gExtStats[12], 1u, __ATOMIC_RELAXED);
        if (nz) __atomic_fetch_add(&gExtStats[13], 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[14], px0, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[15], pxMid, __ATOMIC_RELAXED);
    }

    static bool shouldSampleFlipNow() {
        const uint32_t flipNo = __atomic_load_n(&gExtStats[8], __ATOMIC_RELAXED);
        return flipNo <= 4u || flipNo == 10u || (flipNo % 120u) == 0u;
    }

    static bool readDescriptorWordPhys(IOMemoryDescriptor *memory, uint64_t byteOff,
                                       bool uncached, uint32_t *out) {
        if (!memory || !out || byteOff + 4ull > memory->getLength()) return false;
        IOByteCount segLen = 0;
        const addr64_t pa = memory->getPhysicalSegment(byteOff, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < 4u || !pmap_valid_address(pa)) return false;
        const vm_offset_t kv = phystokv(pa);
        if (!kv) return false;
        if (!uncached) {
            flush_dcache64(static_cast<addr64_t>(kv & ~63ull), 64u, 0);
        }
        memcpy(out, reinterpret_cast<const void *>(kv), 4u);
        return true;
    }

    void samplePixelsOnce(IOMemoryDescriptor *memory, uint32_t stride, uint32_t w, uint32_t h,
                          bool uncached) {
        if (!shouldSampleFlipNow() || !memory || !stride || !w || !h) return;
        const uint64_t midOff = static_cast<uint64_t>(h / 2u) * stride + (w / 2u) * 4ull;
        const uint64_t offs[4] = {
            0ull,
            static_cast<uint64_t>(h / 4u) * stride + (w / 4u) * 4ull,
            midOff,
            static_cast<uint64_t>((h * 3u) / 4u) * stride + ((w * 3u) / 4u) * 4ull
        };
        uint32_t px0 = 0u, pxMid = 0u, nz = 0u;
        bool okAny = false;
        for (unsigned i = 0; i < 4u; ++i) {
            uint32_t v = 0u;
            if (readDescriptorWordPhys(memory, offs[i], uncached, &v)) {
                okAny = true;
                if (i == 0u) px0 = v;
                if (i == 2u) pxMid = v;
                if ((v & 0x00ffffffu) != 0u) ++nz;
            }
        }
        if (okAny) recordSampleValues(px0, pxMid, nz);
    }

    void sampleBufferVaOnce(const void *bufVa, uint64_t bufLen, uint32_t stride, uint32_t w, uint32_t h) {
        if (!shouldSampleFlipNow() || !bufVa || bufLen < 16ull || !stride || !w || !h) return;
        const auto *base = static_cast<const uint8_t *>(bufVa);
        const uint64_t midOff = static_cast<uint64_t>(h / 2u) * stride + (w / 2u) * 4ull;
        const uint64_t offs[4] = {
            0ull,
            static_cast<uint64_t>(h / 4u) * stride + (w / 4u) * 4ull,
            midOff,
            static_cast<uint64_t>((h * 3u) / 4u) * stride + ((w * 3u) / 4u) * 4ull
        };
        uint32_t px0 = 0u, pxMid = 0u, nz = 0u;
        for (unsigned i = 0; i < 4u; ++i) {
            if (offs[i] + 4ull <= bufLen) {
                uint32_t v = 0u;
                memcpy(&v, base + offs[i], 4u);
                if (i == 0u) px0 = v;
                if (i == 2u) pxMid = v;
                if ((v & 0x00ffffffu) != 0u) ++nz;
            }
        }
        recordSampleValues(px0, pxMid, nz);
    }

    bool publishEdidPropertiesLocked() {
        Tb710fuDpTiming raw[TB710FU_DP_MAX_MODES] = {};
        Tb710fuDpTiming native = {};
        const unsigned rawCount = tb710fu_dp_get_modes(raw, TB710FU_DP_MAX_MODES, &native);
        const uint32_t maxPclk = tb710fu_dp_max_pclk_khz();

        modeCount = 0u;
        for (unsigned i = 0; i < rawCount && modeCount < TB710FU_DP_MAX_MODES; ++i) {
            const Tb710fuDpTiming &m = raw[i];
            if (!m.h_active || !m.v_active || (m.h_active & 1u) ||
                m.h_active > 3840u || m.v_active > 2160u) continue;
            const uint64_t stride = (static_cast<uint64_t>(m.h_active) * 4ull + 63ull) & ~63ull;
            if (stride * m.v_active > static_cast<uint64_t>(kExtMaxPages) * 4096ull) continue;
            // The controller appends CTA-118 only after validating the 4HS profile.
            const bool dsc = m.timing_key == 118 && m.pixel_clock_khz == 1188000 &&
                             m.h_active == 3840 && m.v_active == 2160 && m.refresh_hz == 120;
            if (!maxPclk || !m.pixel_clock_khz || (!dsc && m.pixel_clock_khz > maxPclk)) continue;
            modes[modeCount++] = m;
        }
        if (!modeCount) return false; // Never resurrect a mode filtered by DPCD/EDID.

        activeModeIdx = 0u;
        for (unsigned i = 0; i < modeCount; ++i) {
            if (modes[i].preferred) { activeModeIdx = i; break; }
        }
        activeMode = modes[activeModeIdx];
        activeColorID = kExtColorID;
        activeTimingID = tb710fuDpTimingID(activeMode);
        activeWidth = activeMode.h_active;
        activeHeight = activeMode.v_active;
        nativeWidth = native.h_active;
        setCadenceLocked(activeMode);

        char mfg[4] = {};
        char name[16] = {};
        uint16_t prodId = 0u;
        uint8_t wCm = 0u, hCm = 0u;
        tb710fu_dp_get_identity(mfg, &prodId, &wCm, &hCm, name);
        activeWidthCm = wCm;
        if (!mfg[0]) strlcpy(mfg, "DPX", sizeof(mfg));
        if (!name[0]) strlcpy(name, "External DP", sizeof(name));

        /* CRITICAL for macOS 27.3 external displays (isMainDisplay() == false):
         * Advertise ONLY standard 8-bit sRGB (colorimetry=1, depth=8, eotf=0).
         * Colorimetry=16 (NativeRGB) causes QuartzCore to allocate 2-plane 'b3a8'
         * (MTLPixelFormat 550) which Adreno Metal does not support -> WindowServer crash. */
        OSObject *color = native_legacy_ioav_color(2u, 8u, 0u, 0u, 0u, 1u, false,
                                                   nullptr, nullptr, nullptr, nullptr);
        OSArray *colors = OSArray::withCapacity(1);
        OSArray *timingColors = OSArray::withCapacity(1);
        OSArray *timings = OSArray::withCapacity(modeCount);
        OSArray *preferredTimings = OSArray::withCapacity(1);
        OSDictionary *attributes = OSDictionary::withCapacity(16);
        OSDictionary *product = OSDictionary::withCapacity(8);
        OSDictionary *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white = makePoint(20493u, 21561u);

        uint8_t edidBuf[512] = {};
        const unsigned edidLen = tb710fu_dp_get_edid(edidBuf, sizeof(edidBuf));
        OSData *edidData = (edidLen >= 128u)
            ? OSData::withBytes(edidBuf, edidLen)
            : buildSyntheticEdid(activeMode, mfg, prodId, wCm, hCm, name);

        bool done = false;
        do {
            if (!color || !colors || !timingColors || !timings || !preferredTimings || !attributes ||
                !product || !chromaticity || !white) {
                break;
            }
            auto setElemId = [](OSObject *elem, uint64_t id, uint32_t score) {
                auto *base = reinterpret_cast<uint8_t *>(elem);
                memcpy(base + kIOAVElementID, &id, 8);
                memcpy(base + kIOAVElementScore, &score, 4);
            };
            setElemId(color, kExtColorID, static_cast<uint32_t>(kExtColorID));
            if (!colors->setObject(color) || !timingColors->setObject(color)) break;

            bool timingsOk = true;
            for (unsigned i = 0; i < modeCount; ++i) {
                const Tb710fuDpTiming &m = modes[i];
                /* Exact macOS 27.3 (26C5035r) 80-byte IOAVVideoTimingElement payload layout
                 * (verified against NativeLegacyDisplay.cpp, Caihong, and Sheng). */
                uint8_t td[80] = {};
                auto putW = [&](unsigned off, uint32_t val) { memcpy(td + off, &val, 4); };
                const uint32_t hTotal = static_cast<uint32_t>(m.h_active) + static_cast<uint32_t>(m.h_blank);
                const uint32_t vTotal = static_cast<uint32_t>(m.v_active) + static_cast<uint32_t>(m.v_blank);
                const uint32_t hBp = (m.h_blank > m.h_front_porch + m.h_sync_width)
                    ? (static_cast<uint32_t>(m.h_blank) - m.h_front_porch - m.h_sync_width) : 16u;
                const uint32_t vBp = (m.v_blank > m.v_front_porch + m.v_sync_width)
                    ? (static_cast<uint32_t>(m.v_blank) - m.v_front_porch - m.v_sync_width) : 4u;

                putW(4u,  hTotal);
                putW(8u,  m.h_active);
                putW(12u, m.h_sync_width);
                putW(16u, hBp);
                putW(20u, m.h_front_porch);
                putW(28u, m.h_sync_neg ? 0u : 1u);
                putW(36u, vTotal);
                putW(40u, m.v_active);
                putW(44u, m.v_sync_width);
                putW(48u, vBp);
                putW(52u, m.v_front_porch);
                putW(56u, tb710fuDpCadence(m).hzQ16);
                putW(68u, m.pixel_clock_khz * 1000u);

                OSObject *te = native_legacy_ioav_timing(td, 2u, 4u);
                if (!te) { timingsOk = false; break; }
                const uint32_t tid = tb710fuDpTimingID(m);
                const uint32_t score = (i == activeModeIdx) ? 200000u : (100000u - i);
                setElemId(te, tid, score);
                native_legacy_ioav_timing_colors(te, timingColors);
                if (!timings->setObject(te)) { te->release(); timingsOk = false; break; }
                if (i == activeModeIdx) (void)preferredTimings->setObject(te);
                te->release();
            }
            if (!timingsOk) break;

            const uint32_t vendorId = eisaMfgId(mfg);
            const uint32_t physWmm = wCm ? (static_cast<uint32_t>(wCm) * 10u) : 600u;
            const uint32_t physHmm = hCm ? (static_cast<uint32_t>(hCm) * 10u) : 340u;
            if (!putStr(product, "ManufacturerID", mfg) ||
                !putStr(product, "ProductName", name) ||
                !putNum(product, "LegacyManufacturerID", vendorId) ||
                !putNum(product, "ProductID", prodId ? prodId : 0x7100u) ||
                !putNum(product, "SerialNumber", 0u)) break;

            if (!putPoint(chromaticity, "Red", 41943u, 21627u) ||
                !putPoint(chromaticity, "Green", 19661u, 39322u) ||
                !putPoint(chromaticity, "Blue", 9830u, 3932u) ||
                !putNum(white, "Gamma", 144179u)) break;

            if (!attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) ||
                !attributes->setObject("ProductAttributes", product) ||
                !attributes->setObject("Chromaticity", chromaticity) ||
                !attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue) ||
                !attributes->setObject("DefaultWhitePoint", white) ||
                !attributes->setObject("SupportsStandby", kOSBooleanTrue) ||
                !attributes->setObject("HasHDMILegacyEDIDInfo", kOSBooleanFalse) ||
                !putNum(attributes, "ContinuousFrequencySupport", 3u) ||
                !putNum(attributes, "NativeFormatHorizontalPixels", native.h_active) ||
                !putNum(attributes, "NativeFormatVerticalPixels", native.v_active) ||
                !putNum(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(native.h_active) << 16) / native.v_active) ||
                !putNum(attributes, "HorizontalAttributesInMillimeters", physWmm) ||
                !putNum(attributes, "VerticalAttributesInMillimeters", physHmm)) break;
            if (wCm && hCm) {
                (void)putNum(attributes, "MaxHorizontalImageSize", wCm);
                (void)putNum(attributes, "MaxVerticalImageSize", hCm);
            }

            setProperty("ColorElements", colors);
            setProperty("TimingElements", timings);
            if (preferredTimings->getCount() > 0u) setProperty("PreferredTimingElements", preferredTimings);
            setProperty("DisplayAttributes", attributes);
            setProperty("ProductAttributes", product);
            setProperty("NormalModeActive", kOSBooleanTrue);
            setProperty("DisplayWidth", activeWidth, 32);
            setProperty("DisplayHeight", activeHeight, 32);
            setProperty("DPColorModeId", activeColorID, 32);
            setProperty("DPTimingModeId", activeTimingID, 32);
            setProperty("DisplayVendorID", vendorId, 32);
            setProperty("DisplayProductID", prodId ? prodId : 0x7100u, 32);
            if (edidData) setProperty("IODisplayEDID", edidData);
            publishChildDisplayEdidLocked(edidData, vendorId, prodId ? prodId : 0x7100u, name);
            done = true;
        } while (false);

        OSSafeReleaseNULL(edidData);
        OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(chromaticity);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(attributes);
        OSSafeReleaseNULL(preferredTimings);
        OSSafeReleaseNULL(timings);
        OSSafeReleaseNULL(timingColors);
        OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(color);

        installBootDimensions(activeWidth, activeHeight);
        (void)native_legacy_set_refresh_properties(this);
        __atomic_store_n(&gExtStats[1], activeWidth, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[2], activeHeight, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[3], vsyncHz, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[4], activeTimingID, __ATOMIC_RELAXED);
        return done;
    }

    void setCadenceLocked(const Tb710fuDpTiming &m) {
        vsyncHz = m.refresh_hz ? m.refresh_hz : 60u;
        cadence = tb710fuDpCadence(m);
        // Enumerate only under the framebuffer gate, never from a parent
        // refresh query while a hotplug is replacing the list.
        selectable = tb710fuDpIntervals(m, modes, m.h_active ? modeCount : 0);
        nanoseconds_to_absolutetime(cadence.periodNs, &vsyncInterval);
    }

    void armFallbackVsyncLocked() {
        if (!fallbackVsyncTimer || !connected || !powered || stopping) return;
        const uint32_t ms = static_cast<uint32_t>(cadence.periodNs / 1000000ull) + 4u;
        fallbackVsyncTimer->setTimeoutMS(ms);
    }

    void cancelDesktopRetryLocked() {
        if (reannounceTimer) reannounceTimer->cancelTimeout();
        reannounceTicket = 0;
    }

    void armDesktopRetryLocked() {
        // Reserve the cold-boot retry until a client can receive it.
        if (!clientOpened || !reannounceTimer || !connected || !powered || stopping ||
            outputFailed || pendingDpuStop) return;
        const uint32_t ticket = tb710fu_dp_dpu_waiting(&activeMode);
        if (ticket == reannounceTicket) return; // repeated mode requests must not move the deadline
        cancelDesktopRetryLocked();
        if (ticket) {
            reannounceTicket = ticket;
            reannounceTimer->setTimeoutMS(600u);
        }
    }

    // This gate also receives swap_submit. Waiting for WindowServer here
    // would block the very first IOSurface that the display is waiting for.
    bool confirmTimingLocked(const Tb710fuDpTiming &mode) {
        bool scanning = false;
        if (tb710fu_dp_dpu_confirm(&mode, &scanning)) return true;
        if (scanning) armDesktopRetryLocked();
        return scanning;
    }

    static bool extBackgroundOnlyState(uint32_t updated, uint32_t disabled, uint32_t bgColor) {
        return updated == 0u && (disabled & ~1u) == 0u && bgColor != 0u;
    }

    void forgetValidatedLocked(const OriginalLegacySwapRequest *req) {
        if (!req) return;
        validated.forget(req);
        if (fencedRequest == req) {
            fencedRequest = nullptr;
            if (fenceTimer) fenceTimer->cancelTimeout();
        }
    }

    void clearAllValidatedLocked() {
        validated.clear();
        fencedRequest = nullptr;
        if (fenceTimer) fenceTimer->cancelTimeout();
    }

    bool gpuWroteLocked(const OriginalLegacySwapRequest *request) {
        OSObject *surface = nullptr;
        memcpy(&surface, reinterpret_cast<const uint8_t *>(request) + kRequestSurfaces, sizeof(surface));
        if (!surface) return true;
        uint32_t sub = 0u, ret = 0u;
        if (!native_adreno_fences(&sub, &ret)) return true;
        if (fencedRequest != request) {
            if (static_cast<int32_t>(sub - ret) <= 0) return true;
            fencedRequest = request;
            fencedTarget = sub;
            fenceStartAbs = mach_absolute_time();
            if (fenceTimer) {
                fenceTimer->setTimeoutUS(400u);
                return false;
            }
            return true;
        }
        if (static_cast<int32_t>(ret - fencedTarget) >= 0) {
            fencedRequest = nullptr;
            return true;
        }
        uint64_t elapsedNs = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time() - fenceStartAbs, &elapsedNs);
        if (elapsedNs >= 16000000ull || !fenceTimer) {
            fencedRequest = nullptr;
            return true;
        }
        fenceTimer->setTimeoutUS(400u);
        return false;
    }

    bool fillScratchSolidLocked(const ExtScratch &b, uint32_t argb) {
        auto *dst = static_cast<uint8_t *>(b.buf->getBytesNoCopy());
        if (!dst) return false;
        for (uint32_t y = 0u; y < activeHeight; ++y) {
            auto *row = reinterpret_cast<uint32_t *>(dst + static_cast<uint64_t>(y) * scratchStride);
            for (uint32_t x = 0u; x < activeWidth; ++x) row[x] = argb;
        }
        clean_dcache64(reinterpret_cast<addr64_t>(dst),
                       static_cast<unsigned>(static_cast<uint64_t>(scratchStride) * activeHeight), 0);
        return true;
    }

    void failOutputLocked(int error) {
        if (outputFailed) return;
        outputFailed = true;
        cancelDesktopRetryLocked();
        if (latchTimer) latchTimer->cancelTimeout();
        if (fallbackVsyncTimer) fallbackVsyncTimer->cancelTimeout();
        tb710fu_dp_stream_fault(error);
    }

    bool submitFrameLocked(int slot, uint32_t iova, uint32_t stride, uint32_t width,
                           uint32_t height, bool solidBlack, bool surface, unsigned path) {
        if (!presentation.submit(slot, iova, stride, width, height, solidBlack, mach_absolute_time(), surface))
            return false;
        __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gExtStats[path], 1u, __ATOMIC_RELAXED);
        return true;
    }

    void finishInflightSwapLocked() {
        if (!swapInFlight) return;
        // Queue completion also happens on cancellation. Only checkLatchOnGate
        // can promote a DMA slot; cancellation pins it until DPU stop succeeds.
        swapInFlight = false;
        if (latchTimer) latchTimer->cancelTimeout();
        forgetValidatedLocked(activeSwapRequest);
        activeSwapRequest = nullptr;

        /* Parent completeCurrentSwap() invokes slot 462 (collectCompletionReports =
         * notify_swap_done_gated on macOS 26C5035r) to dispatch relbufinfo + swapInfo
         * notifications back to WindowServer cleanly. */
        native_legacy_parent_complete_current_swap(this);
        __atomic_fetch_add(&gExtStats[9], 1u, __ATOMIC_RELAXED);

        if (!draining && !outputFailed && pendingSwapRequest() && connected && powered && !stopping) {
            kickOnceLocked();
        }
    }

    void drainSwapQueueLocked() {
        draining = true;
        if (fenceTimer) fenceTimer->cancelTimeout();
        if (latchTimer) latchTimer->cancelTimeout();
        fencedRequest = nullptr;
        if (swapInFlight) finishInflightSwapLocked();
        while (const OriginalLegacySwapRequest *req = pendingSwapRequest()) {
            forgetValidatedLocked(req);
            if (!activateOnlyPendingSwap(req)) break;
            native_legacy_parent_complete_current_swap(this);
            __atomic_fetch_add(&gExtStats[9], 1u, __ATOMIC_RELAXED);
        }
        clearAllValidatedLocked();
        draining = false;
    }

    void checkLatchOnGate(uint64_t nowAbs) {
        if (!swapInFlight || outputFailed || draining) return;
        if (!connected || !powered || !tb710fu_dp_dpu_is_active()) {
            if (connected && powered) failOutputLocked(-130);
            return;
        }
        // A queued IRQ can predate the new submission, including a reentrant kick.
        if (nowAbs < presentation.startAbs) return;
        if (presentation.latch(nowAbs - presentation.startAbs >= vsyncInterval)) {
            __atomic_fetch_add(&gExtStats[20], 1u, __ATOMIC_RELAXED);
            finishInflightSwapLocked();
            return;
        }
        uint64_t elapsedNs = 0ull;
        absolutetime_to_nanoseconds(nowAbs - presentation.startAbs, &elapsedNs);
        const uint64_t timeoutNs = 3ull * cadence.periodNs + 5000000ull;
        if (elapsedNs >= timeoutNs) {
            __atomic_fetch_add(&gExtStats[22], 1u, __ATOMIC_RELAXED);
            failOutputLocked(-131);
        } else if (latchTimer) {
            latchTimer->setTimeoutUS(1500u);
        }
    }

    void handleVsyncOnGate(uint64_t absTime, uint64_t contTime, bool fromHwIrq) {
        if (stopping || !connected || !powered || outputFailed || draining) return;
        if (fromHwIrq) {
            handledIrqSeq = __atomic_load_n(&irqSeq, __ATOMIC_ACQUIRE);
            armFallbackVsyncLocked();
        } else {
            const uint32_t seq = __atomic_load_n(&irqSeq, __ATOMIC_ACQUIRE);
            if (seq != handledIrqSeq) {
                handledIrqSeq = seq;
                armFallbackVsyncLocked();
                return;
            }
            armFallbackVsyncLocked();
        }
        lastVsyncSent = absTime;
        __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        tb710fu_external_vsync_notify(this, absTime, contTime, vsyncInterval);
        if (swapInFlight) checkLatchOnGate(absTime);
        else if (pendingSwapRequest()) kickOnceLocked();
    }

    bool presentSwapRequestLocked(const ValidatedSwaps::Entry &swap) {
        auto *requestBytes = reinterpret_cast<const uint8_t *>(swap.request);
        OSObject *surface = nullptr;
        memcpy(&surface, requestBytes + kRequestSurfaces, sizeof(surface));
        const auto source = swap.sourceFor(surface);
        if (source == ValidatedSwaps::Source::Invalid) return false;
        const unsigned target = presentation.shown == int(kExtDirectSlots) ? 1u : 0u;
        auto &b = scratch[target];
        const uint64_t outputBytes = uint64_t(scratchStride) * activeHeight;
        auto submitCopy = [&](unsigned path, bool black) {
            sampleBufferVaOnce(b.buf->getBytesNoCopy(), b.bytes, scratchStride, activeWidth, activeHeight);
            return submitFrameLocked(int(kExtDirectSlots + target), b.iova, scratchStride,
                                     activeWidth, activeHeight, black, source == ValidatedSwaps::Source::Layer, path);
        };
        if (source == ValidatedSwaps::Source::Fill) {
            if (!ensureScratchLocked(target, outputBytes) || !fillScratchSolidLocked(b, swap.fillArgb))
                return false;
            return submitCopy(16u, swap.fillArgb == 0xff000000u);
        }

        if (!surface->metaCast("IOSurface")) return false;
        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        const uint32_t sw = static_cast<uint32_t>(native_legacy_surface_width(surface));
        const uint32_t sh = static_cast<uint32_t>(native_legacy_surface_height(surface));
        const uint32_t sStride = static_cast<uint32_t>(native_legacy_surface_stride(surface));
        const uint32_t fmt = native_legacy_surface_format(surface);
        if (!memory || !sw || !sh || sw > 3840u || sh > 2160u || sStride > 0xffffu) return false;
        const uint64_t rowBytes = static_cast<uint64_t>(sw) * (fmt == kFormatRGhA ? 8u : 4u);
        const uint64_t bytes = static_cast<uint64_t>(sh - 1u) * sStride + rowBytes;
        if (sStride < rowBytes || memory->getLength() < bytes) return false;
        const bool half = fmt == kFormatRGhA;
        if (!half && fmt != kFormatBGRA && fmt != kFormatBGRAWide) return false;
        // Never submit a scaled IOSurface as a smaller plane in the 4K route.
        const int slotIdx = (!half && sw == activeWidth && sh == activeHeight)
            ? mapDirectSurfaceLocked(surface, memory) : -1;
        if (slotIdx >= 0) {
            ExtDirectSlot &slot = directSlots[slotIdx];
            samplePixelsOnce(memory, sStride, sw, sh, slot.uncached);
            if (!slot.uncached) {
                native_legacy_clean_direct_descriptor(memory, 0ull, memory->getLength());
            }
            return submitFrameLocked(slotIdx, slot.iova, sStride, sw, sh, false, true, 18u);
        }

        const auto *table = half ? extHalfTable() : nullptr;
        if ((half && !table) || !ensureScratchLocked(target, outputBytes)) return false;
        IOMemoryMap *view = memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapDefaultCache);
        if (!view) return false;
        void *dst = b.buf->getBytesNoCopy();
        const auto src = view->getVirtualAddress();
        bool ok = false;
        if (src && view->getLength() >= bytes) {
            flush_dcache64(static_cast<addr64_t>(src), static_cast<unsigned>(bytes), 0);
            ok = tb710fuDpFitImage(dst, {activeWidth, activeHeight, scratchStride, b.bytes},
                                  reinterpret_cast<const void *>(src), {sw, sh, sStride, view->getLength()}, table);
            if (ok) clean_dcache64(reinterpret_cast<addr64_t>(dst), static_cast<unsigned>(outputBytes), 0);
        }
        view->release();
        return ok && submitCopy(half ? 17u : 19u, false);
    }

    void kickOnceLocked() {
        if (swapInFlight || stopping || draining || outputFailed || pendingDpuStop || !logicalPM) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        const auto *swap = validated.find(request);
        if (!swap) return;
        if (connected && powered && !gpuWroteLocked(request)) return;
        if (!activateOnlyPendingSwap(request)) {
            forgetValidatedLocked(request);
            return;
        }
        activeSwapRequest = request;
        swapInFlight = true;
        if (!connected || !powered) {
            finishInflightSwapLocked();
            return;
        }
        if (!tb710fu_dp_dpu_is_active() || !presentSwapRequestLocked(*swap)) {
            __atomic_fetch_add(&gExtStats[21], 1u, __ATOMIC_RELAXED);
            failOutputLocked(-130);
            finishInflightSwapLocked();
            return;
        }
        if (latchTimer) latchTimer->setTimeoutUS(2000u);
    }

    void handleHotplugOnGate(bool plug, uint64_t token) {
        if (stopping || !tb710fu_dp_hotplug_token_current(this, token)) return;

        if (!plug) {
            const bool advertised = connected;
            if (!advertised && !pendingDpuStop && !tb710fu_dp_dpu_is_active()) return;
            tb710fu_gop_note_ext_hotplug();
            connected = false;
            __atomic_store_n(&gExtStats[0], 0u, __ATOMIC_RELAXED);
            if (fallbackVsyncTimer) fallbackVsyncTimer->cancelTimeout();
            cancelDesktopRetryLocked();
            tb710fu_ext_vblank_enable(false);
            (void)tryStopDpuAndReleaseSlotsLocked();
            drainSwapQueueLocked();
            __atomic_fetch_add(&gExtStats[11], 1u, __ATOMIC_RELAXED);
            announcePowered(false);
            if (advertised && isServiceRegistered()) {
                native_legacy_hotplug_notify(this, 0u);
            }
            printf("TB710FU ExtDisplay: hotplug OUT delivered (pendingStop=%u)\n",
                   pendingDpuStop ? 1u : 0u);
            return;
        }

        if (connected || !tb710fu_dp_is_connected()) return;
        outputFailed = false;
        if (pendingDpuStop && !tryStopDpuAndReleaseSlotsLocked()) {
            failOutputLocked(-125);
            return;
        }
        tb710fu_gop_note_ext_hotplug();
        if (!publishEdidPropertiesLocked() || !reserveModesLocked()) {
            failOutputLocked(-128);
            return;
        }
        if (!startCurrentLocked()) {
            printf("TB710FU ExtDisplay: DPU start failed %ux%u@%uHz\n",
                   activeWidth, activeHeight, vsyncHz);
            failOutputLocked(-129);
            return;
        }
        connected = true;
        powered = true;
        __atomic_store_n(&gExtStats[0], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gExtStats[11], 1u, __ATOMIC_RELAXED);
        announcePowered(true);
        allowServiceRegister_ = true;
        ensureServiceRegistered(deferredRegOptions_);
        native_legacy_hotplug_notify(this, 1u);
        armFallbackVsyncLocked();
        armDesktopRetryLocked();
        printf("TB710FU ExtDisplay: hotplug IN delivered %ux%u@%uHz (modes=%u)\n",
               activeWidth, activeHeight, vsyncHz, modeCount);
        if (pendingSwapRequest()) kickOnceLocked();
    }

public:
    bool isServiceRegistered() const {
        return __atomic_load_n(&serviceRegistered_, __ATOMIC_ACQUIRE);
    }

    void ensureServiceRegistered(IOOptionBits options = 0) {
        if (__atomic_exchange_n(&serviceRegistered_, true, __ATOMIC_ACQ_REL)) return;
        tb710fu_ext_display_publish_dt();
        IOService::registerService(options);
        printf("TB710FU ExtDisplay: registered service (connected=%u)\n",
               connected ? 1u : 0u);
    }

    bool start(IOService *provider) override {
        /* Register /arm-io/dispext0 eagerly at boot by default: WindowServer on
         * macOS 27.3 locks its FB count during startup (expect: 1 -> ignores late
         * registerService() on hotplug). Pass tb710fu-dp-always-reg=0 to opt into
         * deferred registration. */
        unsigned alwaysReg = 1u;
        (void)PE_parse_boot_argn("tb710fu-dp-always-reg", &alwaysReg, sizeof(alwaysReg));
        allowServiceRegister_ = (alwaysReg != 0u);
        __atomic_store_n(&serviceRegistered_, false, __ATOMIC_RELEASE);
        deferredRegOptions_ = 0u;

        if (!native_legacy_parent_start(this, provider)) {
            printf("TB710FU ExtDisplay: parent start failed\n");
            return false;
        }
        if (!hardwareStarted && !startHardware()) {
            printf("TB710FU ExtDisplay: startHardware failed\n");
            native_legacy_parent_stop(this, provider);
            return false;
        }

        announcePowered(true);
        publishOneLayer();

        static IOPMPowerState states[2] = {};
        states[0].version = states[1].version = 1;
        states[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = true;
        provider->joinPMtree(this);
        if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) {
            changePowerStateToPriv(1);
        }

        IOWorkLoop *loop = getWorkLoop();
        if (!loop) {
            PMstop();
            logicalPM = false;
            native_legacy_parent_stop(this, provider);
            printf("TB710FU ExtDisplay: parent getWorkLoop() null\n");
            return false;
        }
        vblankTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                const uint32_t seq = __atomic_load_n(&s->irqSeq, __ATOMIC_ACQUIRE);
                if (seq == s->handledIrqSeq) return;
                const uint64_t absT = __atomic_load_n(&s->irqLastAbs, __ATOMIC_ACQUIRE);
                const uint64_t contT = __atomic_load_n(&s->irqLastCont, __ATOMIC_ACQUIRE);
                s->handleVsyncOnGate(absT ? absT : mach_absolute_time(),
                                     contT ? contT : mach_continuous_time(), true);
            });
        fallbackVsyncTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                s->handleVsyncOnGate(mach_absolute_time(), mach_continuous_time(), false);
            });
        latchTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                s->checkLatchOnGate(mach_absolute_time());
            });
        fenceTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                if (!s->swapInFlight && s->pendingSwapRequest()) s->kickOnceLocked();
            });
        reannounceTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                const uint32_t ticket = s->reannounceTicket;
                s->reannounceTicket = 0;
                if (!s->connected || !s->powered || s->stopping || s->draining || s->outputFailed ||
                    s->pendingDpuStop || !tb710fu_dp_dpu_reannounce(&s->activeMode, ticket)) return;
                // The DP lock is released and the ticket consumed before reentering IOMFB.
                tb710fu_ext_vblank_enable(true);
                s->armFallbackVsyncLocked();
                native_legacy_hotplug_notify(s, 1u);
            });
        stopRetryTimer = IOTimerEventSource::timerEventSource(
            this, [](OSObject *owner, IOTimerEventSource *) {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                if (!s || !s->pendingDpuStop || s->stopping) return;
                if (s->tryStopDpuAndReleaseSlotsLocked()) {
                    printf("TB710FU ExtDisplay: deferred DPU stop completed\n");
                }
            });
        IOTimerEventSource **timers[] = {&vblankTimer, &fallbackVsyncTimer, &latchTimer,
                                         &fenceTimer, &reannounceTimer, &stopRetryTimer};
        unsigned attached = 0;
        for (auto slot : timers) {
            if (*slot && loop->addEventSource(*slot) == kIOReturnSuccess) {
                ++attached;
                continue;
            }
            while (attached) loop->removeEventSource(*timers[--attached]);
            for (auto timer : timers) OSSafeReleaseNULL(*timer);
            PMstop();
            logicalPM = false;
            native_legacy_parent_stop(this, provider);
            printf("TB710FU ExtDisplay: event sources attach failed\n");
            return false;
        }

        tb710fu_ext_vblank_register(extVblankIrqCallback, this);
        // The controller delivers an already-trained head synchronously. Do not
        // start a second time (or accidentally replace a running hardware TPG).
        tb710fu_dp_set_hotplug_cb(dpHotplugStatic, this, dpRetainStatic, dpReleaseStatic);
        printf("TB710FU ExtDisplay: started on parent workLoop=%p\n", loop);
        return true;
    }

    void stop(IOService *provider) override {
        __atomic_store_n(&gExtStats[0], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
        tb710fu_dp_clear_hotplug_cb(this);
        tb710fu_ext_vblank_enable(false);
        tb710fu_ext_vblank_register(nullptr, nullptr);
        if (IOWorkLoop *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                if (s->vblankTimer) s->vblankTimer->cancelTimeout();
                if (s->fallbackVsyncTimer) s->fallbackVsyncTimer->cancelTimeout();
                if (s->latchTimer) s->latchTimer->cancelTimeout();
                if (s->fenceTimer) s->fenceTimer->cancelTimeout();
                s->cancelDesktopRetryLocked();
                if (s->stopRetryTimer) s->stopRetryTimer->cancelTimeout();
                s->connected = false;
                (void)s->tryStopDpuAndReleaseSlotsLocked();
                s->drainSwapQueueLocked();
                return kIOReturnSuccess;
            }, this);
            if (vblankTimer) { loop->removeEventSource(vblankTimer); OSSafeReleaseNULL(vblankTimer); }
            if (fallbackVsyncTimer) { loop->removeEventSource(fallbackVsyncTimer); OSSafeReleaseNULL(fallbackVsyncTimer); }
            if (latchTimer) { loop->removeEventSource(latchTimer); OSSafeReleaseNULL(latchTimer); }
            if (fenceTimer) { loop->removeEventSource(fenceTimer); OSSafeReleaseNULL(fenceTimer); }
            if (reannounceTimer) { loop->removeEventSource(reannounceTimer); OSSafeReleaseNULL(reannounceTimer); }
            if (stopRetryTimer) { loop->removeEventSource(stopRetryTimer); OSSafeReleaseNULL(stopRetryTimer); }
        }
        if (logicalPM) { PMstop(); logicalPM = false; }
        native_legacy_parent_stop(this, provider);
    }

    void free() override {
        __atomic_store_n(&gExtStats[0], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
        tb710fu_dp_clear_hotplug_cb(this);
        tb710fu_ext_vblank_register(nullptr, nullptr);
        // Never release backing still visible to DMA, even on service teardown.
        if (!tb710fu_dp_dpu_is_active() || tb710fu_dp_dpu_stop()) {
            releaseAllDirectSlotsLocked();
            for (unsigned i = 0; i < 2u; ++i) {
                if (!releaseScratchLocked(i)) printf("TB710FU ExtDisplay: retained mapped scratch %u\n", i);
            }
        } else {
            printf("TB710FU ExtDisplay: DPU still fetching, retaining DMA backing\n");
        }
        if (pageList) {
            IOFree(pageList, sizeof(uint64_t) * kExtMaxPages);
            pageList = nullptr;
        }
        OSSafeReleaseNULL(defaultSurface);
        if (logicalPM) { PMstop(); logicalPM = false; }
        native_legacy_parent_free(this);
    }

    void registerService(IOOptionBits options = 0) override {
        /* Eager registration by default (alwaysReg=1) so WindowServer sees both
         * FBs at boot; tb710fu-dp-always-reg=0 defers until first DP plug.
         * NEVER write a CFBoolean to "IOMFBDisplayRefresh". */
        deferredRegOptions_ = options;
        if (!allowServiceRegister_) {
            printf("TB710FU ExtDisplay: deferred registerService until first hotplug\n");
            return;
        }
        ensureServiceRegistered(options);
    }

    void updateOutputPowerLocked(bool wantOn, bool verifyWake = false) {
        if (stopping) return;
        const bool unchanged = powered == wantOn;
        if (unchanged && (!wantOn || !verifyWake)) return;
        powered = wantOn;
        if (!connected || outputFailed) return;
        tb710fu_dp_note_power(!wantOn ? "ext-off" : (unchanged ? "ext-verify" : "ext-on"));
        if (!wantOn) {
            cancelDesktopRetryLocked();
            if (fallbackVsyncTimer) fallbackVsyncTimer->cancelTimeout();
            // A raw black flip here could replace the outstanding IOSurface
            // while its CTL flush is still pending. Drain before D3 instead.
            if (!tryStopDpuAndReleaseSlotsLocked()) failOutputLocked(-125);
            else (void)tb710fu_dp_set_sink_power(false);
            drainSwapQueueLocked();
        } else {
            if (unchanged && confirmTimingLocked(activeMode)) {
                tb710fu_ext_vblank_enable(true);
                tb710fu_dp_note_power("ext-reused");
            } else {
                (void)tb710fu_dp_set_sink_power(true);
                if (!startCurrentLocked()) {
                    tb710fu_dp_note_power("ext-failed");
                    failOutputLocked(-129);
                    return;
                }
                tb710fu_dp_note_power("ext-restarted");
                releaseAllDirectSlotsLocked();
                presentation.shown = kExtDirectSlots;
                drainSwapQueueLocked();
                armDesktopRetryLocked();
            }
            armFallbackVsyncLocked();
            if (pendingSwapRequest()) kickOnceLocked();
        }
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        const IOReturn rc = native_legacy_parent_set_power_state(this, ordinal, device);
        if (IOWorkLoop *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *on, void *, void *, void *) -> IOReturn {
                static_cast<Tb710fuExternalDisplay *>(owner)->updateOutputPowerLocked(on != nullptr, true);
                return kIOReturnSuccess;
            }, this, reinterpret_cast<void *>(ordinal));
        }
        return rc;
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override {
        const IOReturn rc = native_legacy_parent_new_user_client(this, owningTask, securityID, type, handler);
        IOWorkLoop *loop = getWorkLoop();
        if (rc == kIOReturnSuccess && loop && !stopping) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *s = static_cast<Tb710fuExternalDisplay *>(owner);
                s->clientOpened = true;
                s->armDesktopRetryLocked();
                return kIOReturnSuccess;
            }, this);
        }
        return rc;
    }

    /* ---- 28 classified IOMobileFramebufferLegacy virtual overrides --------- */
    IOReturn swap_submit(IOMFBSwapRec *record, IOUserClient *client, uint32_t *result) override {
        return native_legacy_parent_swap_submit(this, record, client, result);
    }

    IOReturn setDisplayDevice(uint32_t) override { return kIOReturnSuccess; }
    bool isMainDisplay() override { return false; }

    IOReturn setDigitalOutMode(uint32_t colorID, uint32_t timingID) override {
        /* Invoked on IOMobileFramebufferLegacy's own command gate (set_digital_out_mode_gated). */
        if (colorID != kExtColorID) return kIOReturnBadArgument;
        if (stopping || !connected || !powered || outputFailed || pendingDpuStop) return kIOReturnNotReady;
        unsigned idx = 0u;
        while (idx < modeCount && tb710fuDpTimingID(modes[idx]) != timingID) ++idx;
        if (idx >= modeCount) return kIOReturnBadArgument;
        const Tb710fuDpTiming &m = modes[idx];
        const bool same = activeTimingID == timingID && activeColorID == colorID;
        if (same && confirmTimingLocked(m)) {
            tb710fu_ext_vblank_enable(true);
            return kIOReturnSuccess;
        }
        printf("TB710FU ExtDisplay: setDigitalOutMode tid=0x%x -> %ux%u@%uHz\n",
               timingID, m.h_active, m.v_active, m.refresh_hz);
        const uint32_t stride = outputStride(m.h_active);
        if (!scratch[0].iova || uint64_t(stride) * m.v_active > scratch[0].bytes)
            return kIOReturnNoMemory;
        // The IOMFB gate serializes this transaction. Do NOT drop old slots,
        // tell WS it can reuse surfaces, or publish dimensions before commit.
        if (!tb710fu_dp_dpu_start(&m, scratch[0].iova, stride, true)) {
            if (confirmTimingLocked(activeMode)) {
                tb710fu_ext_vblank_enable(true);
                armFallbackVsyncLocked();
                if (swapInFlight) checkLatchOnGate(mach_absolute_time());
                return same ? kIOReturnSuccess : kIOReturnError;
            }
            failOutputLocked(-129);
            return kIOReturnError;
        }
        tb710fu_ext_vblank_enable(true);
        releaseAllDirectSlotsLocked();
        presentation.shown = kExtDirectSlots;
        drainSwapQueueLocked();
        scratchStride = stride;
        activeModeIdx = idx;
        activeMode = m;
        activeColorID = colorID;
        activeTimingID = timingID;
        activeWidth = m.h_active;
        activeHeight = m.v_active;
        installBootDimensions(m.h_active, m.v_active);
        setCadenceLocked(m);
        (void)native_legacy_set_refresh_properties(this);
        __atomic_store_n(&gExtStats[3], vsyncHz, __ATOMIC_RELAXED);
        setProperty("DisplayWidth", m.h_active, 32);
        setProperty("DisplayHeight", m.v_active, 32);
        setProperty("DPColorModeId", colorID, 32);
        setProperty("DPTimingModeId", timingID, 32);
        __atomic_store_n(&gExtStats[1], m.h_active, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[2], m.v_active, __ATOMIC_RELAXED);
        __atomic_store_n(&gExtStats[4], timingID, __ATOMIC_RELAXED);
        armFallbackVsyncLocked();
        armDesktopRetryLocked();
        return kIOReturnSuccess;
    }

    IOReturn getDotPitch(uint32_t *out) override {
        if (!out) return kIOReturnBadArgument;
        const uint32_t wPx = nativeWidth ? nativeWidth : activeWidth;
        const uint32_t wCm = activeWidthCm;
        const uint32_t dpi = wCm ? ((wPx * 254u + wCm * 50u) / (wCm * 100u)) : 96u;
        *out = (dpi >= 40u && dpi <= 400u) ? dpi : 96u;
        return kIOReturnSuccess;
    }
    IOReturn setGammaTable(void *) override { return kIOReturnSuccess; }
    IOReturn setColorRemapMode(uint32_t mode) override { colorRemapMode = mode; return kIOReturnSuccess; }
    IOReturn getColorRemapMode(uint32_t *mode) override {
        if (mode) *mode = colorRemapMode;
        return kIOReturnSuccess;
    }
    IOReturn setNotifyTagMaskGated(uint32_t type, void *request, uint32_t mask) override {
        if (type != 3u || !request) return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request) + kNotifyMask, &mask, 4);
        return kIOReturnSuccess;
    }
    IOReturn supportedFrameInfo(uint32_t index, uint32_t *count, char *key, uint32_t *mask) override {
        if (!count || !key || !mask) return kIOReturnBadArgument;
        *count = 0u;
        *mask = 0u;
        bzero(key, 64);
        static const char kKeys[3][24] = {
            "Presentation_time", "Presentation_delta", "Requested_presentation"
        };
        *count = 3u;
        if (index >= 3u) return kIOReturnBadArgument;
        memcpy(key, kKeys[index], sizeof(kKeys[index]));
        return kIOReturnSuccess;
    }

    IOReturn getDigitalModeBlock(task_t, uint32_t block, uint32_t offset,
                                 const uint64_t *, uint32_t parameterCount,
                                 uint8_t *output, size_t length) const override {
        if (block != 65u) return kIOReturnUnsupported;
        if (offset != 0u || parameterCount != 0u || !output || length != 44u) {
            return kIOReturnBadArgument;
        }
        if (!connected) return kIOReturnNotReady;
        uint32_t mode[11] = {0u, activeColorID ? activeColorID : kExtColorID, activeTimingID};
        memcpy(output, mode, sizeof(mode));
        return kIOReturnSuccess;
    }

    IOReturn swapSetColorMatrix(void *, uint32_t, uint32_t) override { return kIOReturnSuccess; }
    IOReturn factoryPortal(void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn executeFactoryConfigurations() override { return kIOReturnUnsupported; }

    void getDisplayDimensions(uint32_t *width, uint32_t *height) override {
        native_legacy_parent_display_dimensions(this, width, height);
    }

    bool startHardware() override {
        if (hardwareStarted) return true;

        /* Initialize non-zero defaults here (IOService::init is not an adopted vtable slot). */
        presentation.reset();
        activeWidth = 1920u;
        activeHeight = 1080u;
        nativeWidth = activeWidth;
        setCadenceLocked({});
        activeColorID = kExtColorID;
        activeTimingID = 0u;
        colorRemapMode = 0u;
        powered = true;
        installBootDimensions(activeWidth, activeHeight);

        if (!pageList) {
            pageList = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * kExtMaxPages));
            if (!pageList) return false;
        }

        /* Install default fallback IOSurface in +kLegacyDefaultSurface */
        OSObject *existingSurf = nullptr;
        memcpy(&existingSurf, reinterpret_cast<const uint8_t *>(this) + kLegacyDefaultSurface, sizeof(existingSurf));
        if (!existingSurf) {
            OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
            IOService *root = m ? IOService::waitForMatchingService(m, 0) : nullptr;
            OSSafeReleaseNULL(m);
            if (root) {
                defaultSurface = native_legacy_default_surface_create(root, 1920u, 1080u);
                root->release();
                if (defaultSurface) {
                    defaultSurface->retain();
                    memcpy(reinterpret_cast<uint8_t *>(this) + kLegacyDefaultSurface,
                           &defaultSurface, sizeof(defaultSurface));
                }
            }
        }

        /* Keep +0x8c (kMacApiPowerOff) == 0 because slot 469 (setAPIPowerState) is NOT
         * in our 28 owned slots; setting +0x8c = 1 routes WindowServer into base
         * IOMobileFramebufferLegacy::set_api_power_state_gated which hangs waiting on DCP. */

        /* Standard 36-char UUID strictly distinct from internal display (keeps touch on internal panel) */
        setProperty("IOMFBUUID", "7B710F00-4558-5444-5030-000000000001");
        setProperty("external", kOSBooleanTrue);
        setProperty("IOMFBDisableFlip", kOSBooleanFalse);
        setProperty("NormalModeActive", kOSBooleanTrue);
        setProperty("DPColorModeId", activeColorID, 32);
        publishBaselineLimits();
        publishOneLayer();

        hardwareStarted = true;
        native_legacy_hotplug_notify(this, 0u);
        printf("TB710FU ExtDisplay: startHardware ready (defaultSurf=%p)\n", defaultSurface);
        return true;
    }

    void kickSwapQueue() override {
        /* Called by IOMobileFramebufferLegacy on its own workLoop */
        kickOnceLocked();
    }

    void completeCurrentSwap() override {
        native_legacy_parent_complete_current_swap(this);
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        if (!logicalPM || !connected || !request || outputFailed || draining || pendingDpuStop) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], !request ? 1u : (!logicalPM ? 7u : 8u), __ATOMIC_RELAXED);
            return false;
        }
        auto *bytes = reinterpret_cast<const uint8_t *>(request);
        uint32_t updated = 0u, disabled = 0u, bgColor = 0u;
        memcpy(&updated, bytes + kRequestMasks + 0, 4);
        memcpy(&disabled, bytes + kRequestMasks + 4, 4);
        memcpy(&bgColor, bytes + kRequestMasks + 8, 4);

        uint32_t width = 0u, height = 0u;
        getDisplayDimensions(&width, &height);
        if (!width || !height) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 9u, __ATOMIC_RELAXED);
            return false;
        }
        uint32_t dims[2] = {};
        memcpy(dims, bytes + kRequestDims, sizeof(dims));
        if (dims[0] != width || dims[1] != height) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 10u, __ATOMIC_RELAXED);
            return false;
        }

        OSObject *surfaces[4] = {};
        memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
        if (native_legacy_blank_state(updated, disabled, bgColor) ||
            extBackgroundOnlyState(updated, disabled, bgColor)) {
            if (surfaces[0] || surfaces[1] || surfaces[2] || surfaces[3] ||
                !validated.accept(request, nullptr, bgColor)) {
                __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
                __atomic_store_n(&gExtStats[7], 11u, __ATOMIC_RELAXED);
                return false;
            }
            __atomic_fetch_add(&gExtStats[5], 1u, __ATOMIC_RELAXED);
            return true;
        }
        if (!native_legacy_single_layer_state(updated, disabled, bgColor)) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 2u, __ATOMIC_RELAXED);
            return false;
        }

        uint32_t opts[3] = {};
        memcpy(opts, bytes + kRequestOptions, sizeof(opts));
        if (opts[0] || opts[1] || opts[2]) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 12u, __ATOMIC_RELAXED);
            return false;
        }

        OSObject *surface = surfaces[0];
        if (!surface || surfaces[1] || surfaces[2] || surfaces[3] || !surface->metaCast("IOSurface")) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 3u, __ATOMIC_RELAXED);
            return false;
        }
        const uint32_t fmt = native_legacy_surface_format(surface);
        const uint32_t planes = native_legacy_surface_planes(surface);
        const bool isBgra = (fmt == kFormatBGRA && planes == 0u) || (fmt == kFormatBGRAWide && planes <= 1u);
        const bool isHalf = (fmt == kFormatRGhA && planes == 0u);
        if (!isBgra && !isHalf) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], (planes > 1u) ? 4u : 5u, __ATOMIC_RELAXED);
            return false;
        }
        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        const uint64_t sw = native_legacy_surface_width(surface);
        const uint64_t sh = native_legacy_surface_height(surface);
        const uint64_t stride = native_legacy_surface_stride(surface);
        const uint64_t alloc = native_legacy_surface_allocation(surface);
        const uint64_t minRowBytes = sw * (isHalf ? 8ull : 4ull);
        if (!memory || !memory->metaCast("IOMemoryDescriptor") ||
            !sw || !sh || sw > 3840ull || sh > 2160ull ||
            stride < minRowBytes ||
            !native_legacy_surface_bounds(static_cast<uint32_t>(sw), static_cast<uint32_t>(sh),
                                          stride, alloc, memory->getLength()) ||
            !validated.accept(request, surface, bgColor)) {
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], 6u, __ATOMIC_RELAXED);
            return false;
        }
        __atomic_fetch_add(&gExtStats[5], 1u, __ATOMIC_RELAXED);
        return true;
    }

    void create_default_fb_surface() override {
        native_legacy_parent_create_default_surface(this);
    }

    bool getRefreshAttributes(uint64_t *out, bool fixed) override {
        if (!out) return false;
        if (!native_legacy_parent_refresh_attributes(this, out, fixed)) return false;
        const uint64_t interval = cadence.periodQ32;
        const uint64_t machTime = vsyncInterval;
        out[0] = interval;
        out[1] = machTime;
        if (fixed) {
            out[2] = interval;
            out[3] = machTime;
        } else if (activeTimingID) {
            // Bind the non-fixed query to IOAV's alternatives at this size.
            // Preserve the parent's step words; this does not enable VRR.
            const auto limits = selectable;
            out[0] = limits.shortest.periodQ32;
            out[2] = limits.longest.periodQ32;
            nanoseconds_to_absolutetime(limits.shortest.periodNs, &out[1]);
            nanoseconds_to_absolutetime(limits.longest.periodNs, &out[3]);
        }
        return true;
    }

    IOReturn setFrameInfoNotificationState(void *request, bool enable) override {
        if (!enable && request) {
            auto *r = static_cast<unsigned char *>(request);
            bzero(r + kNotifyMask, 4);
            bzero(r + kNotifyLastTime, 8);
        }
        return kIOReturnSuccess;
    }

    IOReturn doSwapInfoNotify(void *request, const void *blob) override {
        auto *r = static_cast<unsigned char *>(request);
        auto *info = static_cast<const ExtSwapInfo *>(blob);
        if (!r || !info) return kIOReturnBadArgument;
        uint32_t mask = 0u;
        memcpy(&mask, r + kNotifyMask, 4);
        uint64_t last = 0ull;
        memcpy(&last, r + kNotifyLastTime, 8);
        io_user_reference_t args[12] = {mask, info->swapID};
        unsigned count = 2u;
        for (unsigned word = 0u; word < 5u; ++word) {
            if (!((mask >> word) & 1u)) continue;
            const uint64_t value = (word == 1u)
                ? ((last && info->words[0] >= last) ? (info->words[0] - last) : 0ull)
                : info->words[word];
            const unsigned need = (mask >> 31) ? 2u : 1u;
            if (count + need > 12u) continue;
            if (need == 2u) {
                args[count++] = static_cast<uint32_t>(value);
                args[count++] = value >> 32;
            } else {
                args[count++] = value;
            }
        }
        if (info->words[0]) memcpy(r + kNotifyLastTime, &info->words[0], 8);
        io_user_reference_t ref[8];
        memcpy(ref, r + kNotifyAsyncReference, sizeof(ref));
        return ExtAsyncHelper::sendAsync(ref, kIOReturnSuccess, args, count, 0);
    }

    bool finfoSupportIOSharedQueue() override { return false; }

    /* CRITICAL ABI FACT on macOS 27.3 (26C5035r):
     * Vtable slot 462 (named collectCompletionReports in the iPadOS ABI table) IS
     * IOMobileFramebufferLegacy::notify_swap_done_gated(uint32_t swapID, ...) on macOS!
     * WindowServer blocks waiting for swap_info + relbuf notifications dispatched here. */
    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *, uint32_t) override {
        auto *self = reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap = nullptr;
        memcpy(&swap, self + kLegacyCurrentSwap, sizeof(swap));
        uint32_t dropped = 0u;
        if (swap) memcpy(&dropped, swap + kRequestDropReasons, 4);
        if (!swap || dropped) return kIOReturnUnsupported;

        const uint64_t nowTs = mach_absolute_time();
        const uint64_t lastIrq = __atomic_load_n(&irqLastAbs, __ATOMIC_ACQUIRE);
        const uint64_t shownTs = (lastIrq && lastIrq <= nowTs && nowTs - lastIrq < vsyncInterval * 2ull)
            ? lastIrq : nowTs;
        memcpy(self + kLegacySwapInfoTime, &shownTs, sizeof(shownTs));

        ExtSwapInfo &info = swapInfo[swapInfoWrite];
        info = {};
        info.swapID = swapID;
        memcpy(&info.words[0], self + kLegacySwapInfoTime, 8);
        memcpy(&info.words[2], swap + kRequestSwapInfoA, 8);
        uint32_t second = 0u;
        memcpy(&second, swap + kRequestSwapInfoB, 4);
        info.words[3] = second;

        void *relbufHead = nullptr;
        memcpy(&relbufHead, self + kRelbufClientsOffset, sizeof(relbufHead));
        if (relbufHead && swapID) {
            (void)native_legacy_relbufinfo_notify_dispatch(this, swapID, shownTs, shownTs);
        }

        uint16_t held = 0u;
        memcpy(&held, self + kLegacySwapInfoHeld, 2);
        if (held) {
            swapInfoWrite = (swapInfoWrite + 1u) % kSwapInfoRing;
            return kIOReturnSuccess;
        }
        for (; swapInfoRead != swapInfoWrite; swapInfoRead = (swapInfoRead + 1u) % kSwapInfoRing) {
            native_legacy_swap_info_dispatch(this, &swapInfo[swapInfoRead]);
        }
        native_legacy_swap_info_dispatch(this, &info);
        return kIOReturnSuccess;
    }

    IOReturn notifyCrcReady(uint32_t) override {
        return kIOReturnSuccess;
    }

    /* Slot 470 on macOS 26C5035r is IOMobileFramebufferLegacy::are_timings_enabled()
     * (const getter). Must return false with ZERO side effects on swap queue state. */
    bool cancelSwapsAfterTimeout() override {
        return false;
    }

    int applyStateRequest(OriginalLegacyStateRequest *request, bool reqPowered) override {
        const int rc = native_legacy_parent_apply_state_request(this, request, reqPowered);
        if (rc == 0 && request && !request->skipPowered)
            updateOutputPowerLocked(request->powered != 0u);
        return rc;
    }

#define NATIVE_EXT_LEAF(slot) \
    __attribute__((noreturn)) void opaque##slot() override { \
        panic("TB710FU ExtDisplay: unadopted legacy slot %u", slot); \
    }
    NATIVE_LEGACY_LEAVES(NATIVE_EXT_LEAF)
#undef NATIVE_EXT_LEAF
};

/* Dynamic OSMetaClass binding to live 26C5035r IOMobileFramebufferLegacy */
Tb710fuExternalDisplay::MetaClass Tb710fuExternalDisplay::gMetaClass;
const OSMetaClass * const Tb710fuExternalDisplay::metaClass = &Tb710fuExternalDisplay::gMetaClass;
const OSMetaClass * const Tb710fuExternalDisplay::superClass = &IOService::gMetaClass;
Tb710fuExternalDisplay::Tb710fuExternalDisplay(const OSMetaClass *meta) : IOMobileFramebufferLegacy(meta) {}
Tb710fuExternalDisplay::~Tb710fuExternalDisplay() {}
const OSMetaClass *Tb710fuExternalDisplay::getMetaClass() const { return &gMetaClass; }
Tb710fuExternalDisplay::MetaClass::MetaClass()
    : OSMetaClass("Tb710fuExternalDisplay", native_tb710fu_legacy_parent(), sizeof(Tb710fuExternalDisplay)) {}
OSDefineBasicStructors(Tb710fuExternalDisplay, IOMobileFramebufferLegacy)
OSDefineOperatorMethods(Tb710fuExternalDisplay)

extern "C" IOService *tb710fu_external_display_allocate(void) {
    Tb710fuExternalDisplay *display = new Tb710fuExternalDisplay;
    if (display) native_tb710fu_ext_adopt(display);
    return display;
}

extern "C" bool tb710fu_ext_display_connected(void) {
    return __atomic_load_n(&gExtStats[0], __ATOMIC_RELAXED) != 0;
}

extern "C" void tb710fu_ext_display_stats(uint32_t out[23]) {
    if (!out) return;
    for (unsigned i = 0; i < 23u; ++i) {
        out[i] = __atomic_load_n(&gExtStats[i], __ATOMIC_RELAXED);
    }
}
