# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay ensureRpmhInited() transient failures, null VAs, retries, and bad CMD DB."""
from pathlib import Path
import os, shlex, subprocess, tempfile, unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "package/Tb710fuSleepLpm.cpp"
RPMH_C = ROOT / "package/Tb710fuA750/QcomRpmh.c"


def part(start, end=None):
    body = SOURCE.read_text(encoding="utf8")
    pos = body.index(start)
    return body[pos:] if end is None else body[pos:body.index(end, pos)]


def c_compiler(cxx):
    if os.getenv("CC"):
        return shlex.split(os.getenv("CC"))
    mapped = {"c++": "cc", "clang++": "clang", "g++": "gcc"}.get(Path(cxx[0]).name)
    return [str(Path(cxx[0]).with_name(mapped)) if mapped and "/" in cxx[0] else (mapped or "cc")]


class LpmRpmhInit(unittest.TestCase):
    def test_transient_failures_null_va_and_bad_db(self):
        source = (
            "#include <cassert>\n#include <stdint.h>\n#include <stdlib.h>\n#include <string.h>\n"
            "#include \"QcomRpmh.h\"\n"
            "enum { kIOMapAnywhere = 1u, kIOMapReadOnly = 2u, kIOMapInhibitCache = 4u };\n"
            "static int gMemAlive = 0, gMapAlive = 0, gAllocAlive = 0;\n"
            "static int gDbRangeCalls = 0, gRscRangeCalls = 0, gAllocCalls = 0;\n"
            "static bool gFailDbMem = false, gFailDbMap = false, gNullDbVa = false, gFailAlloc = false;\n"
            "static bool gFailRscMem = false, gFailRscMap = false, gNullRscVa = false;\n"
            "static uint8_t gCmdDb[0x20000u];\n"
            "alignas(4) static uint8_t gRscMmio[0x10000u];\n"
            "struct IOMemoryMap {\n"
            "    int refs = 1; uint8_t *va = nullptr; bool released = false;\n"
            "    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(va); }\n"
            "    void release() { assert(refs > 0); if (--refs == 0) { --gMapAlive; released = true; } }\n"
            "};\n"
            "static IOMemoryMap gDbMapObj, gRscMapObj, gOldRscMap;\n"
            "struct IODeviceMemory {\n"
            "    int refs = 1; uint64_t base = 0;\n"
            "    static IODeviceMemory *withRange(uint64_t phys, uint64_t) {\n"
            "        const bool isDb = (phys == 0x81c60000ULL);\n"
            "        if (isDb) { ++gDbRangeCalls; if (gFailDbMem) return nullptr; }\n"
            "        else { ++gRscRangeCalls; if (gFailRscMem) return nullptr; }\n"
            "        ++gMemAlive; return new IODeviceMemory{1, phys};\n"
            "    }\n"
            "    IOMemoryMap *map(uint32_t) {\n"
            "        if (base == 0x81c60000ULL) {\n"
            "            if (gFailDbMap) return nullptr;\n"
            "            gDbMapObj = {1, gNullDbVa ? nullptr : gCmdDb, false};\n"
            "            ++gMapAlive; return &gDbMapObj;\n"
            "        }\n"
            "        if (gFailRscMap) return nullptr;\n"
            "        gRscMapObj = {1, gNullRscVa ? nullptr : gRscMmio, false};\n"
            "        ++gMapAlive; return &gRscMapObj;\n"
            "    }\n"
            "    void release() { assert(refs > 0); if (--refs == 0) { --gMemAlive; delete this; } }\n"
            "};\n"
            "static void *IOMallocData(size_t n) { ++gAllocCalls; if (gFailAlloc) return nullptr; ++gAllocAlive; return malloc(n); }\n"
            "static void IOFreeData(void *p, size_t) { assert(gAllocAlive > 0); --gAllocAlive; free(p); }\n"
            "static uint32_t rd32(volatile uint8_t *base, uint32_t off) {\n"
            "    assert(base != nullptr && (off & 3u) == 0u);\n"
            "    uint32_t v = 0u; memcpy(&v, const_cast<const uint8_t *>(base + off), 4u); return v;\n"
            "}\n"
            "namespace {\n"
            + part("constexpr uint64_t kRscBase =", "constexpr uint32_t kRscTcs =")
            + part("constexpr uint64_t kCmdDbBase =", "constexpr uint64_t kUfsHcPhys =")
            + part("constexpr uint32_t kSetsEach =", "constexpr uint32_t kMsgWrite =")
            + part("constexpr uint32_t kVoteNone =", "struct SocMode {")
            + part("struct RpmhVote {", "IOMemoryMap *gStatsMap =")
            + part("IOMemoryMap *gRscMap =", "uint32_t gWakeKnownCount =")
            + part("inline uint16_t le16p(", "bool ensureStatsMapped()")
            + part("uint32_t findCmdDbAddr(", "inline uint64_t qtimerTicks()")
            + r"""
void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2u); }
void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
void buildCmdDb(bool withMc0) {
    memset(gCmdDb, 0, sizeof(gCmdDb));
    w32(gCmdDb + 4u, QCOM_CMD_DB_MAGIC);
    w16(gCmdDb + 8u, 1u); w16(gCmdDb + 10u, 0u); w16(gCmdDb + 14u, withMc0 ? 1u : 0u);
    if (withMc0) { memcpy(gCmdDb + 144u, "MC0\0\0\0\0\0", 8u); w32(gCmdDb + 144u + 16u, 0x00050010u); }
    w32(gRscMmio, 0x00030000u);
}
void resetState() {
    gRpmhInited = gRpmhReady = false; gRscMap = nullptr; gRscVa = nullptr; gRscLayout = {};
    gDdrTable.clear(); gBusTable.clear(); gFullTable.clear();
    gCmdDbFoundBus = gCmdDbFoundRail = 0u;
    gMemAlive = gMapAlive = gAllocAlive = gDbRangeCalls = gRscRangeCalls = gAllocCalls = 0;
    gFailDbMem = gFailDbMap = gNullDbVa = gFailAlloc = gFailRscMem = gFailRscMap = gNullRscVa = false;
}
} // namespace
int main() {
    buildCmdDb(true); resetState();
    gFailDbMem = true; assert(!ensureRpmhInited() && !gRpmhInited && !gRpmhReady && !gMemAlive && !gMapAlive && !gAllocAlive);
    gFailDbMem = false; gFailDbMap = true; assert(!ensureRpmhInited() && !gRpmhInited && !gMemAlive && !gMapAlive && !gAllocAlive);
    gFailDbMap = false; gNullDbVa = true; const int preAlloc = gAllocCalls;
    assert(!ensureRpmhInited() && !gRpmhInited && gAllocCalls == preAlloc && !gMemAlive && !gMapAlive);
    gNullDbVa = false; gFailAlloc = true; assert(!ensureRpmhInited() && !gRpmhInited && !gMemAlive && !gMapAlive && !gAllocAlive);
    gFailAlloc = false; gFailRscMem = true;
    assert(!ensureRpmhInited() && !gRpmhInited && gDdrTable.count == 1u && !gMemAlive && !gMapAlive && !gAllocAlive);
    const int dbAfterParse = gDbRangeCalls;
    gFailRscMem = false; gFailRscMap = true;
    assert(!ensureRpmhInited() && !gRpmhInited && gDbRangeCalls == dbAfterParse && !gMemAlive && !gMapAlive);
    gFailRscMap = false; gNullRscVa = true; gOldRscMap = {1, nullptr, false}; ++gMapAlive; gRscMap = &gOldRscMap;
    assert(!ensureRpmhInited() && !gRpmhInited && gRscMap == &gOldRscMap && !gOldRscMap.released && gMapAlive == 1);
    gNullRscVa = false;
    assert(ensureRpmhInited() && gRpmhInited && gRpmhReady && gOldRscMap.released && gRscMap == &gRscMapObj);
    assert(gRscVa == gRscMmio && gRscLayout.cmd_stride == 24u && !gMemAlive && gMapAlive == 1 && !gAllocAlive);
    const int rscCalls = gRscRangeCalls;
    assert(ensureRpmhInited() && gRscRangeCalls == rscCalls && gDbRangeCalls == dbAfterParse);

    // Pre-existing persistent map+VA is reused without re-mapping.
    resetState(); gOldRscMap = {1, gRscMmio, false}; ++gMapAlive; gRscMap = &gOldRscMap; gRscVa = gRscMmio;
    assert(ensureRpmhInited() && gRpmhInited && gRpmhReady && gRscRangeCalls == 0 && !gOldRscMap.released && gMapAlive == 1);

    // Malformed CMD DB and missing DDR resource latch permanently (no per-sleep retry).
    resetState(); memset(gCmdDb, 0, sizeof(gCmdDb));
    assert(!ensureRpmhInited() && gRpmhInited && !gRpmhReady && !gMemAlive && !gMapAlive && !gAllocAlive);
    const int badDbCalls = gDbRangeCalls, badAllocCalls = gAllocCalls;
    assert(!ensureRpmhInited() && gDbRangeCalls == badDbCalls && gAllocCalls == badAllocCalls);
    buildCmdDb(false); resetState();
    assert(!ensureRpmhInited() && gRpmhInited && !gRpmhReady && !gMemAlive && !gMapAlive && !gAllocAlive);
    assert(!ensureRpmhInited() && gDbRangeCalls == 1 && gAllocCalls == 1);

    // UINT32_MAX drv_id rejects layout caching, frees fresh map, preserves old map, and retries.
    const uint32_t drvIds[3] = {0x00020000u, 0x00030000u, 0u};
    for (uint32_t drvId : drvIds) {
        const uint32_t stride = ((drvId >> 16) & 0xffu) >= 3u ? 24u : 20u;
        buildCmdDb(true); resetState(); w32(gRscMmio, UINT32_MAX);
        gOldRscMap = {1, nullptr, false}; ++gMapAlive; gRscMap = &gOldRscMap;
        assert(!ensureRpmhInited() && !gRpmhInited && !gRpmhReady && gRscLayout.cmd_stride == 0u);
        assert(gRscMapObj.released && gRscMap == &gOldRscMap && !gOldRscMap.released && !gRscVa);
        assert(!gMemAlive && gMapAlive == 1 && !gAllocAlive);
        const int dbAfterReject = gDbRangeCalls, rscAfterReject = gRscRangeCalls;
        w32(gRscMmio, drvId);
        assert(ensureRpmhInited() && gRpmhInited && gRpmhReady && gOldRscMap.released);
        assert(gRscMap == &gRscMapObj && gRscVa == gRscMmio && gRscLayout.cmd_stride == stride);
        assert(gDbRangeCalls == dbAfterReject && gRscRangeCalls == rscAfterReject + 1);
        assert(!gMemAlive && gMapAlive == 1 && !gAllocAlive);

        // Same rejection and retry on persisted gRscMap + VA without re-mapping.
        buildCmdDb(true); resetState(); w32(gRscMmio, UINT32_MAX);
        gOldRscMap = {1, gRscMmio, false}; ++gMapAlive; gRscMap = &gOldRscMap; gRscVa = gRscMmio;
        assert(!ensureRpmhInited() && !gRpmhInited && !gRpmhReady && gRscLayout.cmd_stride == 0u);
        assert(gRscRangeCalls == 0 && gRscMap == &gOldRscMap && gRscVa == gRscMmio && !gOldRscMap.released && gMapAlive == 1);
        w32(gRscMmio, drvId);
        assert(ensureRpmhInited() && gRpmhInited && gRpmhReady && gRscRangeCalls == 0);
        assert(gRscMap == &gOldRscMap && gRscVa == gRscMmio && !gOldRscMap.released);
        assert(gRscLayout.cmd_stride == stride && !gMemAlive && gMapAlive == 1 && !gAllocAlive);
    }
    return 0;
}
"""
        )
        with tempfile.TemporaryDirectory() as temp:
            cpp, obj = Path(temp) / "lpm_init.cpp", Path(temp) / "QcomRpmh.o"
            exe = cpp.with_suffix(".exe" if os.name == "nt" else ".out")
            cpp.write_text(source, encoding="utf8")
            cxx = shlex.split(os.getenv("CXX", "c++"))
            cc = c_compiler(cxx)
            cflags, cxxflags = shlex.split(os.getenv("CFLAGS", "")), shlex.split(os.getenv("CXXFLAGS", ""))
            flags = ["-Wall", "-Wextra", "-Werror"]
            subprocess.run([*cc, *cflags, "-std=c11", *flags, "-c", str(RPMH_C), "-o", str(obj)], check=True)
            subprocess.run(
                [*cxx, *cxxflags, "-std=c++17", *flags, "-UNDEBUG", f"-I{RPMH_C.parent}", str(cpp), str(obj), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
