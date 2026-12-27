// SPDX-License-Identifier: BSD-2-Clause-Patent
// Paired cross-depth NV12/P010 tests. Compile with -mgeneral-regs-only.
// No camera, display or codec access. Every pixel comes from a fixed pattern.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define iris prior
#include "IrisBaseline.h"
#undef iris
#include "IrisPicture.h"

struct Size {
    unsigned w, h, in, out, x = 0, y = 0;
};
struct Plan {
    Size s;
    unsigned depthIn,depthOut;
    uint64_t ip,op,ib,ob,oh;
};

template<class Picture>
static __attribute__((noinline)) bool convert(Plan p, const uint8_t *src, uint8_t *dst) {
    const auto &s=p.s;
    Picture a{p.ib,{0,p.ip,s.h},{p.ip*s.h,p.ip,(s.h+1)/2},p.depthIn==2};
    Picture b{p.ob,{0,p.op,p.oh},{p.op*p.oh,p.op,(p.oh+1)/2},p.depthOut==2,false,s.x,s.y};
    return copyPicture(s.w,s.h,a,src,b,dst);
}

static uint64_t now() {
    timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC,&t)==0);
    return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
}
static uint8_t *buffer(size_t n) {
    auto *p=static_cast<uint8_t *>(aligned_alloc(64,(n+63u)&~size_t(63)));
    assert(p);
    return p;
}
static void bench(Size s, bool reduce) {
    const unsigned di=reduce?2:1, dout=3-di;
    const uint64_t ip=di*s.in,op=dout*s.out, oh=s.y?1080:s.h;
    const uint64_t ib=ip*(s.h+(s.h+1)/2),ob=op*(oh+(oh+1)/2);
    const Plan plan{s,di,dout,ip,op,ib,ob,oh};
    auto a=buffer(ib), b=buffer(ob), ref=buffer(ob);
    for (size_t i=0; i<ib; ++i) a[i]=uint8_t(i*13+(i>>3)*71+(i>>11));
    memset(ref,0xcd,ob);
    for (unsigned uv=0;uv<2;uv++) {
        unsigned width=uv?((s.w+1)&~1u):s.w;
        unsigned height=uv?(s.h+1)/2:s.h;
        for (unsigned row=0;row<height;row++) {
            auto src=a+ip*(uv*s.h+row);
            auto dst=ref+op*(uv*oh+row+(s.y>>uv))+s.x;
            for (unsigned j=0;j<width;j++) {
                if (reduce) dst[j]=src[2*j+1];
                else {dst[2*j]=0;dst[2*j+1]=src[j];}
            }
        }
    }
    using Fn=bool(*)(Plan,const uint8_t*,uint8_t*);
    static const Fn functions[]={convert<prior::Picture>,convert<iris::Picture>};

    // Each block contains A/A, B/B and both orders of A/B. Rotate their
    // positions to prevent rising temperature from tracking a single case.
    constexpr unsigned batch=8;
    static const char *labels[]={"AA","AB","BB","BA"};
    for (unsigned trial=0;trial<17;trial++) {
        for (unsigned slot=0;slot<4;slot++) {
            unsigned variant=(trial+slot)%4;
            const char *label=labels[variant];
            const char *order=trial&1?"XYYX":"YXXY";
            uint64_t wall[4],cpu[4];
            for (unsigned j=0;j<4;j++) {
                Fn fn=functions[label[order[j]=='Y']=='B'];
                memset(b,0xcd,ob);
                assert(fn(plan,a,b));
                auto start=now();
                auto t0=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
                for (unsigned k=0;k<batch;k++) {
                    asm volatile("" ::: "memory");
                    assert(fn(plan,a,b));
                }
                cpu[j]=(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-t0)/batch;
                wall[j]=(now()-start)/batch;
                assert(!memcmp(ref,b,ob));
            }
            if (!trial) continue;
            printf("%c_%u_%u_%u %u %s %s",reduce?'R':'E',s.w,s.in,s.out,trial,label,order);
            for (auto v:wall) printf(" %llu",(unsigned long long)v);
            for (auto v:cpu) printf(" %llu",(unsigned long long)v);
            putchar('\n');
        }
    }
    free(a);free(b);free(ref);
}
int main() {
    bench({1920,1080,1920,1920},false);
    bench({854,512,896,866},true);
    bench({854,512,896,866},false);
    puts("PASS all interleaved cases and padding");
}
