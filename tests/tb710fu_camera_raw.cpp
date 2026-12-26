// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built by scripts/check-tb710fu-camera-raw-host.py.
#include "Tb710fuRaw10.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

using tb710fu_raw::Stats;
static tb710fu_raw::Plan plan;
static uint8_t rawInput[2640u * 1560u], before[kTbCamOutYuy2Bytes], after[kTbCamOutYuy2Bytes];
static Stats expected, actual;
static struct { int32_t orientMask; uint32_t awbRGain, ispGain, awbBGain; } gCam;

#include "baseline.inc"

struct Sensor { unsigned width, height, stride; bool rear; };
static const Sensor sensors[] = {{2080,1170,2608,true}, {2104,1560,2640,false}};

static __attribute__((noinline)) void run(const Sensor &s, bool fast, const uint8_t *visible = rawInput,
                                          uint8_t *output = after) {
    if (!fast) {
        debayerRaw10ToYuy2(rawInput, s.width, s.height, s.stride, s.rear, before);
        return;
    }
    const unsigned m = unsigned(gCam.orientMask);
    bool ok = tb710fu_raw::convert(plan, actual, visible, s.width, s.height, s.stride,
      (m >> (s.rear ? 4 : 6)) & 3, m & (s.rear ? 1u : 4u), m & (s.rear ? 2u : 8u),
      (gCam.awbRGain * gCam.ispGain) >> 8, gCam.ispGain, (gCam.awbBGain * gCam.ispGain) >> 8, output);
    assert(ok);
}

static void check(const Sensor &s, const uint8_t *visible = rawInput, uint8_t *output = after) {
    run(s, false);
    run(s, true, visible, output);
    assert(memcmp(before, output, sizeof(before)) == 0);
    assert(actual.count == 1800 && actual.count == expected.count &&
           expected.sumR == actual.sumR && expected.sumG == actual.sumG &&
           expected.sumB == actual.sumB && expected.yMin == actual.yMin && expected.yMax == actual.yMax);
}

#ifdef TB_CAM_BENCH
static uint64_t ns() {
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
static uint64_t elapsed(const Sensor &s, bool fast) {
    const auto start = ns();
    for (unsigned k = 0; k < 8; ++k) {
        rawInput[0] ^= 1u;
        run(s, fast);
    }
    return (ns() - start) / 8;
}
static uint64_t median(uint64_t *v) {
    for (unsigned i = 1; i < 11; ++i)
        for (unsigned j = i; j && v[j] < v[j-1]; --j) {
            uint64_t t = v[j]; v[j] = v[j-1]; v[j-1] = t;
        }
    return v[5];
}
#endif

int main() {
    uint32_t state = 17;
    for (auto &v : rawInput) {
        state = 1664525u * state + 1013904223u;
        v = uint8_t(state >> 24);
    }
    for (const auto &s : sensors) {
#ifdef TB_CAM_BENCH
        gCam = {7,320,256,360};
        check(s);
        uint64_t original[11], current[11];
        for (unsigned i = 0; i < 11; ++i) {
            if (i & 1) { current[i] = elapsed(s, true); original[i] = elapsed(s, false); }
            else { original[i] = elapsed(s, false); current[i] = elapsed(s, true); }
            assert(!memcmp(before, after, sizeof(before)));
        }
        printf("%s source=%ux%u baseline_ns=%llu new_ns=%llu\n", s.rear ? "rear" : "front", s.width, s.height,
               (unsigned long long)median(original), (unsigned long long)median(current));
#else
        // Simulate stale cache contents outside the synchronized rows. Only
        // the new path sees this image, the reference always sees full RAW.
        static uint8_t visible[sizeof rawInput];
        const auto rows = tb710fu_raw::visibleRows(s.width, s.height);
        assert(rows.top == (s.rear ? 0u : 188u));
        assert(rows.count == (s.rear ? 1170u : 1182u));
        const unsigned offset = rows.offset(s.stride);
        const unsigned length = rows.bytes(s.stride);
        assert(offset + length <= s.height * s.stride);
        assert(s.height * s.stride - length == (s.rear ? 0u : 997920u));
        memset(visible, 0x5a, sizeof visible);
        memcpy(visible + offset, rawInput + offset, length);
        for (int code = 0; code < 4; ++code) for (int flips = 0; flips < 4; ++flips) {
            const int mask = (flips << (s.rear ? 0 : 2)) | (code << (s.rear ? 4 : 6));
            gCam = {mask, 320, 256, 360}; check(s, visible);
            gCam = {mask, 580, 768, 620}; check(s, visible);
            gCam = {mask, 192, 128, 192}; check(s, visible);
        }
        assert(!tb710fu_raw::convert(plan, actual, rawInput, s.width, s.height, s.width,
                                     0, false, false, 256,256,256,after));
        assert(!tb710fu_raw::convert(plan, actual, rawInput, s.width, s.height, s.stride,
                                     4, false, false, 256,256,256,after));
#endif
    }
#ifndef TB_CAM_BENCH
    // Exercise both ends of each packed lane, including biased U/V values
    // close to the carry boundary. The high gain saturates every lit channel.
    alignas(8) static uint8_t guarded[sizeof after + 16];
    for (const auto &s : sensors) {
        for (unsigned rgb = 0; rgb < 8; ++rgb) {
            const uint8_t r = (rgb & 4) ? 255 : 0, g = (rgb & 2) ? 255 : 0, b = (rgb & 1) ? 255 : 0;
            for (unsigned y = 0; y < s.height; y += 2)
                for (unsigned x = 0; x < s.width / 4 * 5; x += 5) {
                    uint8_t *p = rawInput + y * s.stride + x;
                    p[0] = p[2] = p[s.stride + 1] = p[s.stride + 3] = g;
                    p[1] = p[3] = r;
                    p[s.stride] = p[s.stride + 2] = b;
                }
            memset(guarded, 0xa5, sizeof guarded);
            gCam = {0, 256, 512, 256};
            const unsigned start = rgb + 1;
            check(s, rawInput, guarded + start);
            for (unsigned j = 0; j < start; ++j) assert(guarded[j] == 0xa5);
            for (unsigned j = start + sizeof after; j < sizeof guarded; ++j) assert(guarded[j] == 0xa5);
        }
    }
    puts("PASS RAW10: 96 cropped frames + 16 saturated/guarded frames, every output byte, color sums, luma range and invalid formats");
#endif
}
