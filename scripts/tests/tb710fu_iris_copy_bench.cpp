// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compare matching-depth uploads in a single process. Keep code generation
// close to the kernel (-mgeneral-regs-only) and rotate the first timed path.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#ifdef NDEBUG
#error "The benchmark depends on its integrity checks"
#endif

#define iris baseline
#include "IrisBaseline.h"
#undef iris
#include "IrisPicture.h"

using Copier = bool (*)(uint32_t, uint32_t, size_t, const uint8_t *, uint8_t *);

template<class Picture>
__attribute__((noinline)) static bool upload(uint32_t w, uint32_t h, size_t stride,
                                             const uint8_t *src, uint8_t *dst) {
    const Picture pic{stride * (h + h/2), {0, stride, h}, {stride * h, stride, h/2}, false};
    return copyPicture(w, h, pic, src, pic, dst);
}

static uint64_t nowNs() {
    timespec ts{};
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

enum class Mode { Original, Balanced, Control };

static void measure(unsigned width, unsigned height, size_t stride, Mode mode) {
    constexpr unsigned count = 21, repeats = 160;
    const bool balanced = mode != Mode::Original;
    const unsigned batch = balanced ? repeats / 2 : repeats;
    const size_t bytes = stride * (height + height/2);
    assert(bytes % 64u == 0);
    auto a = static_cast<uint8_t *>(aligned_alloc(64, bytes));
    auto b = static_cast<uint8_t *>(aligned_alloc(64, bytes));
    auto ref = static_cast<uint8_t *>(aligned_alloc(64, bytes));
    assert(a && b && ref);
    for (size_t i = 0; i < bytes; i++) a[i] = uint8_t(i * 7 + (i >> 5));
    memset(ref, 0xcd, bytes);
    for (size_t i = 0; i < height + height/2; i++) memcpy(ref + stride*i, a + stride*i, width);
    const Copier versions[] = {upload<baseline::Picture>,
                               mode == Mode::Control ? upload<baseline::Picture> : upload<iris::Picture>};
    uint64_t samples[2][count] = {};
    uint64_t segments[count+1][4] = {};
    int64_t saved[count] = {};
    unsigned faster = 0, slower = 0;
    for (unsigned round = 0; round <= count; ++round) {
        uint64_t elapsed[2] = {};
        // Center both variants on the same time in each ABBA or BAAB block.
        // Keep the same number of timed copies per implementation.
        for (unsigned j = 0; j < (balanced ? 4u : 2u); ++j) {
            const unsigned k = (round & 1u) ^ unsigned(j == 1 || j == 2);
            const Copier fn = versions[k];
            memset(b, 0xcd, bytes);
            for (unsigned r = 0; r < 4; r++) assert(fn(width, height, stride, a, b));
            const auto start = nowNs();
            for (unsigned i = 0; i < batch; i++) {
                asm volatile("" ::: "memory");
                const bool ok = fn(width, height, stride, a, b);
                assert(ok);
            }
            segments[round][j] = nowNs() - start;
            elapsed[k] += segments[round][j];
            assert(!memcmp(b, ref, bytes));
        }
        if (!round) continue;
        for (unsigned k = 0; k < 2; ++k) samples[k][round-1] = elapsed[k] / repeats;
        if (balanced) {
            // Compute a signed saving for each pair before sorting. Integer
            // basis points work with the kernel's general-register-only flags.
            assert(elapsed[0] && elapsed[0] <= INT64_MAX / 10000 && elapsed[1] <= INT64_MAX / 10000);
            saved[round-1] = (int64_t(elapsed[0]) - int64_t(elapsed[1])) * 10000 / int64_t(elapsed[0]);
            faster += elapsed[1] < elapsed[0];
            slower += elapsed[1] > elapsed[0];
        }
    }
    if (balanced) {
        // Defer stdout until the last timed block, including for SSH runs.
        for (unsigned round = 1; round <= count; ++round) {
            const auto *segment = segments[round];
            printf("pair %ux%u/%zu %u %s %llu %llu %llu %llu %lld\n",
                   width, height, stride, round, round & 1 ? "BAAB" : "ABBA",
                   (unsigned long long)segment[0], (unsigned long long)segment[1],
                   (unsigned long long)segment[2], (unsigned long long)segment[3],
                   (long long)saved[round-1]);
        }
    }
    for (unsigned k = 0; k < 2; k++) {
        auto v = samples[k];
        std::sort(v, v + count);
        const char *name = !k ? "baseline" : (mode == Mode::Control ? "control" : "current");
        printf("%ux%u/%zu %s %llu %llu %llu\n", width, height, stride, name,
               (unsigned long long)v[5], (unsigned long long)v[10], (unsigned long long)v[15]);
    }
    if (balanced) {
        std::sort(saved, saved + count);
        printf("paired %ux%u/%zu saved_bp=%lld/%lld/%lld faster=%u slower=%u equal=%u\n",
               width, height, stride, (long long)saved[5], (long long)saved[10],
               (long long)saved[15], faster, slower, count - faster - slower);
    }
    free(a);
    free(b);
    free(ref);
}

int main(int argc, char **argv) {
    Mode mode = Mode::Original;
    if (argc == 2 && !strcmp(argv[1], "--balanced")) mode = Mode::Balanced;
    else if (argc == 2 && !strcmp(argv[1], "--control")) mode = Mode::Control;
    else if (argc != 1) {
        fprintf(stderr, "usage: iris-copy-paired [--balanced | --control]\n");
        return 2;
    }
    if (mode != Mode::Original) {
        puts(mode == Mode::Control ? "A=baseline B=baseline" : "A=baseline B=current");
        puts("# pair widthxheight/stride round order segment_ns[4] saved_bp (80 frames/segment)");
    }
    puts("widthxheight/stride version p25_ns median_ns p75_ns");
    measure(886, 664, 896, mode);
    measure(512, 512, 512, mode);
    measure(1920, 1080, 1920, mode);
    measure(1280, 720, 1344, mode);
    measure(854, 480, 864, mode);
    measure(886, 672, 888, mode);
    measure(854, 512, 866, mode);
    puts("PASS all active bytes and untouched padding");
}
