// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AvdDispatch.h"
#include "AvdFrames.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <vector>
using namespace avd26;

static unsigned attempts = 0;
static bool once() { return attempts++ == 0; }

static void negotiation() {
    // VPS, SPS, PPS only. Match the 8-bit Main, level 120, 1024x1024 grid.
    constexpr unsigned char parameters[] = {
        0,0,0,23,0x40,1,0x0c,1,0xff,0xff,1,0x60,0,0,3,0,0xb0,0,0,3,0,0,3,0,0x78,0x2c,9,
        0,0,0,36,0x42,1,1,1,0x60,0,0,3,0,0xb0,0,0,3,0,0,3,0,0x78,0xa0,2,0,0x80,0x10,5,
        0x9c,0xb9,0x24,0x4a,0x49,0x71,0x37,2,2,6,0,0x80,
        0,0,0,17,0x44,1,0xc0,0x60,0x94,0x93,5,0x3a,0x44,0x44,0x49,0x12,0x44,0x91,0x24,0x4a,0x90
    };
    uint8_t create[464] = {};
    create[1]=create[5]=create[11]=create[12]=4;
    create[8]=sizeof parameters;
    create[0x11c]=6;
    create[0x15c]=2;
    create[0x158]=1;
    Bytes request{create,sizeof create};
    Configuration cfg{};
    Stream stream{};
    bool rejected = false;
    assert(configuration(request,{parameters,sizeof parameters},cfg));
    auto status = [&](bool arm) {
        return Stream::negotiateStatus(irisParser,request,cfg,stream,nullptr,&rejected,arm ? once : nullptr);
    };
    assert(status(false)==SequenceStatus::Unsupported && rejected);
    create[0x158]=0;
    assert(status(true)==SequenceStatus::Ok && !attempts);
    create[0x158]=1;
    assert(status(true)==SequenceStatus::Ok && attempts==1 && !rejected);
    assert(status(true)==SequenceStatus::Unsupported && rejected);
    assert(!Tile::eligible(1024,1024,2,10,120,4));
    assert(!Tile::eligible(1024,1024,1,8,120,2));
    assert(!Tile::eligible(512,512,1,8,120,4));
}

int main() {
    negotiation();
    Tile tile{};
    assert(!Tile::clip(0,1,6016,6016,tile));
    assert(!Tile::clip(0,0,6015,6016,tile));
    assert(!Tile::clip(6144,0,6016,6016,tile));
    assert(!Tile::clip(0,0,UINT64_MAX,6016,tile));
    assert(Tile::clip(5120,5120,6144,6144,tile) && tile.width==1024 && tile.height==1024);
    constexpr size_t side=6016, stride=6144, edge=1024, plane=stride*side;
    std::vector<uint8_t> src(edge*edge*3/2), dst(plane*3/2+64,0xee);
    iris::Picture from{src.size(),{0,edge,edge},{edge*edge,edge,edge/2},false};
    iris::Picture to{dst.size(),{0,stride,side},{plane,stride,side/2},false};
    Frames frames;
    SurfaceRecord surface{};
    Submission s{};
    s.selected=s.alternate=surface.key=surface.surfaceId=77;
    TileFIFO fifo{};
    unsigned callbacks=0;
    for (unsigned batch=0;batch<36;batch+=12) {
        int64_t tags[16]={};
        for (unsigned i=batch;i<batch+12;i++) {
            s.sequence=i;
            assert(Tile::clip((i%6)*edge,(i/6)*edge,side,side,tile));
            auto tag=frames.reserve(s,surface,tile);
            assert(tag && frames.busy(77) && !frames.reserve(s,surface,tile));
            tags[s.slot()]=tag;
            assert(fifo.push(s.slot()));
            ++s.sequence;
            assert(!frames.reserve(s,surface,tile));
            assert(!frames.reserve(s,surface));
        }
        for (unsigned i=batch;i<batch+12;i++) {
            const unsigned slot=fifo.pop();
            assert(slot==i%16);
            auto *f=frames.find(tags[slot]);
            assert(f && f->sequence==i);
            Tile t=f->tile;
            if (i==35) assert(t.width==896 && t.height==896);
            to.column=t.x;
            to.row=t.y;
            std::fill(src.begin(),src.begin()+edge*edge,i+1);
            std::fill(src.begin()+edge*edge,src.end(),i+101);
            assert(iris::copyPicture(t.width,t.height,from,src.data(),to,dst.data()));
            uint64_t args[6];
            f->arguments(args);
            assert(args[1]==i && args[2]==0 && args[3]==slot);
            ++callbacks;
            assert(frames.retire(tags[slot]) && !frames.retire(tags[slot]));
        }
        assert(frames.idle() && !frames.busy(77) && fifo.pop()==16);
    }
    assert(callbacks==36 && !fifo.push(16));
    for (unsigned i=0;i<16;i++) assert(fifo.push(i));
    assert(!fifo.push(0));
    for (unsigned i=0;i<16;i++) assert(fifo.pop()==i);
    for (unsigned j=0;j<2;j++) {
        for (unsigned y=0;y<(side>>j);y++) for (unsigned x=0;x<stride;x++) {
            unsigned expected=x>=side ? 0xee : (y<<j)/edge*6+x/edge+1+100*j;
            assert(dst[j*plane+stride*y+x]==expected);
        }
    }
    assert(std::all_of(dst.end()-64,dst.end(),[](uint8_t v){return v==0xee;}));
}
