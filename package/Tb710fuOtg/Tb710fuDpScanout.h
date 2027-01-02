/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TB710FU (SM8650) DPU 10.0 INTF_0 -> mdss_dp0 independent external display pipeline.
 *
 * Ordinary streams use non-overlapping blocks. Only an explicit 4HS lease
 * after confirmed dual-DSI stop may borrow LM/PP/DSC0..3 (Tb710fuDpQuad.h).
 *   Internal 4-pipe panel: CTL_0, LM_0..3 (0x44000..0x47000), PP_0..3 (0x69000..0x6c000),
 *                          INTF_1/2 (0x35000/0x36000), VIG0..3 / DMA0..1.
 *   External DP0:          CTL_4 (0x19000), INTF_0 (0x34000, 1 or 2 px/clk),
 *                          Single-pipe (w <= 2560): SSPP_DMA2 (dock) or DMA4 -> LM_4 (0x48000) -> PP_4 (0x6d000).
 *                          Dual-pipe   (w >  2560): SSPP_DMA4+DMA5 (0x2c000/0x2e000) -> LM_4+LM_5 (0x48000/0x49000)
 *                                                   -> PP_4+PP_5 (0x6d000/0x6e000) -> MERGE_3D_2 (0x50000) -> INTF_0.
 *
 * start() scans CTL_0..5 live ownership and refuses to touch any block claimed
 * by the internal display so DP hotplug can never disturb internal scanout.
 */
#pragma once

#include <pexpert/pexpert.h>
#include "../Tb710fuDpApi.h"
#include "Tb710fuDpDsc.h"

extern "C" void tb710fu_governor_policy_changed(void);

namespace DpScanout {

constexpr uint64_t kDpuBase  = 0x0ae01000ULL;
constexpr uint32_t kDpuBytes = 0x8f000u;

/* Non-overlapping SM8650 DPU 10.0 block offsets (relative to 0x0ae01000 = MDSS + 0x1000) */
constexpr uint32_t kSsppVig0  = 0x04000u; /* read-only format/unpack template */
constexpr uint32_t kSsppDma0  = 0x24000u; /* fallback read-only template */
constexpr uint32_t kSsppDma2  = 0x28000u; /* v23.10 CTA dock pipe, when free */
constexpr uint32_t kSsppDma4  = 0x2c000u; /* wide/dual left and dock control */
constexpr uint32_t kSsppDma5  = 0x2e000u; /* right external pipe when w > 2560 */
constexpr uint32_t kCtl0      = 0x15000u;
constexpr uint32_t kCtl4      = 0x19000u;
constexpr uint32_t kIntf0     = 0x34000u;
constexpr uint32_t kLm0       = 0x44000u;
constexpr uint32_t kLm4       = 0x48000u;
constexpr uint32_t kLm5       = 0x49000u;
constexpr uint32_t kMerge3d2  = 0x50000u; /* MERGE_3D_2 pairs PP_4 + PP_5 */
constexpr uint32_t kPp4       = 0x6d000u;
constexpr uint32_t kPp5       = 0x6e000u;
constexpr uint32_t kPp4MuxIdx = 4u;       /* PINGPONG_4 -> INTF_0 */
constexpr uint32_t kPp5MuxIdx = 5u;

/* SSPP registers */
constexpr uint32_t kSsppSrcSize      = 0x000u;
constexpr uint32_t kSsppSrcImgSize   = 0x004u;
constexpr uint32_t kSsppSrcXy        = 0x008u;
constexpr uint32_t kSsppOutSize      = 0x00cu;
constexpr uint32_t kSsppOutXy        = 0x010u;
constexpr uint32_t kSsppSrc0Addr     = 0x014u;
constexpr uint32_t kSsppSrc1Addr     = 0x018u;
constexpr uint32_t kSsppSrc2Addr     = 0x01cu;
constexpr uint32_t kSsppSrc3Addr     = 0x020u;
constexpr uint32_t kSsppSrcYstride0  = 0x024u;
constexpr uint32_t kSsppSrcYstride1  = 0x028u;
constexpr uint32_t kSsppSrcFormat    = 0x030u;
constexpr uint32_t kSrcSolidFill     = 1u << 22; /* +0x30; bit 22 at +0x38 means DEINTERLACE */
constexpr uint32_t kSsppUnpackPat    = 0x034u;
constexpr uint32_t kSsppSrcOpMode    = 0x038u;
constexpr uint32_t kSsppConstColor   = 0x03cu; /* SRC_CONSTANT_COLOR on SM8650 DPU 10.0 */
constexpr uint32_t kSsppUbwcStatic   = 0x044u; /* UBWC_STATIC_CTRL (0 for linear DMA4/5) */
constexpr uint32_t kSsppFetchCfg     = 0x048u;
constexpr uint32_t kSsppDangerLut    = 0x060u;
constexpr uint32_t kSsppSafeLut      = 0x064u;
constexpr uint32_t kSsppQosCtrl      = 0x06cu;
constexpr uint32_t kSsppCreqLut0     = 0x074u;
constexpr uint32_t kSsppCreqLut1     = 0x078u;
constexpr uint32_t kSsppExclRecCtrl  = 0x040u;
constexpr uint32_t kSsppDecimation   = 0x0b4u;
constexpr uint32_t kSsppMultirect    = 0x170u;
constexpr uint32_t kSsppPixExtC0Lr   = 0x100u;
constexpr uint32_t kSsppPixExtC0Tb   = 0x104u;
constexpr uint32_t kSsppPixExtC0Req  = 0x108u;
constexpr uint32_t kSsppPixExtC1Lr   = 0x110u;
constexpr uint32_t kSsppPixExtC1Tb   = 0x114u;
constexpr uint32_t kSsppPixExtC1Req  = 0x118u;
constexpr uint32_t kSsppPixExtC3Lr   = 0x120u;
constexpr uint32_t kSsppPixExtC3Tb   = 0x124u;
constexpr uint32_t kSsppPixExtC3Req  = 0x128u;
constexpr uint32_t kSsppCdpCntl      = 0x134u;
constexpr uint32_t kSsppErrStatus    = 0x138u; /* UBWC_ERROR_STATUS (W1C bit 31) */
constexpr uint32_t kSsppFp16Csc      = 0x200u;
constexpr uint32_t kSsppClkCtrl      = 0x330u;
constexpr uint32_t kSsppUcscCtrl     = 0x700u;

/* Layer Mixer registers */
constexpr uint32_t kLmOpMode         = 0x000u;
constexpr uint32_t kLmOutSize        = 0x004u;
constexpr uint32_t kLmBorderColor0   = 0x008u;
constexpr uint32_t kLmBorderColor1   = 0x010u;
constexpr uint32_t kLmBlend0Op       = 0x020u;
constexpr uint32_t kLmBlend0ConstAlp = 0x024u;

/* PingPong & Merge3D registers */
constexpr uint32_t kPpDitherEn       = 0x0e0u;
constexpr uint32_t kMerge3dMode      = 0x004u;

/* CTL registers (SM8650 DPU 10.0) */
constexpr uint32_t kCtlLayer4        = 0x010u; /* CTL_LAYER(LM_4) */
constexpr uint32_t kCtlTop           = 0x014u;
constexpr uint32_t kCtlFlush         = 0x018u;
constexpr uint32_t kCtlStart         = 0x01cu;
constexpr uint32_t kCtlLayer5        = 0x024u; /* CTL_LAYER(LM_5) */
constexpr uint32_t kCtlSwReset       = 0x030u; /* CTL_SW_RESET */
constexpr uint32_t kCtlLayer4Ext     = 0x050u;
constexpr uint32_t kCtlLayer5Ext     = 0x054u;
constexpr uint32_t kCtlLayer4Ext2    = 0x080u;
constexpr uint32_t kCtlLayer5Ext2    = 0x084u;
constexpr uint32_t kCtlLayer4Ext3    = 0x0b0u;
constexpr uint32_t kCtlLayer5Ext3    = 0x0b4u;
constexpr uint32_t kCtlLayer4Ext4    = 0x0c8u; /* DMA4 -> [3:0] */
constexpr uint32_t kCtlLayer5Ext4    = 0x0ccu; /* DMA5 -> [7:4] */
constexpr uint32_t kCtlMerge3dAct    = 0x0e4u;
constexpr uint32_t kCtlDscAct        = 0x0e8u;
constexpr uint32_t kCtlWbAct         = 0x0ecu;
constexpr uint32_t kCtlCwbAct        = 0x0f0u;
constexpr uint32_t kCtlIntfActive    = 0x0f4u;
constexpr uint32_t kCtlFetchPipeAct  = 0x0fcu;
constexpr uint32_t kCtlMerge3dFlush  = 0x100u;
constexpr uint32_t kCtlIntfFlush     = 0x110u;
constexpr uint32_t kCtlPeriphFlush   = 0x128u;
constexpr uint32_t kCtlIntfMaster    = 0x134u;

constexpr uint32_t kCtlTopActive     = 0xf0000000u; /* CTL_ACTIVE_CTL video mode */
constexpr uint32_t kCtlBorderOut     = 1u << 24;
constexpr uint32_t kCtlFlushLm4      = 1u << 10;
constexpr uint32_t kCtlFlushDma2     = 1u << 24;
constexpr uint32_t kCtlFlushDma4     = 1u << 13;
constexpr uint32_t kCtlFlushDma5     = 1u << 14;
constexpr uint32_t kCtlFlushCtl      = 1u << 17;
constexpr uint32_t kCtlFlushLm5      = 1u << 20;
constexpr uint32_t kCtlFlushMerge3d  = 1u << 23;
constexpr uint32_t kCtlFlushPeriph   = 1u << 30;
constexpr uint32_t kCtlFlushIntf     = 1u << 31;

constexpr uint32_t kFetchBitDma2     = 1u << 2;
constexpr uint32_t kFetchBitDma4     = 1u << 4;
constexpr uint32_t kFetchBitDma5     = 1u << 5;
constexpr uint32_t kMerge3d2Bit      = 1u << 2;

/* INTF_0 registers (interface clock domain) */
constexpr uint32_t kIntfTimingEn     = 0x000u;
constexpr uint32_t kIntfConfig       = 0x004u;
constexpr uint32_t kIntfHsyncCtl     = 0x008u;
constexpr uint32_t kIntfVsyncPerF0   = 0x00cu;
constexpr uint32_t kIntfVsyncPwF0    = 0x014u;
constexpr uint32_t kIntfDispVStartF0 = 0x01cu;
constexpr uint32_t kIntfDispVEndF0   = 0x024u;
constexpr uint32_t kIntfActVStartF0  = 0x02cu;
constexpr uint32_t kIntfActVEndF0    = 0x034u;
constexpr uint32_t kIntfDispHctl     = 0x03cu;
constexpr uint32_t kIntfActHctl      = 0x040u;
constexpr uint32_t kIntfBorderColor  = 0x044u;
constexpr uint32_t kIntfUnderflowClr = 0x048u;
constexpr uint32_t kIntfHsyncSkew    = 0x04cu;
constexpr uint32_t kIntfPolarityCtl  = 0x050u;
constexpr uint32_t kIntfConfig2      = 0x060u;
constexpr uint32_t kIntfDispDataHctl = 0x064u;
constexpr uint32_t kIntfActDataHctl  = 0x068u;
constexpr uint32_t kIntfPanelFormat  = 0x090u;
constexpr uint32_t kIntfFrameLineEn  = 0x0a8u;
constexpr uint32_t kIntfFrameCount   = 0x0acu;
constexpr uint32_t kIntfLineCount    = 0x0b0u;
constexpr uint32_t kIntfMux          = 0x25cu;
constexpr uint32_t kIntfStatus       = 0x26cu;
constexpr uint32_t kIntfStatusActive = 1u;

/* SM8650 dpu_hw_ctl: DMA2 and DMA4 use different CTL_LAYER_EXT banks.
 * The right half of a 4K mode is always DMA5, never a dock route. */
struct Pipe {
    uint32_t id, base, fetch, flush, stageReg;
};
constexpr Pipe kDma2 = {2u, kSsppDma2, kFetchBitDma2, kCtlFlushDma2, kCtlLayer4Ext2};
constexpr Pipe kDma4 = {4u, kSsppDma4, kFetchBitDma4, kCtlFlushDma4, kCtlLayer4Ext4};

// Pattern 1 uses the same eight BGRA columns and 4px frame as Caihong's
// dpDpuStartTestBarsLocked (61f63c4). Never borrow its slot 8: WindowServer
// keeps submitting on 8..10 and the pad owns scratch 11. Under gDp.lock,
// publish one immutable mapping per dock stream. Do not mutate it at flip.
extern "C" uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
extern "C" volatile uint32_t native_ufs_dpu_state;
extern "C" void clean_dcache64(addr64_t addr, unsigned count, int phys);
constexpr unsigned kBarsSlot = 12u;
constexpr uint32_t kBars = 1u, kSolid = 2u, kSourceMask = 3u, kLinearQos = 4u;

struct BarsBuffer {
    IOBufferMemoryDescriptor *memory;
    uint64_t *pages;
    unsigned count;
    uint32_t stride;

    void release() {
        if (pages) IOFreeData(pages, count * sizeof(uint64_t));
        pages = nullptr;
        if (memory) {
            memory->complete();
            OSSafeReleaseNULL(memory);
        }
    }

    // Prepare without the DP lock: wired allocation and painting must never
    // hold up a swap or HPD OUT. The caller releases partial results too.
    bool prepare(uint32_t w, uint32_t h) {
        if (!((w == 1920u && h == 1080u) || (w == 1280u && h == 720u))) return false;
        stride = (w * 4u + 63u) & ~63u;
        const unsigned bytes = (stride * h + 16383u) & ~16383u;
        count = bytes / 4096u;
        memory = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
            bytes, 16384u);
        if (!memory) return false;
        if (memory->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(memory);
            return false;
        }
        auto *pixels = static_cast<uint32_t *>(memory->getBytesNoCopy());
        if (!pixels) return false;
        pages = static_cast<uint64_t *>(IOMallocData(count * sizeof(uint64_t)));
        if (!pages) return false;
        for (unsigned i = 0; i < count; ++i) {
            IOByteCount len = 0;
            const uint64_t pa = memory->getPhysicalSegment(i * 4096u, &len, kIOMemoryMapperNone);
            if (!pa || len < 4096u || (pa & 4095u) || pa >= (1ull << 36)) return false;
            pages[i] = pa;
        }
        constexpr uint32_t colors[8] = {
            0xffebebeb, 0xff00ebeb, 0xffebeb00, 0xff00eb00,
            0xffeb00eb, 0xff0000eb, 0xffeb0000, 0xff101010,
        };
        const uint32_t pitch = stride / 4u;
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t *row = pixels + y * pitch;
            for (uint32_t x = 0; x < w; ++x) {
                const bool edge = y < 4u || y >= h - 4u || x < 4u || x >= w - 4u;
                row[x] = edge ? 0xffffffffu : colors[x * 8u / w];
            }
        }
        memset(pixels + pitch * h, 0, bytes - stride * h);
        clean_dcache64(reinterpret_cast<addr64_t>(pixels), bytes, 0);
        return true;
    }
};

// 0 selects the mode default. 3 is the old mixer-local layout, for A/B only.
enum Layout : uint32_t { Single = 1, Shared = 2, Local = 3 };

struct State {
    MmioRegion dpu;
    bool mapped;
    volatile uint32_t active;
    volatile uint32_t stopping;
    bool detachSubmitted;
    bool detachLatched;
    bool ctlResetPending;
    uint8_t stopTimeoutLogged;
    bool dual, quad;
    bool legacyPorch;
    bool localSplit;
    Layout requestedLayout;
    bool dock;
    Pipe pipe;
    uint32_t requestedPipe; /* only consumed with a real, backed frame */
    uint32_t prevExcl, prevMulti;
    BarsBuffer bars;
    uint32_t barsIova;
    uint32_t requestedPattern, appliedPattern, patternFrame;
    bool patternSettling;
    uint32_t outW;
    uint32_t outH;
    uint32_t curIova;
    uint32_t safeIova;
    uint32_t curStride;
    bool solid, firstContent, repairing;
    uint32_t repairFrame, repairs, lastRouteFault;
    uint32_t srcFmt;
    uint32_t unpackPat;
    uint32_t opModeBase;
    uint32_t fetchCfg;
    uint32_t dangerLut;
    uint32_t safeLut;
    uint32_t qosCtrl;
    uint32_t creqLut0;
    uint32_t creqLut1;
    uint32_t clkCtrl;
    uint32_t dmaErrs;
    uint32_t ownerGuardMask; /* bit0=ctl4/intf0, bit1=lm4/5, bit2=dma2/4/5, bit3=pp4/5 */
    uint32_t panelCtlMask;   /* bitmask of CTL_0..5 with active INTF_1/2 */
    volatile uint32_t liveFlips;
    volatile uint32_t inFlip;
};

static State gScanout = {};

static inline uint32_t rd(uint32_t off) { return gScanout.dpu.va[off / 4u]; }
static inline void wr(uint32_t off, uint32_t v) { gScanout.dpu.va[off / 4u] = v; barrier(); }

static bool ensureMapped() {
    if (gScanout.mapped) return true;
    if (!mapMmio(gScanout.dpu, kDpuBase, kDpuBytes)) return false;
    gScanout.mapped = true;
    return true;
}

static bool isActive() {
    return __atomic_load_n(&gScanout.active, __ATOMIC_ACQUIRE) != 0u;
}

static inline bool isStopping() {
    return __atomic_load_n(&gScanout.stopping, __ATOMIC_ACQUIRE) != 0u;
}

static uint32_t frameCount() {
    if (!gScanout.mapped || !isActive()) return 0u;
    return rd(kIntf0 + kIntfFrameCount);
}

static void readHwDiag(uint32_t out[6]) {
    for (int i = 0; i < 6; ++i) out[i] = 0u;
    if (!gScanout.mapped || !isActive()) return;
    out[0] = rd(kCtl4 + kCtlFlush);
    out[1] = rd(kCtl4 + kCtlFetchPipeAct);
    out[2] = rd(kIntf0 + kIntfFrameCount);
    out[3] = rd(kIntf0 + kIntfLineCount);
    out[4] = rd(gScanout.pipe.base + kSsppSrc0Addr);
    out[5] = rd(gScanout.pipe.base + kSsppSrcOpMode);
}

static bool flushPending() {
    if (!gScanout.mapped || !isActive()) return false;
    // CTL4 belongs exclusively to this output. A completed SSPP transfer
    // alone says nothing about the mixer pair, merger or INTF transaction.
    return rd(kCtl4 + kCtlFlush) != 0u;
}

static uint32_t checkOwnership(bool dual, const Pipe &pipe) {
    uint32_t panelMask = 0u;
    uint32_t busy = 0u;
    const uint32_t wantFetch = pipe.fetch | (dual ? kFetchBitDma5 : 0u);
    for (uint32_t c = 0; c < 6u; ++c) {
        const uint32_t base = kCtl0 + c * 0x1000u;
        const uint32_t intfAct = rd(base + kCtlIntfActive);
        const uint32_t wb = rd(base + kCtlWbAct) | rd(base + kCtlCwbAct);
        if (!intfAct && !wb) continue;
        if (intfAct & 0x06u) panelMask |= (1u << c);
        if (c == 4u && (wb || (intfAct & ~0x01u))) busy |= 1u;
        if (c != 4u) {
            if (intfAct & 0x01u) busy |= 1u;
            if (rd(base + kCtlMerge3dAct) & kMerge3d2Bit) busy |= 8u;
            if (rd(base + kCtlFetchPipeAct) & wantFetch) busy |= 4u;
            if (rd(base + kCtlLayer4) & ~kCtlBorderOut) busy |= 2u;
            if (rd(base + kCtlLayer4Ext2) || rd(base + kCtlLayer4Ext4)) busy |= 2u;
            // A solo source owns both rectangles. Reject a stale/missing FETCH
            // bit if another mixer still stages this pipe (rect0 or rect1).
            for (unsigned lm = 0; lm < 6; ++lm) {
                const uint32_t layer = rd(base + pipe.stageReg - 16u + 4u * lm);
                const uint32_t rectMask = pipe.id == 2u ? 0x000f000fu : 0x00000f0fu;
                if (layer & rectMask) busy |= 4u;
                if (dual && (layer & 0xf0f0u)) busy |= 4u;
            }
            if (dual) {
                if (rd(base + kCtlLayer5) & ~kCtlBorderOut) busy |= 2u;
                if (rd(base + kCtlLayer5Ext2) || rd(base + kCtlLayer5Ext4)) busy |= 2u;
            }
        }
    }
    const uint32_t mux1 = rd(0x35000u + kIntfMux) & 0xfu;
    const uint32_t mux2 = rd(0x36000u + kIntfMux) & 0xfu;
    if (mux1 == kPp4MuxIdx || mux2 == kPp4MuxIdx ||
        (dual && (mux1 == kPp5MuxIdx || mux2 == kPp5MuxIdx))) {
        busy |= 8u;
    }
    gScanout.panelCtlMask = panelMask;
    gScanout.ownerGuardMask = busy;
    return busy;
}

static Layout layout() {
    if (!gScanout.dual) return Single;
    return gScanout.localSplit ? Local : Shared;
}

// On source-split DPU both mixers receive the same pair at stage 0.
// Each clips its own half of the common destination coordinate space.
static uint32_t layerMask(const Pipe &pipe, Layout route, bool right) {
    if (route == Shared) return 0x22u;
    if (right) return route == Local ? 0x20u : 0u;
    return pipe.id == 4u ? 2u : 0u;
}

static uint32_t dstX(uint32_t srcX) {
    return layout() == Shared ? srcX : 0u;
}

static void routeLeft(const Pipe &pipe, bool dual) {
    wr(kCtl4 + kCtlFetchPipeAct, pipe.fetch | (dual ? kFetchBitDma5 : 0u));
    wr(kCtl4 + kCtlLayer4Ext2, pipe.id == 2u ? 2u : 0u);
    wr(kCtl4 + kCtlLayer4Ext4, layerMask(pipe, layout(), false));
}

static void captureInherited(const Pipe &pipe) {
    gScanout.prevExcl = rd(pipe.base + kSsppExclRecCtrl);
    gScanout.prevMulti = rd(pipe.base + kSsppMultirect);
}

static void programPipe(uint32_t sspp, uint32_t srcX, uint32_t sliceW, uint32_t fullW, uint32_t h,
                        uint32_t iova, uint32_t stride, bool solidFill, uint32_t pattern = 0u) {
    /* Caller must supply mapped backing even for constant fill. */
    const uint32_t sliceSize = (h << 16) | sliceW;
    wr(sspp + kSsppSrcSize, sliceSize);
    wr(sspp + kSsppSrcImgSize, (h << 16) | fullW);
    wr(sspp + kSsppSrcXy, srcX);
    wr(sspp + kSsppOutSize, sliceSize);
    wr(sspp + kSsppOutXy, dstX(srcX));
    wr(sspp + kSsppSrc0Addr, iova);
    wr(sspp + kSsppSrc1Addr, 0u);
    wr(sspp + kSsppSrc2Addr, 0u);
    wr(sspp + kSsppSrc3Addr, 0u);
    wr(sspp + kSsppSrcYstride0, stride);
    wr(sspp + kSsppSrcYstride1, 0u);
    wr(sspp + kSsppSrcFormat, gScanout.srcFmt | (solidFill ? kSrcSolidFill : 0u));
    wr(sspp + kSsppUnpackPat, gScanout.unpackPat);
    wr(sspp + kSsppConstColor, (pattern & kSourceMask) == kSolid ? 0xffff00ffu : 0u);
    wr(sspp + kSsppUbwcStatic, 0u);
    wr(sspp + kSsppFetchCfg, gScanout.fetchCfg);
    // Same index selection as opd2404_dpu_setup_pipe_qos: TB710FU live.dtb
    // sde-{danger,safe}-lut[1] (linear, landscape), creq-lut[0] (1:1).
    // Do not change speculative prefetch, global VBIF or the panel's votes.
    const bool linear = (pattern & kLinearQos) != 0u;
    wr(sspp + kSsppDangerLut, linear ? 0xffffu : gScanout.dangerLut);
    wr(sspp + kSsppSafeLut, linear ? 0xfff0u : gScanout.safeLut);
    wr(sspp + kSsppQosCtrl, gScanout.qosCtrl | (linear ? 1u : 0u));
    wr(sspp + kSsppCreqLut0, linear ? 0x44556666u : gScanout.creqLut0);
    wr(sspp + kSsppCreqLut1, linear ? 0x112233u : gScanout.creqLut1);
    // This source occupies one rectangle, including on each half of a split
    // mode. A CTL reset does not establish SSPP_RECT_SOLO for a reused pipe.
    wr(sspp + kSsppExclRecCtrl, 0u);
    wr(sspp + kSsppDecimation, 0u);
    wr(sspp + kSsppMultirect, 0u);
    /* Required whenever OP_PE_OVERRIDE (bit 31) is set; cold-reset DMA4/5 has REQ=0. */
    wr(sspp + kSsppPixExtC0Lr, 0u);
    wr(sspp + kSsppPixExtC0Tb, 0u);
    wr(sspp + kSsppPixExtC0Req, sliceSize);
    wr(sspp + kSsppPixExtC1Lr, 0u);
    wr(sspp + kSsppPixExtC1Tb, 0u);
    wr(sspp + kSsppPixExtC1Req, sliceSize);
    wr(sspp + kSsppPixExtC3Lr, 0u);
    wr(sspp + kSsppPixExtC3Tb, 0u);
    wr(sspp + kSsppPixExtC3Req, sliceSize);
    /* Keep CDP speculative prefetch disabled on linear external pipes. */
    wr(sspp + kSsppCdpCntl, 0u);
    wr(sspp + kSsppErrStatus, 1u << 31);
    wr(sspp + kSsppFp16Csc, 0u);
    if (sspp != kSsppDma2) wr(sspp + kSsppUcscCtrl, 0u);
    wr(sspp + kSsppClkCtrl, gScanout.clkCtrl);
    wr(sspp + kSsppSrcOpMode, gScanout.opModeBase);
}

// Linux dpu_hw_{lm,intf,util}: free-running single-frame signatures, input
// 0 at LM and input 1 at the encoder. STATUS, not a nonzero CRC, marks data.
constexpr uint32_t kLmMisr = kLm4 + 0x310u;
constexpr uint32_t kRightMisr = kLm5 + 0x310u;
constexpr uint32_t kIntfMisr = kIntf0 + 0x180u;
constexpr uint32_t kMisrClear = 1u << 10;
constexpr uint32_t kMisrEnable = 1u << 8;
constexpr uint32_t kMisrStatus = 1u << 9;

static void armSignatures(bool dual) {
    constexpr uint32_t freeRun = (1u << 31) | kMisrEnable | 1u;
    wr(kLmMisr, kMisrClear);
    if (dual) wr(kRightMisr, kMisrClear);
    wr(kIntfMisr, kMisrClear);
    wr(kLmMisr, freeRun);
    if (dual) wr(kRightMisr, freeRun);
    wr(kIntfMisr, freeRun | (1u << 24));
}

struct PixelDiag {
    uint32_t pipe, request, beforeExcl, beforeMulti, format, stride;
    uint32_t fetch, ext2, ext4, mux, frame, valid, lm, intf;
    uint32_t requested, applied, addr, color, qos, safe, creqLo, creqHi;
    uint32_t rightLm, merge, rightRoute, rightAddr, rightX, rightDstX, leftSize, rightSize;
};

// Caller holds gDp.lock and checks pixel0_clk; never touch a detached block.
static PixelDiag pixelDiag() {
    PixelDiag p = {};
    if (!gScanout.mapped || !isActive() || isStopping()) return p;
    p.pipe = gScanout.pipe.id;
    p.request = gScanout.requestedPipe;
    p.beforeExcl = gScanout.prevExcl;
    p.beforeMulti = gScanout.prevMulti;
    p.format = rd(gScanout.pipe.base + kSsppSrcFormat);
    p.stride = rd(gScanout.pipe.base + kSsppSrcYstride0);
    p.fetch = rd(kCtl4 + kCtlFetchPipeAct);
    p.ext2 = rd(kCtl4 + kCtlLayer4Ext2);
    p.ext4 = rd(kCtl4 + kCtlLayer4Ext4);
    p.mux = rd(kIntf0 + kIntfMux);
    p.requested = gScanout.requestedPattern;
    p.applied = gScanout.appliedPattern;
    const uint32_t base = gScanout.pipe.base;
    p.addr = rd(base + kSsppSrc0Addr);
    p.color = rd(base + kSsppConstColor);
    p.qos = rd(base + kSsppQosCtrl);
    p.safe = rd(base + kSsppSafeLut);
    p.creqLo = rd(base + kSsppCreqLut0);
    p.creqHi = rd(base + kSsppCreqLut1);
    p.merge = rd(kMerge3d2 + kMerge3dMode);
    p.rightRoute = rd(kCtl4 + kCtlLayer5Ext4);
    p.leftSize = rd(kLm4 + kLmOutSize);
    p.frame = frameCount();
    const uint32_t ready = kMisrEnable | kMisrStatus;
    if (gScanout.dual) {
        p.rightAddr = rd(kSsppDma5 + kSsppSrc0Addr);
        p.rightX = rd(kSsppDma5 + kSsppSrcXy);
        p.rightDstX = rd(kSsppDma5 + kSsppOutXy);
        p.rightSize = rd(kLm5 + kLmOutSize);
        if ((rd(kRightMisr) & ready) == ready) {
            p.rightLm = rd(kRightMisr + 4u);
            p.valid |= 4u;
        }
    }
    if ((rd(kLmMisr) & ready) == ready) {
        p.lm = rd(kLmMisr + 4u);
        p.valid |= 1u;
    }
    if ((rd(kIntfMisr) & ready) == ready) {
        p.intf = rd(kIntfMisr + 4u);
        p.valid |= 2u;
    }
    // Discard the transition frame and the first full-frame MISR sample.
    if (gScanout.patternSettling && p.frame - gScanout.patternFrame >= 2u && !flushPending())
        gScanout.patternSettling = false;
    if (p.frame != frameCount() || flushPending() || p.applied != p.requested ||
        layout() != gScanout.requestedLayout || p.request != p.pipe || gScanout.patternSettling) p.valid = 0u;
    return p;
}

#include "Tb710fuDpQuad.h"

/* Two-stage DPU teardown (adapted from UniXNU-sheng PR #335):
 *   Stage 1 (with pixel0_clk & INTF_0 still running): detach the source pipes and LM4/5
 *     while keeping CTL_INTF_ACTIVE / CTL_INTF_MASTER intact so the next VSync
 *     latches an empty mixer and clears CTL_FLUSH.
 *   Stage 2: stop INTF_0, wait for INTF_STATUS idle, assert CTL_SW_RESET (0x30)
 *     and wait for hardware self-clear, then clear routing and release ownership.
 * Returns false if hardware has not drained yet; callers must NOT unmap SMMU
 * slots or cut pixel0_clk until stop() returns true. */
static bool stop() {
    tb710fu_ext_vblank_enable(false);
    if (!isActive()) {
        __atomic_store_n(&gScanout.stopping, 0u, __ATOMIC_RELEASE);
        return true;
    }
    if (!gScanout.mapped) return false;

    __atomic_store_n(&gScanout.stopping, 1u, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < 500u && __atomic_load_n(&gScanout.inFlip, __ATOMIC_SEQ_CST) != 0u; ++i) {
        IODelay(20);
    }
    // Keep ownership and reject new submissions until a subsequent stop can drain.
    if (__atomic_load_n(&gScanout.inFlip, __ATOMIC_SEQ_CST) != 0u) return false;

    if (!gScanout.detachSubmitted) {
        gScanout.detachSubmitted = true;
        gScanout.detachLatched = false;
        gScanout.ctlResetPending = false;
        gScanout.stopTimeoutLogged = 0u;

        if (gScanout.quad) Quad::layers(false);
        wr(kLmMisr, 0u);
        if (gScanout.dual) {
            wr(kRightMisr, 0u);
            wr(kLm5 + kLmOpMode, 0u);
        }
        wr(kIntfMisr, 0u);
        // The old split must latch OFF while INTF0 can still generate a
        // boundary. CTL_SW_RESET alone does not retire MERGE_3D shadow state.
        wr(kMerge3d2 + kMerge3dMode, 0u);
        wr(kCtl4 + kCtlMerge3dAct, 0u);
        wr(kCtl4 + kCtlMerge3dFlush, kMerge3d2Bit);
        wr(kCtl4 + kCtlIntfFlush, 1u);
        wr(kCtl4 + kCtlPeriphFlush, 1u);
        wr(kCtl4 + kCtlLayer4, 0u);
        wr(kCtl4 + kCtlLayer5, 0u);
        wr(kCtl4 + kCtlLayer4Ext, 0u);
        wr(kCtl4 + kCtlLayer5Ext, 0u);
        wr(kCtl4 + kCtlLayer4Ext2, 0u);
        wr(kCtl4 + kCtlLayer5Ext2, 0u);
        wr(kCtl4 + kCtlLayer4Ext3, 0u);
        wr(kCtl4 + kCtlLayer5Ext3, 0u);
        wr(kCtl4 + kCtlLayer4Ext4, 0u);
        wr(kCtl4 + kCtlLayer5Ext4, 0u);
        wr(kCtl4 + kCtlFetchPipeAct, 0u);

        if (rd(kIntf0 + kIntfTimingEn) & 1u) {
            // A disconnect may overlap a pending source handoff. Do not
            // drop the previous pipe's outstanding flush when detaching.
            const uint32_t retiring = rd(kCtl4 + kCtlFlush) &
                (kCtlFlushDma2 | kCtlFlushDma4 | kCtlFlushDma5 | kCtlFlushLm5);
            const uint32_t detachFlush = retiring | gScanout.pipe.flush | kCtlFlushLm4 | kCtlFlushCtl |
                                         kCtlFlushMerge3d | kCtlFlushIntf | kCtlFlushPeriph |
                                         (gScanout.dual ? (kCtlFlushDma5 | kCtlFlushLm5) : 0u);
            wr(kCtl4 + kCtlFlush, detachFlush | (gScanout.quad ? Quad::pipes | Quad::commonFlush : 0u));
        } else {
            gScanout.detachLatched = true;
        }
    }

    bool idle = false;
    for (unsigned ms = 0; ms < 80u; ++ms) {
        if (!gScanout.detachLatched) {
            const bool flushDone = (rd(kCtl4 + kCtlFlush) == 0u) && (rd(kCtl4 + kCtlFetchPipeAct) == 0u);
            const bool intfOff = !(rd(kIntf0 + kIntfTimingEn) & 1u) &&
                                 !(rd(kIntf0 + kIntfStatus) & kIntfStatusActive);
            if (flushDone || intfOff) {
                gScanout.detachLatched = true;
            }
        }
        if (gScanout.detachLatched) {
            if (rd(kIntf0 + kIntfTimingEn) & 1u) {
                wr(kIntf0 + kIntfFrameLineEn, 0u);
                wr(kIntf0 + kIntfTimingEn, 0u);
            }
            if (!(rd(kIntf0 + kIntfTimingEn) & 1u) &&
                !(rd(kIntf0 + kIntfStatus) & kIntfStatusActive)) {
                idle = true;
                break;
            }
        }
        IODelay(1000);
    }
    if (!idle) {
        if (!(gScanout.stopTimeoutLogged & 1u)) {
            gScanout.stopTimeoutLogged |= 1u;
            printf("TB710FU DP Scanout: stop timeout d=%u ctl4=%x/%x/%x/%x i0=%x/%x\n",
                   gScanout.detachLatched ? 1u : 0u,
                   rd(kCtl4 + kCtlFlush), rd(kCtl4 + kCtlFetchPipeAct),
                   rd(kCtl4 + kCtlIntfActive), rd(kCtl4 + kCtlIntfMaster),
                   rd(kIntf0 + kIntfTimingEn), rd(kIntf0 + kIntfStatus));
        }
        return false;
    }

    if (!gScanout.ctlResetPending) {
        gScanout.ctlResetPending = true;
        wr(kCtl4 + kCtlSwReset, 1u);
    }
    bool resetDone = false;
    for (unsigned i = 0; i < 400u; ++i) {
        if ((rd(kCtl4 + kCtlSwReset) & 1u) == 0u) {
            resetDone = true;
            break;
        }
        IODelay(5);
    }
    if (!resetDone) {
        if (!(gScanout.stopTimeoutLogged & 2u)) {
            gScanout.stopTimeoutLogged |= 2u;
            printf("TB710FU DP Scanout: CTL_4 SW_RESET timeout rst=%x\n", rd(kCtl4 + kCtlSwReset));
        }
        return false;
    }

    wr(kCtl4 + kCtlMerge3dAct, 0u);
    wr(kCtl4 + kCtlIntfActive, 0u);
    wr(kCtl4 + kCtlIntfMaster, 0u);
    wr(gScanout.pipe.base + kSsppFp16Csc, 0u);
    if (gScanout.pipe.id == 4u) wr(kSsppDma4 + kSsppUcscCtrl, 0u);
    if (gScanout.dual) {
        wr(kSsppDma5 + kSsppFp16Csc, 0u);
        wr(kSsppDma5 + kSsppUcscCtrl, 0u);
    }
    wr(kIntf0 + kIntfMux, 0x000f000fu); /* unbind INTF_0 */

    if (gScanout.quad) {
        Quad::restore();
        gScanout.quad = false;
    }
    // The old frame can remain in flight across a source change. Retire
    // slot 12 only after detach, INTF idle and CTL reset have all completed.
    if (gScanout.bars.memory) {
        if (!native_ufs_dpu_map(kBarsSlot, nullptr, 0u)) return false;
        gScanout.bars.release();
        gScanout.barsIova = 0u;
    }
    gScanout.requestedPattern = gScanout.appliedPattern = 0u;
    gScanout.patternSettling = false;
    gScanout.dual = false;
    gScanout.localSplit = false;
    gScanout.requestedLayout = Single;
    gScanout.repairing = false;
    gScanout.dock = false;
    gScanout.requestedPipe = 0u;
    gScanout.curIova = 0u;
    gScanout.safeIova = 0u;
    gScanout.curStride = 0u;
    gScanout.detachSubmitted = false;
    gScanout.detachLatched = false;
    gScanout.ctlResetPending = false;
    gScanout.stopTimeoutLogged = 0u;
    __atomic_store_n(&gScanout.active, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gScanout.stopping, 0u, __ATOMIC_SEQ_CST);
    tb710fu_governor_policy_changed();
    return true;
}

/* DP MSA is in pixels; both timing generators count interface clocks. Keep
 * their porches in the same units as active video, including in TPG mode. */
struct IntfTiming {
    uint32_t total, sync, hctl, vStart, vEnd;
};

static IntfTiming intfTiming(const Tb710fuDpTiming &m, bool singlePixel, bool alignEnd = false) {
    const uint32_t ppc = singlePixel ? 1u : 2u;
    const uint32_t active = m.h_active / ppc;
    const uint32_t front = alignEnd ? 0u : m.h_front_porch / ppc;
    const uint32_t sync = m.h_sync_width / ppc;
    const uint32_t blank = m.h_blank / ppc;
    const uint32_t start = blank - front;
    const uint32_t total = active + blank;
    const uint32_t vStart = alignEnd ? m.v_blank : m.v_blank - m.v_front_porch;
    return {total, sync, ((start + active - 1u) << 16) | start,
            vStart * total + start, (vStart + m.v_active) * total - front - 1u};
}

// One topology commit for start, the first real desktop and bounded replay.
// Always flush the merger, even when switching to bypass (ShengDp.cpp).
static void commitRoute(const Pipe &pipe, bool dual, uint32_t w, uint32_t h, uint32_t retiring) {
    const uint32_t sliceW = dual ? w / 2u : w;
    // Mixer sizes remain local even when destination coordinates are shared.
    wr(kLm4 + kLmOpMode, 0u);
    wr(kLm4 + kLmOutSize, (h << 16) | sliceW);
    wr(kLm4 + kLmBorderColor0, 0u);
    wr(kLm4 + kLmBorderColor1, 0u);
    wr(kLm4 + kLmBlend0ConstAlp, 0x00ff0000u);
    wr(kLm4 + kLmBlend0Op, 0x00000400u);
    if (dual) {
        wr(kLm5 + kLmOpMode, 1u << 31); /* right half of split LM pair */
        wr(kLm5 + kLmOutSize, (h << 16) | (w - sliceW));
        wr(kLm5 + kLmBorderColor0, 0u);
        wr(kLm5 + kLmBorderColor1, 0u);
        wr(kLm5 + kLmBlend0ConstAlp, 0x00ff0000u);
        wr(kLm5 + kLmBlend0Op, 0x00000400u);
    }

    wr(kPp4 + kPpDitherEn, 0u);
    if (dual) wr(kPp5 + kPpDitherEn, 0u);
    wr(kMerge3d2 + kMerge3dMode, dual ? 3u : 0u);
    wr(kIntf0 + kIntfMux, 0x000f0004u);
    wr(kCtl4 + kCtlTop, kCtlTopActive);
    wr(kCtl4 + kCtlDscAct, 0u);
    wr(kCtl4 + kCtlWbAct, 0u);
    wr(kCtl4 + kCtlCwbAct, 0u);
    wr(kCtl4 + kCtlMerge3dAct, dual ? kMerge3d2Bit : 0u);
    wr(kCtl4 + kCtlIntfActive, 1u);
    wr(kCtl4 + kCtlIntfMaster, 1u);
    routeLeft(pipe, dual);

    wr(kCtl4 + kCtlLayer4, kCtlBorderOut);
    wr(kCtl4 + kCtlLayer4Ext, 0u);
    wr(kCtl4 + kCtlLayer4Ext3, 0u);
    wr(kCtl4 + kCtlLayer5, dual ? kCtlBorderOut : 0u);
    wr(kCtl4 + kCtlLayer5Ext, 0u);
    wr(kCtl4 + kCtlLayer5Ext2, 0u);
    wr(kCtl4 + kCtlLayer5Ext3, 0u);
    wr(kCtl4 + kCtlLayer5Ext4, layerMask(pipe, layout(), true));

    wr(kCtl4 + kCtlMerge3dFlush, kMerge3d2Bit);
    wr(kCtl4 + kCtlIntfFlush, 1u);
    wr(kCtl4 + kCtlPeriphFlush, 1u);
    const uint32_t pair = dual ? (kCtlFlushDma5 | kCtlFlushLm5) : 0u;
    wr(kCtl4 + kCtlFlush, pipe.flush | retiring | pair | kCtlFlushLm4 | kCtlFlushCtl |
                          kCtlFlushMerge3d | kCtlFlushPeriph | kCtlFlushIntf);
    wr(kCtl4 + kCtlStart, 1u);
}

// Read only fields programmed by this controller. MISR=0 is a valid image.
static uint32_t routeFaults() {
    const auto &s = gScanout;
    if (!s.mapped || !isActive() || isStopping()) return 0x80u;
    const uint32_t split = s.dual ? s.outW / 2u : s.outW;
    const uint32_t size = (s.outH << 16) | split;
    uint32_t faults = 0;
    if (!(rd(kIntf0 + kIntfTimingEn) & 1u) || !(rd(kCtl4 + kCtlIntfActive) & 1u) ||
        (rd(kIntf0 + kIntfMux) & 15u) != kPp4MuxIdx) faults |= 1u;
    if (rd(kCtl4 + kCtlFetchPipeAct) != (s.pipe.fetch | (s.dual ? kFetchBitDma5 : 0u)) ||
        rd(kCtl4 + kCtlLayer4Ext2) != (s.pipe.id == 2u ? 2u : 0u) ||
        rd(kCtl4 + kCtlLayer4Ext4) != layerMask(s.pipe, layout(), false) ||
        rd(kLm4 + kLmOutSize) != size) faults |= 2u;
    if (rd(kCtl4 + kCtlLayer5Ext4) != layerMask(s.pipe, layout(), true) ||
        (s.dual && (rd(kLm5 + kLmOutSize) != size || !(rd(kLm5 + kLmOpMode) & (1u << 31)))))
        faults |= 4u;
    if ((rd(kCtl4 + kCtlMerge3dAct) & kMerge3d2Bit) != (s.dual ? kMerge3d2Bit : 0u) ||
        (rd(kMerge3d2 + kMerge3dMode) & 7u) != (s.dual ? 3u : 0u)) faults |= 8u;
    auto wrongSource = [&](uint32_t base, uint32_t x) {
        return rd(base + kSsppSrc0Addr) != s.curIova || rd(base + kSsppSrcXy) != x ||
               rd(base + kSsppOutXy) != dstX(x) || rd(base + kSsppSrcSize) != size ||
               rd(base + kSsppOutSize) != size || (rd(base + kSsppSrcYstride0) & 0xffffu) != s.curStride;
    };
    if (wrongSource(s.pipe.base, 0u)) faults |= 16u;
    if (s.dual && wrongSource(kSsppDma5, split)) faults |= 32u;
    return faults;
}

// Under gDp.lock. Retain both old and new buffers until a later complete
// frame has validated the replay. Never spin, retrain, or steal another CTL.
static bool routeSettled() {
    auto &s = gScanout;
    if (!isActive() || isStopping() || flushPending() ||
        (s.repairing && frameCount() == s.repairFrame)) return false;
    if (s.quad) return Quad::settled(); // never replay the dual-pipe topology here
    const uint32_t fault = routeFaults();
    if (!fault) {
        s.repairing = false;
        return true;
    }
    s.lastRouteFault = fault;
    if (s.repairing || checkOwnership(s.dual, s.pipe)) return false;
    const uint32_t slice = s.dual ? s.outW / 2u : s.outW;
    programPipe(s.pipe.base, 0u, slice, s.outW, s.outH, s.curIova, s.curStride, s.solid, s.appliedPattern);
    if (s.dual) programPipe(kSsppDma5, slice, slice, s.outW, s.outH, s.curIova, s.curStride, s.solid);
    commitRoute(s.pipe, s.dual, s.outW, s.outH, 0u);
    if (!(rd(kIntf0 + kIntfTimingEn) & 1u)) wr(kIntf0 + kIntfTimingEn, 1u);
    s.repairFrame = frameCount();
    s.repairing = true;
    ++s.repairs;
    return false;
}

static bool start(const Tb710fuDpTiming &m, uint32_t iova, uint32_t stride, bool solidBlack,
                  bool singlePixel = false, Layout restore = Single, bool legacyPorch = false, bool quad = false) {
    const uint32_t w = m.h_active;
    const uint32_t h = m.v_active;
    if (w < 640u || h < 480u || w > 3840u || h > 2160u) return false;
    if (m.h_blank <= m.h_front_porch + m.h_sync_width ||
        m.v_blank <= m.v_front_porch + m.v_sync_width) return false;
    if (!iova || (w & 1u) || stride < w * 4u || stride > 0xffffu ||
        (uint64_t)stride * h > (32ull << 20)) return false;
    if (!ensureMapped()) return false;

    if (quad && (w != DpDsc::width || h != DpDsc::height || m.pixel_clock_khz != 1188000 ||
                 m.timing_key != 118 || singlePixel || legacyPorch)) return false;
    const bool dual = !quad && (w > 2560u || restore != Single);
    if (isActive() && !stop()) {
        printf("TB710FU DP Scanout: start refused while previous stop pending\n");
        return false;
    }

    // The single-pixel CTA path is restricted by singlePixelDock() in DP.
    // Prefer the v23.10 fetch path, never borrow it from the internal panel.
    const bool dock = singlePixel && !dual;
    const Pipe &pipe = dock && !checkOwnership(false, kDma2) ? kDma2 : kDma4;
    const uint32_t busy = checkOwnership(dual, pipe);
    if (busy != 0u) {
        printf("TB710FU DP Scanout: ABORT DPU collision guard=0x%x panelCtl=0x%x dual=%d\n",
               busy, gScanout.panelCtlMask, dual ? 1 : 0);
        return false;
    }

    /* Always program explicit linear BGRA8888 format/unpack (VIG0 may be
     * actively scanning UBWC4 with swapped R/B unpack pattern); inherit only ABL-tuned
     * SM8650 QoS/LUT/CDP/CLK defaults from VIG0. */
    const uint32_t tmpl = (rd(kSsppVig0 + kSsppSrcFormat) != 0u) ? kSsppVig0 : kSsppDma0;
    uint32_t fetchCfg = rd(tmpl + kSsppFetchCfg) & ~(3u << 18);
    if (fetchCfg == 0u) fetchCfg = 0x87u;
    gScanout.srcFmt     = 0x000237ffu;
    gScanout.unpackPat  = 0x03020001u;
    gScanout.opModeBase = 0x80000000u;
    gScanout.fetchCfg   = fetchCfg;
    gScanout.dangerLut  = rd(kSsppVig0 + kSsppDangerLut);
    gScanout.safeLut    = rd(kSsppVig0 + kSsppSafeLut);
    gScanout.qosCtrl    = rd(kSsppVig0 + kSsppQosCtrl);
    gScanout.creqLut0   = rd(kSsppVig0 + kSsppCreqLut0);
    gScanout.creqLut1   = rd(kSsppVig0 + kSsppCreqLut1);
    gScanout.clkCtrl    = rd(kSsppVig0 + kSsppClkCtrl);

    if (quad && !Quad::borrow()) return false;
    gScanout.quad = quad;
    gScanout.safeIova = iova;
    const uint32_t effIova = iova;
    const uint32_t effStride = stride;
    const bool useBlack = solidBlack;
    const uint32_t sliceW = dual ? (w / 2u) : w;

    wr(kIntf0 + kIntfTimingEn, 0u);
    IODelay(1000);

    /* 1. Program the selected left pipe (and DMA5 for dual-LM). */
    gScanout.pipe = pipe;
    gScanout.dual = dual;
    gScanout.localSplit = dual && restore == Local;
    gScanout.requestedLayout = layout();
    gScanout.dock = dock;
    gScanout.requestedPipe = pipe.id;
    if (dock) captureInherited(pipe);
    if (quad) Quad::submit(effIova, effStride, useBlack);
    else programPipe(pipe.base, 0u, sliceW, w, h, effIova, effStride, useBlack);
    if (dual) {
        programPipe(kSsppDma5, sliceW, w - sliceW, w, h, effIova, effStride, useBlack);
    }

    // Linux dpu_encoder_phys_vid: move both front porches to the back on
    // wide DP only. MSA, P0 test generator, line length and cadence stay put.
    gScanout.legacyPorch = !singlePixel && legacyPorch;
    const auto t = intfTiming(m, singlePixel, !singlePixel && !legacyPorch);
    const uint32_t vTotal = (uint32_t)m.v_active + m.v_blank;
    // DP ACTIVE_V spans complete lines from the first active pixel. Only
    // DISPLAY_V_END excludes the horizontal blank at the end of the image.
    const uint32_t actVEnd = t.vStart + h * t.total - 1u;
    const uint32_t polCtl     = ((uint32_t)(m.v_sync_neg & 1u) << 1) | (uint32_t)(m.h_sync_neg & 1u);

    wr(kIntf0 + kIntfMux, quad ? 0x000f0000u : 0x000f0004u);
    wr(kIntf0 + kIntfHsyncCtl, (t.total << 16) | t.sync);
    wr(kIntf0 + kIntfVsyncPerF0, vTotal * t.total);
    wr(kIntf0 + kIntfVsyncPwF0, (uint32_t)m.v_sync_width * t.total);
    wr(kIntf0 + kIntfDispHctl, t.hctl);
    wr(kIntf0 + kIntfDispVStartF0, t.vStart);
    wr(kIntf0 + kIntfDispVEndF0, t.vEnd);
    wr(kIntf0 + kIntfActHctl, t.hctl);
    wr(kIntf0 + kIntfActVStartF0, t.vStart);
    wr(kIntf0 + kIntfActVEndF0, actVEnd);
    wr(kIntf0 + kIntfBorderColor, 0u);
    wr(kIntf0 + kIntfUnderflowClr, 0u);
    wr(kIntf0 + kIntfHsyncSkew, 0u);
    wr(kIntf0 + kIntfPolarityCtl, polCtl);
    wr(kIntf0 + kIntfFrameLineEn, 3u);
    const uint32_t activeHv = (1u << 29) | (1u << 30);
    wr(kIntf0 + kIntfConfig, activeHv | (singlePixel ? 0u : (1u << 23)));
    wr(kIntf0 + kIntfPanelFormat, singlePixel ? 0x213fu : 0x2100u);
    wr(kIntf0 + kIntfConfig2, singlePixel ? 0x10u : 0x01000011u);
    wr(kIntf0 + kIntfDispDataHctl, t.hctl);
    wr(kIntf0 + kIntfActDataHctl, 0u);

    if (quad) {
        const uint32_t start = t.hctl & 0xffffu;
        const uint32_t data = ((start + DpDsc::dto) << 16) | start;
        wr(kIntf0 + kIntfConfig2, 0x01001011u);
        wr(kIntf0 + kIntfDispDataHctl, data);
        wr(kIntf0 + kIntfActDataHctl, data);
        Quad::commit();
    } else commitRoute(pipe, dual, w, h, 0u);
    // Clear the previous epoch and arm underrun reporting before the first line.
    tb710fu_ext_vblank_enable(true);
    wr(kIntf0 + kIntfTimingEn, 1u);
    armSignatures(dual);
    gScanout.solid = solidBlack;
    gScanout.firstContent = solidBlack;
    gScanout.repairing = false;
    gScanout.lastRouteFault = 0u;

    gScanout.outW = w;
    gScanout.outH = h;
    gScanout.curIova = effIova;
    gScanout.curStride = effStride;
    gScanout.dmaErrs = 0u;
    gScanout.detachSubmitted = false;
    gScanout.detachLatched = false;
    gScanout.ctlResetPending = false;
    gScanout.stopTimeoutLogged = 0u;
    __atomic_store_n(&gScanout.liveFlips, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gScanout.stopping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gScanout.active, 1u, __ATOMIC_RELEASE);
    tb710fu_governor_policy_changed();

    if (quad) printf("TB710FU DP Scanout: CTL_4/LM0-3/DMA2-5/DSC0-3/INTF_0 active 3840x2160@120Hz\n");
    else printf("TB710FU DP Scanout: CTL_4/LM_4%s/DMA%u%s/INTF_0 active %ux%u@%uHz (iova=0x%x blk=%d pctl=0x%x)\n",
           dual ? "+5" : "", pipe.id, dual ? "+5" : "", w, h, m.refresh_hz,
           iova, useBlack ? 1 : 0, gScanout.panelCtlMask);
    return true;
}

static bool flip(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height, bool solidBlack, bool surface = true) {
    if (!__atomic_load_n(&gScanout.active, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&gScanout.stopping, __ATOMIC_SEQ_CST)) return false;
    __atomic_fetch_add(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&gScanout.active, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&gScanout.stopping, __ATOMIC_SEQ_CST) || !gScanout.mapped) {
        __atomic_fetch_sub(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
        return false;
    }
    uint32_t w = width ? width : gScanout.outW;
    uint32_t h = height ? height : gScanout.outH;
    uint32_t effIova = iova ? iova : gScanout.safeIova;
    uint32_t effStride = stride ? stride : gScanout.curStride;
    if (!effIova || (!iova && !solidBlack) || w != gScanout.outW || h != gScanout.outH ||
        (gScanout.dual && (w & 1u)) || effStride < w * 4u || effStride > 0xffffu ||
        (uint64_t)effStride * h > (32ull << 20)) {
        __atomic_fetch_sub(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
        return false;
    }
    // Keep the IOMFB swap/retirement path intact. Blank and sleep always
    // win; diagnostic sources replace only the actual nonblank DMA input.
    const uint32_t pattern = gScanout.dock && !solidBlack ? gScanout.requestedPattern : 0u;
    const uint32_t source = pattern & kSourceMask;
    if (source) {
        w = gScanout.outW;
        h = gScanout.outH;
        effIova = source == kBars ? gScanout.barsIova : gScanout.safeIova;
        effStride = source == kBars ? gScanout.bars.stride : w * 4u;
        if (!effIova || effStride < w * 4u) {
            __atomic_fetch_sub(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
            return false;
        }
    }
    const bool solidFill = solidBlack || source == kSolid;
    if (gScanout.quad) {
        for (unsigned i = 0; i < 4; ++i)
            if (rd(Quad::base(i)+kSsppErrStatus) & 0x7fffffffu) ++gScanout.dmaErrs;
        Quad::submit(effIova, effStride, solidFill);
        if (surface && !solidFill && gScanout.firstContent) Quad::commit();
        else wr(kCtl4+kCtlFlush, Quad::pipes | Quad::mixers | kCtlFlushCtl);
        gScanout.curIova = effIova;
        gScanout.curStride = effStride;
        gScanout.solid = solidFill;
        if (surface && !solidFill) gScanout.firstContent = false;
        __atomic_fetch_add(&gScanout.liveFlips, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
        return true;
    }
    // Apply a layout request only on the next backed, nonblank swap. Guard
    // at commit as well as at sysctl time: an internal CRTC may have moved.
    auto &s = gScanout;
    bool reroute = surface && !solidFill && s.requestedLayout != layout() &&
                   !s.repairing && !flushPending();
    uint32_t retiring = 0u;
    if (reroute && checkOwnership(true, kDma4)) {
        s.requestedLayout = layout();
        reroute = false;
    }
    if (reroute) {
        if (s.requestedLayout == Single) {
            wr(kRightMisr, 0u);
            wr(kLm5 + kLmOpMode, 0u);
            retiring = kCtlFlushDma5 | kCtlFlushLm5;
        }
        s.dual = s.requestedLayout != Single;
        s.localSplit = s.requestedLayout == Local;
    }
    const bool dual = s.dual;
    const uint32_t sliceW = dual ? w / 2u : w;

    // A route change is part of the next ordinary swap, never a second flip
    // from sysctl. Recheck ownership at commit time, not just at request time.
    uint32_t flush = gScanout.pipe.flush | kCtlFlushLm4 | kCtlFlushCtl;
    const bool change = gScanout.dock && !solidFill && !flushPending() &&
                        gScanout.requestedPipe != gScanout.pipe.id;
    if (change) {
        const Pipe &next = gScanout.requestedPipe == 2u ? kDma2 : kDma4;
        if (!checkOwnership(false, next)) {
            captureInherited(next);
            gScanout.pipe = next;
            flush |= next.flush;
        } else {
            gScanout.requestedPipe = gScanout.pipe.id;
        }
    }
    const uint32_t base = gScanout.pipe.base;
    if (rd(base + kSsppErrStatus)) ++gScanout.dmaErrs;
    programPipe(base, 0u, sliceW, w, h, effIova, effStride, solidFill, pattern);
    if (change) routeLeft(gScanout.pipe, false);
    if (dual) {
        const uint32_t err5 = rd(kSsppDma5 + kSsppErrStatus);
        if (err5) {
            gScanout.dmaErrs++;
            wr(kSsppDma5 + kSsppErrStatus, 1u << 31);
        }
        programPipe(kSsppDma5, sliceW, w - sliceW, w, h, effIova, effStride, solidFill);
        flush |= kCtlFlushDma5 | kCtlFlushLm5;
    }
    // The first real surface replaces a solid-fill staging frame. Publish
    // mixer + INTF together once with live pixels, not on every page flip.
    const bool desktop = surface && !solidFill && !source;
    if (reroute || (desktop && gScanout.firstContent)) {
        commitRoute(gScanout.pipe, dual, w, h, flush | retiring);
        if (desktop) gScanout.firstContent = false;
    } else {
        wr(kCtl4 + kCtlFlush, flush);
    }
    gScanout.solid = solidFill;
    if (reroute || (gScanout.dock && (pattern != gScanout.appliedPattern || change))) {
        gScanout.appliedPattern = pattern;
        gScanout.patternFrame = frameCount();
        gScanout.patternSettling = true;
        armSignatures(dual);
    }
    gScanout.curIova = effIova;
    gScanout.curStride = effStride;
    __atomic_fetch_add(&gScanout.liveFlips, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&gScanout.inFlip, 1u, __ATOMIC_SEQ_CST);
    return true;
}

} // namespace DpScanout
