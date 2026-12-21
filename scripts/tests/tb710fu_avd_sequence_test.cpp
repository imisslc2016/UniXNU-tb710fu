// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AvdDispatch.h"
#include <cassert>
#include <cstring>
#include <initializer_list>

using namespace avd26;

static void put(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof v); }

static void check(Codec codec, unsigned w, unsigned h, unsigned profile, unsigned depth,
                  std::initializer_list<const char *> nals) {
    const auto abi = irisParser;
    for (unsigned len : {1, 2, 4}) {
        uint8_t data[512] = {}, create[464] = {};
        unsigned count = 0;
        for (const char *nal : nals) {
            unsigned size = unsigned(strlen(nal)) / 2;
            assert(count + len + size <= sizeof data && size < 256);
            count += len;
            data[count - 1] = uint8_t(size);
            auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
            for (unsigned i = 0; i < size; ++i)
                data[count++] = uint8_t(hex(nal[2*i]) * 16 + hex(nal[2*i+1]));
        }
        put(create, w);
        put(create + 4, (h + 15u) & ~15u);
        put(create + 8, count | len << 24);
        put(create + 12, len);
        create[0x11c] = 6;
        create[0x15c] = uint8_t(codec);
        Bytes request{create, sizeof create};
        Configuration cfg{};
        Stream s{};
        assert(configuration(request, {data, count}, cfg));
        assert(Stream::negotiate(abi, request, cfg, s));
        assert(s.width == w && s.height == h && s.profileId == profile && s.depth == depth);
        assert(s.level == (codec == Codec::AVC ? 40 : depth == 10 ? 150 : 120));
        // A grid reuses its destination across in-flight tile submissions.
        // Ordinary HEVC Main, Main10 and single stills must remain eligible.
        create[0x158] = 1;
        Stream grid{};
        auto status = Stream::negotiateStatus(abi, request, cfg, grid);
        assert(status == (codec == Codec::HEVC ? SequenceStatus::Unsupported : SequenceStatus::Ok));
        if (codec == Codec::HEVC) {
            assert(!grid.valid());
            put(create, w + 1);
            assert(Stream::negotiateStatus(abi, request, cfg, grid) == SequenceStatus::Invalid);
            put(create, w);
        }
        create[0x158] = 0;
        assert(Stream::negotiate(abi, request, cfg, s));
        for (unsigned n = 0; n < count; ++n) {
            cfg.parameters.size = n;
            assert(!Stream::negotiate(abi, request, cfg, s));
        }
        cfg.parameters.size = count;
        data[len] |= 0x80;
        assert(!Stream::negotiate(abi, request, cfg, s));
        data[len] &= 0x7f;
        ++cfg.width;
        assert(!Stream::negotiate(abi, request, cfg, s));
        --cfg.width;
        cfg.codedHeight += 16;
        assert(!Stream::negotiate(abi, request, cfg, s));
        cfg.codedHeight -= 16;
        create[0x15c] = codec == Codec::AVC ? 2 : 1;
        assert(!Stream::negotiate(abi, request, cfg, s));
    }
}

int main() {
    assert(irisParser.valid());
    for (const auto &cap : capabilities) {
        assert(canDecode(cap.codec, cap.profile, 8, cap.level, 1920, 1080));
        assert(!canDecode(cap.codec, cap.profile, 8, cap.level + 1, 1920, 1080));
        assert(!canDecode(cap.codec, cap.profile, 12, cap.level, 1920, 1080));
    }
    assert(!canDecode(Codec::HEVC, 1, 10, 120, 1920, 1080));
    assert(!canDecode(Codec::AVC, 100, 8, 40, 3840, 2160));
    assert(!canDecode(Codec::AVC, 110, 8, 40, 1920, 1080));
    assert(!canDecode(Codec::HEVC, 2, 10, 150, 8192, 4320));
    // Only the parameter NALs from the three host-generated regression clips.
    check(Codec::AVC, 1920, 1080, 100, 8,
          {"67640028acd940780227e5c044000003000400000300f03c60c658", "68ef8fcb"});
    check(Codec::HEVC, 1920, 1080, 1, 8,
          {"40010c01ffff016000000300900000030000030078959409",
           "420101016000000300900000030000030078a003c08010e596565924caf0168080000003008000000f04",
           "4401c172b46240"});
    check(Codec::HEVC, 3840, 2160, 2, 10,
          {"40010c01ffff022000000300900000030000030096959409",
           "420101022000000300900000030000030096a001e020021c4d96565924caf0168080000003008000000f04",
           "4401c172b46240"});
    // Synthetic Main-compatible HEVC Main Still Picture parameter sets.
    check(Codec::HEVC, 512, 512, 1, 8,
          {"40010c01ffff037000000300b000000300000300787024",
           "420101037000000300b00000030000030078a0040200805887b9165537020206a402",
           "4401c06172c8405324"});
    // HEVC Range Extensions 4:0:0 monochrome alpha plane (512x512, profile=4, compat=0x08000000).
    {
        const auto abi = irisParser;
        const char *alphaNals[] = {
            "40010c01ffff04080000030090000003000003005a959409",
            "42010104080000030090000003000003005ac01008020170",
            "4401c172b46240",
        };
        uint8_t data[256] = {}, create[464] = {};
        unsigned count = 0;
        for (const char *nal : alphaNals) {
            unsigned size = unsigned(strlen(nal)) / 2;
            count += 4;
            data[count - 1] = uint8_t(size);
            auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
            for (unsigned i = 0; i < size; ++i)
                data[count++] = uint8_t(hex(nal[2 * i]) * 16 + hex(nal[2 * i + 1]));
        }
        put(create, 512);
        put(create + 4, 512);
        put(create + 8, count | (4u << 24));
        put(create + 12, 4);
        create[0x11c] = 6;
        create[0x15c] = uint8_t(Codec::HEVC);
        Bytes request{create, sizeof create};
        Configuration cfg{};
        Sequence seq{};
        Stream s{};
        assert(configuration(request, {data, count}, cfg));
        assert(Sequence::parseStatus(Codec::HEVC, cfg, seq) == SequenceStatus::Unsupported);
        assert(Stream::negotiateStatus(abi, request, cfg, s) == SequenceStatus::Unsupported);
        assert(!Stream::negotiate(abi, request, cfg, s));
    }
    uint8_t incompatible[] = {1,3,0x10,0,0,3,0};
    SequenceBits still(incompatible, sizeof incompatible);
    Sequence unsupported{};
    assert(unsupported.hevc(still) == SequenceStatus::Unsupported && still.ok());
    uint8_t zeros[32] = {};
    SequenceBits bits(zeros, sizeof zeros);
    bits.ue();
    assert(!bits.ok());
    uint8_t invalid[] = {0,0,3,4};
    SequenceBits epb(invalid, sizeof invalid);
    epb.read(24);
    assert(!epb.ok());
}
