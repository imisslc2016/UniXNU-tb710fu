// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "IrisPicture.h"
#include <cassert>
#include <cstring>
#include <initializer_list>

int main() {
    // Exercise every source bit and its complement in an aligned word.
    // Catch leakage across the middle pair as well as nonzero low bytes.
    for (unsigned bit = 0; bit < 32; ++bit) {
        for (uint32_t mask : {0u, UINT32_MAX}) {
            alignas(4) uint8_t input[4];
            alignas(8) uint8_t output[8];
            const uint32_t bits = (uint32_t(1) << bit) ^ mask;
            for (unsigned i = 0; i < 4; ++i) input[i] = uint8_t(bits >> (8*i));
            memset(output, 0xcd, sizeof output);
            iris::expandDepth(output, input, 4);
            for (unsigned i = 0; i < 4; ++i) {
                assert(output[2*i] == 0);
                assert(output[2*i+1] == input[i]);
            }
        }
    }

    // First and last group boundaries, all relative alignments. Test
    // low bytes with nonzero data and compare every guard byte as well.
    for (unsigned i = 0; i < 8; ++i) for (unsigned j = 0; j < 8; ++j) {
        alignas(16) uint8_t src[2080], dst[2080], expected[2080];
        for (unsigned b=0; b<sizeof src; ++b) src[b]=uint8_t((b*47u) ^ (b>>3) ^ (b*7u>>4));
        auto check = [&](unsigned n) {
            memset(dst, 0xcd, sizeof dst);
            memset(expected, 0xcd, sizeof expected);
            for (unsigned x=0; x<n; ++x) {
                expected[j+2*x]=0;
                expected[j+2*x+1]=src[i+x];
            }
            iris::expandDepth(dst+j,src+i,n);
            assert(!memcmp(dst, expected, sizeof dst));
            memset(dst, 0xcd, sizeof dst);
            memset(expected, 0xcd, sizeof expected);
            for (unsigned x=0; x<n; ++x) expected[j+x] = src[i+2*x+1];
            iris::reduceDepth(dst+j,src+i,n);
            assert(!memcmp(dst, expected, sizeof dst));
            memset(dst, 0xcd, sizeof dst);
            memset(expected, 0xcd, sizeof expected);
            memcpy(expected+j,src+i,n);
            iris::copyLinear(dst+j,src+i,n);
            assert(!memcmp(dst, expected, sizeof dst));
        };
        // Exhaust the prefix, wide-group tail and scalar fallback around
        // the cutover, including zero and mismatched source/destination offsets.
        for (unsigned n=0; n<=96; ++n) check(n);
        for (unsigned n : {127u,255u,511u,512u,513u,854u,886u,1023u}) check(n);
    }
    // Cover every scalar tail with independent source and destination
    // offsets. A halfword-aligned destination need not be word-aligned.
    {
        alignas(64) uint8_t src[192], dst[192];
        for (unsigned n = 0; n < sizeof src; ++n) src[n] = uint8_t(n * 59u + 17u);
        for (unsigned i = 0; i < 16; ++i) for (unsigned j = 0; j < 16; ++j)
            for (unsigned n = 0; n <= 128; ++n) {
                memset(dst, 0x7b, sizeof dst);
                iris::copyLinear(dst + 16 + j, src + i, n);
                assert(!memcmp(dst + 16 + j, src + i, n));
                assert(dst[15+j] == 0x7b && dst[16+j+n] == 0x7b);
            }
    }
    // Safari Today preview: 886 active bytes, stride 896, 664 visible rows.
    {
        constexpr unsigned pitch = 896, h = 664, size = pitch * (h + h/2);
        alignas(64) static uint8_t src[size + 32], dst[size + 32];
        for (unsigned i = 0; i < sizeof src; ++i) src[i] = uint8_t(i * 37);
        const iris::Picture frame{size, {0,pitch,h}, {pitch*h,pitch,h/2}, false};
        memset(dst, 0xcd, sizeof dst);
        assert(iris::copyPicture(886,h,frame,src,frame,dst));
        for (unsigned r = 0; r < h + h/2; ++r) {
            assert(!memcmp(src + r*pitch,dst + r*pitch,886));
            for (unsigned x = 886; x < pitch; ++x) assert(dst[r*pitch+x] == 0xcd);
        }
        for (unsigned offset = 0; offset < 16; ++offset) {
            for (unsigned n = 1; n <= 896; ++n) {
                memset(dst, 0xcd, 928);
                iris::copyLinear(dst + 16 + offset, src + offset, n);
                assert(!memcmp(dst + 16 + offset, src + offset, n));
                assert(dst[15 + offset] == 0xcd && dst[16 + offset + n] == 0xcd);
            }
        }
    }

    uint8_t input[32], out[64], back[32];
    for (unsigned i = 0; i < sizeof input; ++i) input[i] = i;
    memset(out, 0xcc, sizeof out);
    memset(back, 0xdd, sizeof back);
    const iris::Picture nv{32, {0,4,4}, {16,4,2}, false};
    const iris::Picture wide{64, {1,9,3}, {32,10,2}, true};
    assert(iris::copyPicture(3,3,nv,input,wide,out));
    assert(out[0] == 0xcc && out[7] == 0xcc && out[31] == 0xcc);
    assert(out[32] == 0 && out[33] == 16 && out[49] == 23 && out[50] == 0xcc);
    out[32] = 0xc0;
    assert(iris::copyPicture(3,3,wide,out,nv,back));
    for (unsigned y = 0; y < 3; ++y) {
        assert(!memcmp(input + y*4, back + y*4, 3));
        assert(back[y*4+3] == 0xdd);
    }
    assert(!memcmp(input + 16, back + 16, 8));
    assert(iris::copyPicture(4,4,nv,input,nv,back));
    assert(!memcmp(input, back, 24));
    auto bad = nv;
    bad.uv.offset = 8;
    assert(!iris::copyPicture(4,4,nv,input,bad,out));
    bad = nv;
    bad.bytes = 23;
    assert(!bad.fits(4,4));
    bad.uv.stride = 0;
    assert(!bad.fits(4,4));
    assert(!nv.fits(UINT32_MAX,UINT32_MAX));
    assert(!nv.fits(0,4));
    assert(!iris::copyPicture(4,4,nv,input,nv,nullptr));
    const iris::Picture packed{32,{0,8,2},{16,8,1},false,true};
    memset(back, 0xdd, sizeof back);
    assert(iris::copyPicture(3,2,wide,out,packed,back));
    auto bits = [&](unsigned at) { uint32_t v; memcpy(&v, back+at, 4); return v; };
    assert(bits(0) == ((4u << 10) | (8u << 20)));
    assert(bits(4) == 0xdddddddd);
    assert(bits(16) == (67u | (68u << 10) | (72u << 20)));
    assert(bits(20) == 76u);
    assert(iris::copyPicture(4,2,nv,input,packed,back));
    assert(bits(4) == 12u && bits(20) == 76u);
    assert(!iris::copyPicture(3,2,packed,back,wide,out));
    bad = packed;
    bad.uv.stride = 7;
    assert(!bad.fits(3,2));
    uint8_t canvas[768], tile[192];
    memset(tile, 0x53, sizeof tile);
    memset(canvas, 0xcd, sizeof canvas);
    iris::Picture single{192, {0,64,2}, {128,64,1}, false};
    iris::Picture grid{768, {0,128,4}, {512,128,2}, false, false, 64, 2};
    assert(iris::copyPicture(64,2,single,tile,grid,canvas));
    for (unsigned i = 0; i < sizeof canvas; ++i)
        assert(canvas[i] == ((i % 128 >= 64 && (i / 128 == 2 || i / 128 == 3 || i / 128 == 5)) ? 0x53 : 0xcd));
    assert(!grid.fits(65,2) && !grid.fits(64,3));
    grid.row = UINT32_MAX - 1;
    assert(!grid.fits(64,2));
    grid.row = 1;
    assert(!grid.fits(64,2));
    grid.row = 0;
    grid.column = UINT32_MAX - 1;
    assert(!grid.fits(64,2));
    for (unsigned depth = 1; depth <= 2; ++depth) {
        uint8_t src[2112], dst[1440];
        for (unsigned i = 0; i < sizeof src; ++i) src[i] = uint8_t(i*71 + 33);
        for (unsigned width = 1; width <= 512; ++width) {
            memset(dst, 0xcd, sizeof dst);
            iris::Picture from{2112, {1,1055,1}, {1057,1055,1}, depth == 2};
            iris::Picture to{1440, {3,703,1}, {717,703,1}, false, true};
            assert(iris::copyPicture(width, 1, from, src, to, dst));
            for (unsigned plane = 0; plane < 2; ++plane) {
                const unsigned n = plane ? (width + 1) & ~1u : width;
                const auto *in = src + (plane ? 1057 : 1);
                const auto *output = dst + (plane ? 717 : 3);
                for (unsigned x = 0; x < n; x += 3) {
                    uint32_t actual, expected = 0;
                    for (unsigned j = x; j < n && j < x + 3; ++j) {
                        uint32_t v = depth == 1 ? in[j] << 2 : (in[2*j] | (in[2*j+1] << 8)) >> 6;
                        expected |= v << (10 * (j-x));
                    }
                    memcpy(&actual, output + 4*(x/3), 4);
                    assert(actual == expected);
                }
                assert(output[to.rowBytes(n)] == 0xcd);
            }
        }
    }
}
