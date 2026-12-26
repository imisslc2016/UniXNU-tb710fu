// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU RAW10 (OV13B10 / GC13A2) to UVC YUY2, no SIMD or floating point.
#pragma once

#include "Tb710fuCamera.h"
#include <string.h>

namespace tb710fu_raw {
static const uint8_t kGammaLut[256] = {
      0,  21,  28,  34,  39,  43,  46,  50,  53,  56,  59,  61,  64,  66,  68,  70,
     72,  74,  76,  78,  80,  82,  84,  85,  87,  89,  90,  92,  93,  95,  96,  98,
     99, 100, 102, 103, 104, 106, 107, 108, 109, 111, 112, 113, 114, 115, 116, 118,
    119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134,
    135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 145, 146, 147, 148, 149,
    150, 151, 151, 152, 153, 154, 155, 156, 156, 157, 158, 159, 160, 160, 161, 162,
    163, 164, 164, 165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 172, 173, 174,
    175, 175, 176, 177, 177, 178, 179, 179, 180, 181, 181, 182, 183, 183, 184, 185,
    185, 186, 187, 187, 188, 189, 189, 190, 191, 191, 192, 192, 193, 194, 194, 195,
    196, 196, 197, 197, 198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205,
    205, 206, 206, 207, 207, 208, 209, 209, 210, 210, 211, 211, 212, 212, 213, 214,
    214, 215, 215, 216, 216, 217, 217, 218, 218, 219, 219, 220, 221, 221, 222, 222,
    223, 223, 224, 224, 225, 225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230,
    231, 231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238,
    239, 239, 240, 240, 241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 245, 246,
    246, 247, 247, 248, 248, 249, 249, 250, 250, 251, 251, 252, 252, 253, 253, 255
};

// One instance belongs to the active IFE stream, under the camera lock. Keeping
// the map here avoids per-frame allocation and a 3.5 KiB kernel stack frame.
struct Plan {
    uint16_t x[kTbCamOutWidth];
    uint8_t red[256], green[511], blue[256];
};

struct Stats {
    uint32_t sumR, sumG, sumB, count, yMin, yMax;
};

static inline uint32_t level(uint32_t raw) { return raw > 16u ? raw - 16u : 0; }

static inline uint8_t correct(uint32_t raw, uint32_t gain)
{
    const uint32_t value = (level(raw) * gain) >> 8;
    return kGammaLut[value < 256u ? value : 255u];
}

static inline void prepare(Plan &plan, uint32_t width, bool mirror,
                           uint32_t r, uint32_t g, uint32_t b)
{
    for (unsigned i = 0; i < kTbCamOutWidth; ++i) {
        const unsigned dx = mirror ? kTbCamOutWidth - 1u - i : i;
        const unsigned sx = ((dx * width) / kTbCamOutWidth) & ~1u;
        // Each pair starts in the upper eight bits of a packed RAW10 group.
        plan.x[i] = uint16_t(sx + (sx >> 2));
    }
    for (unsigned i = 0; i < 256; ++i) {
        plan.red[i] = correct(i, r);
        plan.blue[i] = correct(i, b);
    }
    for (unsigned i = 0; i < 511; ++i) plan.green[i] = correct(i >> 1, g);
}

// RAW10 conversion reads both rows of each Bayer pair. The capture worker
// can synchronize just this span after DMA. Initialization and full-sensor
// diagnostics still maintain the entire buffer.
struct Rows {
    uint32_t top, count;
    uint32_t offset(uint32_t stride) const { return top * stride; }
    uint32_t bytes(uint32_t stride) const { return count * stride; }
};

static inline Rows visibleRows(uint32_t width, uint32_t height) {
    const uint32_t target = (width * 9u) / 16u;
    const uint32_t rows = (target < height ? target : height) & ~1u;
    return {((height - rows) / 2u) & ~1u, rows};
}

static inline bool convert(Plan &plan, Stats &stats, const uint8_t *raw,
                           uint32_t width, uint32_t height, uint32_t stride,
                           unsigned bayer, bool mirror, bool flip, uint32_t rGain,
                           uint32_t gGain, uint32_t bGain, uint8_t *dst)
{
    if (!raw || !dst || bayer >= 4 || width < 4 || (width & 3) || width > 4096 ||
        height < 2 || height > 4096 || stride < (width / 4) * 5 || stride > 8192 ||
        rGain > 65535 || gGain > 65535 || bGain > 65535) return false;
    prepare(plan, width, mirror, rGain, gGain, bGain);
    const Rows crop = visibleRows(width, height);
    constexpr unsigned rowBytes = kTbCamOutWidth * 2u;
    // GRBG, RGGB, BGGR, GBRG. Select four base offsets once per frame.
    const uint32_t quad[4] = { 0, 1, stride, stride + 1 };
    stats = {0, 0, 0, 0, 255, 0};
    unsigned last = ~0u;
    for (unsigned oy = 0; oy < kTbCamOutHeight; ++oy) {
        const unsigned dy = flip ? kTbCamOutHeight - 1u - oy : oy;
        const unsigned sy = (crop.top + dy * crop.count / kTbCamOutHeight) & ~1u;
        uint8_t *out = dst + oy * rowBytes;
        // Adjacent destination rows often resolve to the same Bayer pair.
        // Statistics still sample the requested output grid, including repeats.
        const uint8_t *src = raw + sy * stride;
        const uint8_t *red = src + quad[bayer ^ 1u];
        const uint8_t *blue = src + quad[bayer ^ 2u];
        const uint8_t *ga = src + quad[bayer];
        const uint8_t *gb = src + quad[bayer ^ 3u];
        if (sy == last) {
            memcpy(out, out - rowBytes, rowBytes);
        } else {
            last = sy;
            for (unsigned i = 0; i < kTbCamOutWidth; i += 2) {
                const unsigned a = plan.x[i], b = plan.x[i + 1];
                const uint32_t r0 = plan.red[red[a]], r1 = plan.red[red[b]];
                const uint32_t g0 = plan.green[ga[a] + gb[a]], g1 = plan.green[ga[b] + gb[b]];
                const uint32_t b0 = plan.blue[blue[a]], b1 = plan.blue[blue[b]];
                const uint32_t rm = (r0 + r1) >> 1, gm = (g0 + g1) >> 1, bm = (b0 + b1) >> 1;
                // Two 16-bit luma sums fit one general register: the largest
                // possible component sum is 255 * (77+150+29) = 65280.
                const uint32_t y = (((r0 | (r1 << 16)) * 77u + (g0 | (g1 << 16)) * 150u +
                    (b0 | (b1 << 16)) * 29u) >> 8) & 0x00ff00ffu;
                // Compute U in the low half, V in the high half. Both final
                // sums are in [128,65408]. Unsigned arithmetic lets any
                // intermediate carry or borrow cancel before extraction.
                const uint32_t uv = 0x80008000u + ((128u << 16) - 43u) * rm -
                    ((107u << 16) + 85u) * gm + (128u - (21u << 16)) * bm;
                const uint32_t pair = y | (uv & 0xff00ff00u);
                // Little-endian Y0 U Y1 V, including unaligned output.
                __builtin_memcpy(out + i * 2, &pair, sizeof(pair));
            }
        }
        if (!(oy & 15u)) {
            for (unsigned i = 0; i < kTbCamOutWidth; i += 32) {
                const unsigned x = plan.x[i], y = out[2 * i];
                stats.sumR += level(red[x]);
                stats.sumG += level((ga[x] + gb[x]) >> 1);
                stats.sumB += level(blue[x]);
                ++stats.count;
                if (y < stats.yMin) stats.yMin = y;
                if (y > stats.yMax) stats.yMax = y;
            }
        }
    }
    return true;
}

} // namespace tb710fu_raw
