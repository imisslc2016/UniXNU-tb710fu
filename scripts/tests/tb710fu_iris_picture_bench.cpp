// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compare whole picture paths. Compile the same benchmark against both headers.
#include "IrisPicture.h"
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <time.h>
#include <cstdlib>

static uint64_t nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
__attribute__((noinline)) static void bench(const char *name, unsigned w, unsigned h,
                                            unsigned stride, bool wideIn, bool wideOut,
                                            unsigned outputStride = 0) {
    const uint64_t pitch1 = stride * (wideIn ? 2 : 1);
    const uint64_t pitch2 = (outputStride ? outputStride : stride) * (wideOut ? 2 : 1);
    auto frame = [=](uint64_t pitch, bool wide) {
        return iris::Picture{pitch*(h+h/2),{0,pitch,h},{pitch*h,pitch,h/2},wide};
    };
    auto from=frame(pitch1,wideIn), to=frame(pitch2,wideOut);
    auto a = static_cast<uint8_t *>(aligned_alloc(64,from.bytes));
    auto b = static_cast<uint8_t *>(aligned_alloc(64,to.bytes));
    assert(a && b);
    for (size_t i=0;i<from.bytes;++i) a[i]=uint8_t(i*7u+(i>>5));
    for (size_t i=0;i<to.bytes;++i) b[i]=0xcd;
    constexpr unsigned repeats=64;
    uint64_t times[9];
    for (unsigned i=0;i<9;++i) {
        const auto start=nowNs();
        for (unsigned j=0;j<repeats;++j) {
            asm volatile("" ::: "memory");
            bool ok=iris::copyPicture(w,h,from,a,to,b);
            assert(ok);
        }
        const auto t=(nowNs()-start)/repeats;
        unsigned j=i;
        while (j && times[j-1]>t) {times[j]=times[j-1]; --j;}
        times[j]=t;
    }
    uint64_t check=0;
    for (size_t i=0;i<to.bytes;++i) check=check*131+b[i];
    printf("%s %llu ns check %llx\n",name,(unsigned long long)times[4],(unsigned long long)check);
    free(a); free(b);
}
int main() {
    bench("nv12_padded",886,664,896,false,false);
    bench("nv12_tile",512,512,512,false,false);
    bench("p010_nv12",512,512,512,true,false);
    bench("nv12_p010",512,512,512,false,true);
    bench("nv12_p010_pad",886,664,896,false,true);
    bench("nv12_p010_hd",1920,1080,1920,false,true);
    bench("p010_nv12_pad",886,664,896,true,false);
    bench("p010_nv12_hd",1920,1080,1920,true,false);
    bench("nv12_p010_pitch866",854,512,866,false,true);
    bench("p010_nv12_pitch866",854,512,866,true,false);
    bench("nv12_p010_mix",854,512,866,false,true,896);
    bench("p010_nv12_mix",854,512,866,true,false,896);
    bench("nv12_p010_odd",513,512,519,false,true);
    bench("p010_nv12_odd",513,512,519,true,false);
}
