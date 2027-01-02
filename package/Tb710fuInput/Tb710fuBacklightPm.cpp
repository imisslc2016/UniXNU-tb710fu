// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU dual Silergy SY7758 backlight power/brightness control over QUP1 SE6 (i2c6 @ 0xa98000,
// master, GPIO 56 SDA / 57 SCL) and SE2 (i2c2 @ 0xa88000, slave, GPIO 40 SDA / 41 SCL),
// both at 7-bit I2C address 0x2e.
//
// Hardware provenance:
//   - sm8650-lenovo-tb710fu.dts: &i2c6 backlight@2e ("silergy,sy7758-master"),
//     &i2c2 backlight@2e ("silergy,sy7758-salve").
//   - sm8650.dtsi: qup_i2c6_data_clk = gpio56 (SDA), gpio57 (SCL);
//     qup_i2c2_data_clk = gpio40 (SDA), gpio41 (SCL).
//   - Stage 4B v7 hardware log proved GENI_IF_DISABLE=0x1 (FIFO_IF_DISABLE) on both SE6 & SE2.
//     When FIFO is disabled, this driver uses true open-drain TLMM GPIO bit-bang I2C (~100 kHz)
//     and restores the original TLMM pin configs after every transfer.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <kern/clock.h>
#include "../Tb710fuPowerPolicy.h"
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "Tb710fuPenDock.h"

extern "C" {
#include "GeniI2c.h"
#include "Tb710fuBacklightCore.h"
#include "Tb710fuInput.h"
#include "Tb710fuInputHardware.h"
#include "Tb710fuMem.h"
}

extern "C" uint32_t tb710fu_qup1_vote_update(uint32_t mask, uint32_t value);
extern "C" void tb710fu_gop_blank_now(void);

#define BL_LOG(fmt, ...) IOLog("TB710FU Backlight: " fmt, ##__VA_ARGS__)

namespace {

struct BlRegion {
    IOMemoryMap *map;
    uintptr_t va;
};

bool map_bl_region(uint64_t phys, uint64_t len, BlRegion &out)
{
    out.map = nullptr;
    out.va = 0;
    IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)len);
    if (!mem) return false;
    out.map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    out.va = out.map ? (uintptr_t)out.map->getVirtualAddress() : 0;
    return out.va != 0;
}

void unmap_bl_region(BlRegion &r)
{
    if (r.map) {
        r.map->release();
        r.map = nullptr;
    }
    r.va = 0;
}

inline uint32_t rd32(const BlRegion &r, uint32_t off)
{
    return tb710fu_mmio_read32((const void *)r.va, off);
}

inline void wr32(const BlRegion &r, uint32_t off, uint32_t val)
{
    tb710fu_mmio_write32((void *)r.va, off, val);
    tb710fu_mmio_fence();
}

constexpr unsigned kSavedRegs[] = {
    GENI_DMA_MODE, GENI_TX_PACK0, GENI_TX_PACK1, GENI_RX_PACK0, GENI_RX_PACK1,
    GENI_BYTE_GRAN, GENI_TX_WATERMARK, GENI_TX_LEN, GENI_RX_LEN, GENI_M_IRQ_EN,
    GENI_SE_IRQ_EN
};

struct I2cBus {
    bool useGpio;
    /* GENI FIFO path */
    GeniI2c i2c;
    BlRegion reg;
    uint32_t saved[11];
    bool configured;
    /* Open-drain TLMM GPIO bit-bang path (offset 0 = SDA, offset 0x1000 = SCL) */
    BlRegion pins;
    uint32_t savedPinCfg[2];
    uint32_t savedPinOut[2];
    bool pinsSaved;
    uint32_t failure;
    uint32_t irq;
};

static_assert(sizeof(I2cBus::saved) == sizeof(kSavedRegs), "GENI I2C saved register count");

/* ---- True open-drain TLMM GPIO I2C (SM8650: +0x0 CFG, +0x4 IN_OUT) ---- */
constexpr uint32_t kTlmmOeBit = (1u << 9);
constexpr uint32_t kTlmmPullUp = 3u;
constexpr uint32_t kTlmmOpenDrainHigh = kTlmmPullUp;             /* func=0, OE=0, pull-up */
constexpr uint32_t kTlmmDriveLow = kTlmmOeBit;                   /* func=0, OE=1, 2mA, no-pull */

inline void bb_sda_low(const I2cBus &b)
{
    wr32(b.pins, 0x0004u, 0u);
    wr32(b.pins, 0x0000u, kTlmmDriveLow);
}

inline void bb_sda_high(const I2cBus &b)
{
    wr32(b.pins, 0x0000u, kTlmmOpenDrainHigh);
}

inline bool bb_sda_in(const I2cBus &b)
{
    return (rd32(b.pins, 0x0004u) & 1u) != 0u;
}

inline void bb_scl_low(const I2cBus &b)
{
    wr32(b.pins, 0x1004u, 0u);
    wr32(b.pins, 0x1000u, kTlmmDriveLow);
}

inline bool bb_scl_high(const I2cBus &b)
{
    wr32(b.pins, 0x1000u, kTlmmOpenDrainHigh);
    for (unsigned i = 0; i < 200u; ++i) {
        if ((rd32(b.pins, 0x1004u) & 1u) != 0u) return true;
        IODelay(1);
    }
    return false;
}

bool bb_prepare(I2cBus &b, uint64_t pinBase, uint32_t pinCfgOut[2])
{
    if (!map_bl_region(pinBase, 0x2000u, b.pins)) return false;
    b.savedPinCfg[0] = rd32(b.pins, 0x0000u);
    b.savedPinOut[0] = rd32(b.pins, 0x0004u);
    b.savedPinCfg[1] = rd32(b.pins, 0x1000u);
    b.savedPinOut[1] = rd32(b.pins, 0x1004u);
    pinCfgOut[0] = b.savedPinCfg[0];
    pinCfgOut[1] = b.savedPinCfg[1];
    if (b.savedPinCfg[0] == UINT32_MAX || b.savedPinCfg[1] == UINT32_MAX) {
        unmap_bl_region(b.pins);
        return false;
    }
    b.pinsSaved = true;
    bb_sda_high(b);
    (void)bb_scl_high(b);
    IODelay(5);
    /* Recover bus if SDA is stuck low from an interrupted transaction. */
    for (unsigned i = 0; i < 9u && !bb_sda_in(b); ++i) {
        bb_scl_low(b);
        IODelay(5);
        (void)bb_scl_high(b);
        IODelay(5);
    }
    b.useGpio = true;
    return true;
}

void bb_release(I2cBus &b)
{
    if (!b.pinsSaved) return;
    bb_sda_high(b);
    (void)bb_scl_high(b);
    IODelay(5);
    wr32(b.pins, 0x0004u, b.savedPinOut[0] & 2u);
    wr32(b.pins, 0x1004u, b.savedPinOut[1] & 2u);
    wr32(b.pins, 0x0000u, b.savedPinCfg[0]);
    wr32(b.pins, 0x1000u, b.savedPinCfg[1]);
    b.pinsSaved = false;
    unmap_bl_region(b.pins);
}

bool bb_start(const I2cBus &b)
{
    bb_sda_high(b);
    if (!bb_scl_high(b)) return false;
    IODelay(5);
    bb_sda_low(b);
    IODelay(5);
    bb_scl_low(b);
    IODelay(5);
    return true;
}

void bb_stop(const I2cBus &b)
{
    bb_sda_low(b);
    IODelay(5);
    (void)bb_scl_high(b);
    IODelay(5);
    bb_sda_high(b);
    IODelay(5);
}

bool bb_write_byte(const I2cBus &b, uint8_t byte)
{
    for (unsigned bit = 0; bit < 8u; ++bit) {
        if (byte & (0x80u >> bit)) bb_sda_high(b);
        else bb_sda_low(b);
        IODelay(5);
        if (!bb_scl_high(b)) return false;
        IODelay(5);
        bb_scl_low(b);
        IODelay(2);
    }
    /* Read ACK bit (slave pulls SDA LOW). */
    bb_sda_high(b);
    IODelay(5);
    if (!bb_scl_high(b)) return false;
    IODelay(3);
    const bool ack = !bb_sda_in(b);
    IODelay(2);
    bb_scl_low(b);
    IODelay(5);
    return ack;
}

bool bb_read_byte(const I2cBus &b, uint8_t &out, bool sendAck)
{
    uint8_t val = 0u;
    bb_sda_high(b);
    for (unsigned bit = 0; bit < 8u; ++bit) {
        IODelay(5);
        if (!bb_scl_high(b)) return false;
        IODelay(3);
        val = (uint8_t)((val << 1) | (bb_sda_in(b) ? 1u : 0u));
        IODelay(2);
        bb_scl_low(b);
        IODelay(2);
    }
    if (sendAck) bb_sda_low(b);
    else bb_sda_high(b);
    IODelay(5);
    if (!bb_scl_high(b)) return false;
    IODelay(5);
    bb_scl_low(b);
    bb_sda_high(b);
    IODelay(5);
    out = val;
    return true;
}

#include "Tb710fuPenDockIo.h"
uint32_t gPenDockState;
uint64_t gPenHallSample;
// HCI reads only a six-octet comparison during a manual search. Do not
// take the I2C lock, publish the device address, or keep it across sleep.
uint64_t gPenSearchPeer;

bool bb_xfer(I2cBus &b, uint8_t addr7, uint8_t reg, uint8_t &value, bool write)
{
    const uint8_t wrAddr = (uint8_t)(addr7 << 1);
    const uint8_t rdAddr = (uint8_t)((addr7 << 1) | 1u);
    if (!bb_start(b)) {
        if (!b.failure) b.failure = 0x20001u | ((uint32_t)reg << 8);
        return false;
    }
    if (!bb_write_byte(b, wrAddr)) {
        bb_stop(b);
        if (!b.failure) b.failure = 0x20002u | ((uint32_t)reg << 8);
        return false;
    }
    if (!bb_write_byte(b, reg)) {
        bb_stop(b);
        if (!b.failure) b.failure = 0x20003u | ((uint32_t)reg << 8);
        return false;
    }
    if (write) {
        if (!bb_write_byte(b, value)) {
            bb_stop(b);
            if (!b.failure) b.failure = 0x30004u | ((uint32_t)reg << 8);
            return false;
        }
        bb_stop(b);
        return true;
    }
    /* Repeated start + read 1 byte + NACK + stop */
    if (!bb_start(b) || !bb_write_byte(b, rdAddr) || !bb_read_byte(b, value, false)) {
        bb_stop(b);
        if (!b.failure) b.failure = 0x20005u | ((uint32_t)reg << 8);
        return false;
    }
    bb_stop(b);
    return true;
}

/* ---- GENI FIFO I2C path (used if FIFO_IF_DISABLE == 0) ---- */
uint32_t bus_read(void *ctx, uint32_t offset)
{
    return rd32(static_cast<I2cBus *>(ctx)->reg, offset);
}

void bus_write_poll(void *ctx, uint32_t offset, uint32_t value)
{
    auto *bus = static_cast<I2cBus *>(ctx);
    const uint32_t filtered = (offset == GENI_SE_IRQ_EN) ? (value & ~GENI_SE_M_IRQ_EN) : value;
    wr32(bus->reg, offset, filtered);
}

bool bus_prepare_geni(I2cBus &bus)
{
    for (unsigned i = 0; i < 11u; ++i) {
        bus.saved[i] = rd32(bus.reg, kSavedRegs[i]);
    }
    wr32(bus.reg, GENI_SE_IRQ_EN, rd32(bus.reg, GENI_SE_IRQ_EN) & ~GENI_SE_M_IRQ_EN);
    bus.configured = true;
    GeniIo io{bus_read, bus_write_poll, &bus};
    return geni_i2c_prepare(&bus.i2c, &io, TB710FU_SY7758_ADDRESS, nullptr) == 0;
}

void bus_release(I2cBus &bus)
{
    if (bus.useGpio) {
        bb_release(bus);
        return;
    }
    if (!bus.configured) return;
    for (unsigned i = 0; i < 11u; ++i) {
        wr32(bus.reg, kSavedRegs[i], bus.saved[i]);
    }
    bus.configured = false;
}

bool bus_xfer(I2cBus &bus, uint8_t reg, uint8_t &value, bool write)
{
    if (bus.useGpio) {
        return bb_xfer(bus, TB710FU_SY7758_ADDRESS, reg, value, write);
    }
    if (rd32(bus.reg, 0x40u) & 0x1001u) return false;
    const int rc = write ? geni_i2c_start_write(&bus.i2c, reg, value)
                         : geni_i2c_start_read(&bus.i2c, reg);
    if (rc != 0) return false;
    int result = GeniPending;
    for (unsigned phase = 0; phase < 3u && result == GeniPending; ++phase) {
        for (unsigned i = 0; i < 150u && result == GeniPending; ++i) {
            result = geni_i2c_poll(&bus.i2c);
            if (result == GeniPending) IODelay(20);
        }
        if (result == GeniPending) result = geni_i2c_timeout(&bus.i2c);
    }
    if (result != GeniDone) {
        if (!bus.failure) {
            bus.failure = (write ? 0x10000u : 0u) | ((uint32_t)reg << 8) | bus.i2c.error;
            bus.irq = bus.i2c.error_status;
        }
        return false;
    }
    if (!write) value = bus.i2c.data;
    return true;
}

struct EngineState {
    uint64_t phys;
    uint64_t pinBase;
    uint32_t seNum;
    uint32_t cbcrOff;
    uint32_t branch;
    uint32_t fw, ifDis, clk, scl, status, dma, tx, rx, gsi;
    uint32_t pins[2];
    uint32_t failure, irq;
    bool present;
    bool usedGpio;
    bool is12Bit;
    uint8_t devId;
    uint8_t devCtl;
    uint8_t savedLedEnable;
    bool hasLedEnable;
    uint32_t savedLevel;
    uint32_t curLevel;
};

IOLock *gBlLock = nullptr;
bool gBlEnabled = false;
bool gBlProbed = false;
volatile uint32_t gBlPanelOff = 0u;
uint32_t gBlSleeps = 0u;
uint32_t gBlWakes = 0u;
uint32_t gBlSets = 0u;
bool gBlPanelLevelUncertain = false;
thread_call_t gBlNativeCall = nullptr;
// Low word is the requested level. The high word distinguishes submissions
// that return to the same level while a previous attempt is still running.
uint64_t gBlNativeRequest = 0u;
uint32_t gBlNativeSets = 0u;
int gBlLastResult = 0;
uint32_t gBlVoteBefore = 0u;
uint32_t gBlVoteHeld = 0u;
uint32_t gBlVoteAfter = 0u;

// Ambient-light auto-brightness state (protected by gBlLock)
int gAutoEnabled = 0;
bool gAutoHasLux = false;
bool gAutoJumpNext = true;
uint32_t gAutoLastMlux = 0u;
uint32_t gAutoEmaMlux = 0u;
uint32_t gAutoBaseLevel = 0u;
uint32_t gAutoGoalLevel = 0u;
int32_t gAutoTrim = 0;
uint32_t gAutoSets = 0u;

static uint32_t clamp_auto_level(int32_t v)
{
    if (v < 40) return 40u;
    if (v > (int32_t)TB710FU_SY7758_MAX_LEVEL) return TB710FU_SY7758_MAX_LEVEL;
    return (uint32_t)v;
}

static void record_manual_trim_locked(uint32_t level)
{
    if (!gAutoEnabled || !gAutoHasLux || !gAutoBaseLevel) return;
    int32_t delta = (int32_t)level - (int32_t)gAutoBaseLevel;
    if (delta < -2800) delta = -2800;
    if (delta > 2800) delta = 2800;
    gAutoTrim = delta;
    gAutoGoalLevel = clamp_auto_level((int32_t)gAutoBaseLevel + gAutoTrim);
}

EngineState gEngines[2] = {
    {TB710FU_I2C6_BASE, UINT64_C(0x0F138000), 6u, 0x62Cu, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
     {0, 0}, 0, 0, false, false, true, 0, 0, 0, false, 0, 0},
    {TB710FU_I2C2_BASE, UINT64_C(0x0F128000), 2u, 0x274u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
     {0, 0}, 0, 0, false, false, true, 0, 0, 0, false, 0, 0},
};

IOLock *ensure_bl_lock(void)
{
    IOLock *lock = __atomic_load_n(&gBlLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gBlLock, &expected, fresh, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}

bool read_sy7758_level(I2cBus &bus, bool is12Bit, uint32_t &levelOut)
{
    if (is12Bit) {
        uint8_t lo = 0, hi = 0;
        if (!bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_L, lo, false)) return false;
        if (!bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_H, hi, false)) return false;
        levelOut = tb710fu_backlight_join12(lo, hi);
        return true;
    }
    uint8_t b8 = 0;
    if (!bus_xfer(bus, TB710FU_SY7758_REG_BRT_8BIT, b8, false)) return false;
    levelOut = b8;
    return true;
}

bool write_sy7758_level(I2cBus &bus, bool is12Bit, uint32_t level)
{
    if (is12Bit) {
        uint8_t lo = 0, hi = 0;
        tb710fu_backlight_split12(level, &lo, &hi);
        if (!bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_L, lo, true)) return false;
        if (!bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_H, hi, true)) return false;
        return true;
    }
    uint8_t b8 = (uint8_t)(level > 255u ? 255u : level);
    return bus_xfer(bus, TB710FU_SY7758_REG_BRT_8BIT, b8, true);
}

bool prepare_backlight_bus(EngineState &e, I2cBus &bus, bool tryGeni)
{
    bool busReady = false;
    if (tryGeni && map_bl_region(e.phys, TB710FU_I2C_SE_BYTES, bus.reg)) {
        e.fw = rd32(bus.reg, GENI_FW_REVISION);
        e.ifDis = rd32(bus.reg, GENI_IF_DISABLE);
        e.clk = rd32(bus.reg, GENI_CLK_CFG);
        e.scl = rd32(bus.reg, GENI_SCL_COUNTERS);
        e.status = rd32(bus.reg, 0x40u);
        e.dma = rd32(bus.reg, GENI_DMA_MODE);
        e.tx = rd32(bus.reg, GENI_TX_FIFO_STATUS);
        e.rx = rd32(bus.reg, GENI_RX_FIFO_STATUS);
        e.gsi = rd32(bus.reg, 0xE18u);

        const bool geniUsable = (((e.fw >> 8) & 0xFFu) == GENI_PROTO_I2C) &&
                                ((e.ifDis & 1u) == 0u) && ((e.clk & 1u) != 0u) &&
                                (e.scl != 0u) && ((e.status & 0x1001u) == 0u) &&
                                (e.dma == 0u) && (e.gsi == 0u) &&
                                (GENI_TX_FIFO_WORDS(e.tx) == 0u) &&
                                (GENI_RX_FIFO_WORDS(e.rx) == 0u);
        if (geniUsable && bus_prepare_geni(bus)) {
            busReady = true;
            e.usedGpio = false;
        }
    }

    if (!busReady) {
        /* TB710FU i2c6/i2c2 have FIFO_IF_DISABLE=1: fall back cleanly to open-drain
         * TLMM GPIO bit-bang I2C on GPIO 56/57 (i2c6) and GPIO 40/41 (i2c2). */
        unmap_bl_region(bus.reg);
        if (bb_prepare(bus, e.pinBase, e.pins)) {
            busReady = true;
            e.usedGpio = true;
        }
    }

    return busReady;
}

bool read_pair_level(void *ctx, unsigned endpoint, unsigned *level)
{
    return read_sy7758_level(static_cast<I2cBus *>(ctx)[endpoint], true, *level);
}

bool write_pair_level(void *ctx, unsigned endpoint, unsigned level)
{
    return write_sy7758_level(static_cast<I2cBus *>(ctx)[endpoint], true, level);
}

int apply_panel_level(bool wrapOk, const bool seReady[2], uint32_t level)
{
    I2cBus buses[2]{};
    bool ready[2]{};
    for (unsigned i = 0; i < 2u; ++i) {
        ready[i] = prepare_backlight_bus(gEngines[i], buses[i], wrapOk && seReady[i]);
    }
    auto result = TB710FU_BACKLIGHT_FAILED;
    if (ready[0] && ready[1]) {
        const tb710fu_backlight_pair_io io{buses, read_pair_level, write_pair_level};
        result = tb710fu_backlight_apply_pair(&io, level);
        if (result == TB710FU_BACKLIGHT_APPLIED) {
            for (auto &engine : gEngines) {
                engine.curLevel = level;
                engine.savedLevel = level;
            }
            gBlPanelLevelUncertain = false;
        } else if (result == TB710FU_BACKLIGHT_ROLLBACK_FAILED) {
            gBlPanelLevelUncertain = true;
            BL_LOG("panel brightness rollback failed\n");
        }
    }
    for (unsigned i = 0; i < 2u; ++i) {
        if (ready[i]) {
            gEngines[i].failure = buses[i].failure;
            gEngines[i].irq = buses[i].irq;
            bus_release(buses[i]);
        }
        unmap_bl_region(buses[i].reg);
    }
    return result == TB710FU_BACKLIGHT_APPLIED ? 0 : -EIO;
}

bool panel_level_supported()
{
    return gBlEnabled && gEngines[0].present && gEngines[1].present &&
           gEngines[0].is12Bit && gEngines[1].is12Bit &&
           gEngines[0].savedLevel > 0u && gEngines[1].savedLevel > 0u;
}

enum BlOp { kOpProbe, kOpPowerOff, kOpPowerOn, kOpSetLevel, kOpPanelLevel };

int physical_backlight_op(BlOp op, uint32_t reqLevel, bool requireBoth = false)
{
    BlRegion wrapper{}, branches{};
    if (!map_bl_region(TB710FU_GCC_WRAP1_CBCR_BASE, 0x1000u, wrapper) ||
        !map_bl_region(TB710FU_GCC_SE_CBCR_BASE, 0x1000u, branches)) {
        unmap_bl_region(wrapper);
        unmap_bl_region(branches);
        return -12;
    }

    const uint32_t wanted = TB710FU_GCC_WRAP1_COMMON | TB710FU_GCC_SE6_VOTE_MASK |
                            TB710FU_GCC_SE2_VOTE_MASK;
    const uint32_t before = tb710fu_qup1_vote_update(wanted, wanted);
    gBlVoteBefore = before;
    const uint32_t added = (before != UINT32_MAX) ? (wanted & ~before) : 0u;
    gBlVoteHeld = (before != UINT32_MAX) ? (before | wanted) : UINT32_MAX;

    bool wrapOk = false;
    bool seReady[2] = {false, false};
    if (before != UINT32_MAX) {
        const uint32_t wrapOffs[4] = {0x154u, 0x144u, 0x13Cu, 0x140u};
        for (unsigned retry = 0; retry < 25u; ++retry) {
            wrapOk = true;
            for (unsigned i = 0; i < 4u; ++i) {
                const uint32_t v = rd32(wrapper, wrapOffs[i]);
                const bool hwGate = (i >= 2u) && ((v & 2u) != 0u);
                if (v == UINT32_MAX || ((v & TB710FU_GCC_BRANCH_OFF) && !hwGate)) wrapOk = false;
            }
            for (unsigned i = 0; i < 2u; ++i) {
                gEngines[i].branch = rd32(branches, gEngines[i].cbcrOff);
                seReady[i] = (gEngines[i].branch != UINT32_MAX) &&
                             ((gEngines[i].branch & TB710FU_GCC_BRANCH_OFF) == 0u);
            }
            if (wrapOk && seReady[0] && seReady[1]) break;
            IODelay(1000);
        }
    }

    int result = op == kOpPanelLevel ? apply_panel_level(wrapOk, seReady, reqLevel) : 0;
    unsigned found = 0u;
    unsigned acted = 0u;

    for (unsigned i = 0; op != kOpPanelLevel && i < 2u; ++i) {
        auto &e = gEngines[i];
        if (op != kOpProbe && !e.present) continue;

        I2cBus bus{};
        const bool busReady = prepare_backlight_bus(e, bus, wrapOk && seReady[i]);

        if (busReady) {
            if (op == kOpProbe) {
                uint8_t devId = 0, devCtl = 0, ledEn = 0;
                if (bus_xfer(bus, TB710FU_SY7758_REG_DEV_ID, devId, false) &&
                    devId == TB710FU_SY7758_DEV_ID_VALUE &&
                    bus_xfer(bus, TB710FU_SY7758_REG_DEV_CTL, devCtl, false)) {
                    e.devId = devId;
                    e.devCtl = devCtl;
                    e.is12Bit = (tb710fu_backlight_mode_12bit(devCtl) != 0);
                    if (bus_xfer(bus, TB710FU_SY7758_REG_LED_ENABLE, ledEn, false)) {
                        e.savedLedEnable = ledEn;
                        e.hasLedEnable = (ledEn != 0u);
                    }
                    uint32_t lvl = 0;
                    uint8_t b8 = 0, lo12 = 0, hi12 = 0;
                    (void)bus_xfer(bus, TB710FU_SY7758_REG_BRT_8BIT, b8, false);
                    (void)bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_L, lo12, false);
                    (void)bus_xfer(bus, TB710FU_SY7758_REG_BRT_12BIT_H, hi12, false);
                    const uint32_t lvl12 = tb710fu_backlight_join12(lo12, hi12);
                    lvl = e.is12Bit ? lvl12 : (uint32_t)b8;
                    if (lvl == 0u && lvl12 > 0u) {
                        /* Some SY7758 revisions hold active 12-bit brightness in 0x10/0x11 even
                         * when DEV_CTL=0x82. Preserve the real non-zero register value. */
                        lvl = lvl12;
                        e.is12Bit = true;
                    }
                    e.curLevel = lvl;
                    e.savedLevel = lvl; /* 0 means external PWM; LED_ENABLE 0x16 controls power */
                    e.present = true;
                    ++found;
                    BL_LOG("se=%u regs brt8=0x%02x brt12=0x%03x (lo=%02x hi=%02x) led=0x%02x\n",
                           e.seNum, (unsigned)b8, lvl12, (unsigned)lo12, (unsigned)hi12,
                           (unsigned)e.savedLedEnable);
                }
            } else if (op == kOpPowerOff) {
                uint32_t cur = 0;
                if (!gBlPanelLevelUncertain && e.savedLevel > 0u &&
                    read_sy7758_level(bus, e.is12Bit, cur) && cur > 0u) {
                    e.savedLevel = cur;
                }
                bool ok = true;
                if (e.savedLevel > 0u) {
                    ok = write_sy7758_level(bus, e.is12Bit, 0u);
                }
                if (e.hasLedEnable) {
                    uint8_t zero = 0u;
                    ok = bus_xfer(bus, TB710FU_SY7758_REG_LED_ENABLE, zero, true) && ok;
                }
                if (ok) {
                    e.curLevel = 0u;
                    ++acted;
                }
            } else if (op == kOpPowerOn) {
                bool ok = true;
                if (e.hasLedEnable) {
                    uint8_t en = e.savedLedEnable;
                    ok = bus_xfer(bus, TB710FU_SY7758_REG_LED_ENABLE, en, true);
                    if (e.savedLevel > 0u) IODelay(5000);
                }
                if (e.savedLevel > 0u) {
                    ok = write_sy7758_level(bus, e.is12Bit, e.savedLevel) && ok;
                }
                if (ok) {
                    e.curLevel = e.savedLevel;
                    ++acted;
                }
            } else if (op == kOpSetLevel) {
                const uint32_t clamped = e.is12Bit
                    ? tb710fu_backlight_clamp(reqLevel)
                    : (reqLevel > 255u ? 255u : reqLevel);
                if (clamped > 0u) {
                    e.savedLevel = clamped;
                    if (e.hasLedEnable) {
                        uint8_t en = e.savedLedEnable;
                        (void)bus_xfer(bus, TB710FU_SY7758_REG_LED_ENABLE, en, true);
                    }
                }
                if (write_sy7758_level(bus, e.is12Bit, clamped)) {
                    e.curLevel = clamped;
                    if (clamped == 0u && e.hasLedEnable) {
                        uint8_t zero = 0u;
                        (void)bus_xfer(bus, TB710FU_SY7758_REG_LED_ENABLE, zero, true);
                    }
                    ++acted;
                }
            }
            e.failure = bus.failure;
            e.irq = bus.irq;
            bus_release(bus);
        }
        unmap_bl_region(bus.reg);
    }

    if (op == kOpPowerOn && acted == 2u) gBlPanelLevelUncertain = false;
    if (op == kOpProbe && found == 0u) result = -19;
    if (op != kOpProbe && op != kOpPanelLevel && acted == 0u) result = -5;
    if (requireBoth && acted != 2u) result = -5;

    /* Never unvote shared TB710FU_GCC_WRAP1_COMMON: SE4 touch and SE7 pogo
     * share the same QUP1 wrapper clock bits without a refcount, and clearing
     * them while SE4/SE7 perform GENI MMIO causes a synchronous AXI bus hang. */
    const uint32_t unvote = added & ~TB710FU_GCC_WRAP1_COMMON;
    if (unvote) {
        (void)tb710fu_qup1_vote_update(unvote, 0u);
    }
    gBlVoteAfter = tb710fu_qup1_vote_update(0u, 0u);
    unmap_bl_region(wrapper);
    unmap_bl_region(branches);
    return result;
}

// All transition state and both SY7758s share gBlLock. Display power,
// scanout, touch, pen and the PM ticket continue in their usual order. Only
// the LEDs wait for the console change. No timer runs during sleep entry.
enum LockDisplayStage { kResting, kNextWake, kCovered, kRestoring };
struct LockDisplay {
    thread_call_t watchdog;
    uint64_t until;
    uint64_t cooldown;
    int owner;
    int ticket;
    LockDisplayStage stage;
    unsigned retries;
    task_t parkedTask;
    uint32_t parkedEdge;
};
LockDisplay gLockDisplay{};

// Before WindowServer sleeps, the ordinary dark-panel input path makes a
// power tap a wake, not a second request to sleep. This temporary blank is
// separate from the once-only lock reservation. It is never an unlock.
struct IdleBlank {
    thread_call_t fallback;
    uint64_t until;
    uint32_t edge, ticket;
    int pid;
    bool transferable, claiming;
};
static IdleBlank gIdleBlank{};
static void endIdleBlank()
{
    gIdleBlank.claiming = false;
    if (gIdleBlank.until) {
        gIdleBlank.until = 0;
        thread_call_cancel(gIdleBlank.fallback);
    }
}

// A real display or platform OFF may arrive during an early blank. Pass
// that exact OFF to the first native owner, without a second edge or I2C.
// A manual power-button OFF or a cover closure cannot be claimed this way.
static bool adoptIdleBlankLocked(uint32_t *generation)
{
    const bool adopt = generation && gIdleBlank.transferable &&
        tb710fu_backlight_is_off() && tb710fu_backlight_power_gen() == gIdleBlank.edge &&
        tb710fu_cover_is_closed() != 1;
    endIdleBlank();
    gIdleBlank.transferable = false;
    if (adopt) *generation = gIdleBlank.edge;
    return adopt;
}

// Only a confirmed OFF edge may use a non-timed arm. Hold a task reference,
// never a proc reference (which can block exit/exec). Retire it outside the
// I2C lock as soon as the arm is consumed, cancelled or found stale.
static void unlockDisplayTransition(IOLock *lock)
{
    task_t drop = nullptr;
    if (gLockDisplay.stage != kNextWake || gLockDisplay.until != 0) {
        drop = gLockDisplay.parkedTask;
        gLockDisplay.parkedTask = nullptr;
    }
    IOLockUnlock(lock);
    if (drop) task_deallocate(drop);
}

static uint64_t lockDeadline(unsigned ms)
{
    uint64_t when;
    clock_interval_to_deadline(ms, kMillisecondScale, &when);
    return when;
}

static void idleBlankTimeout(thread_call_param_t, thread_call_param_t);
static void forgetLockDisplay();

static bool allowIdleBlankLocked(bool on, uint64_t word, int pid)
{
    if (tb710fu_backlight_native_is_zero() ||
        tb710fu_cover_is_closed() == 1 || gBlPanelLevelUncertain) return false;
    const uint32_t edge = tb710fu_backlight_power_gen();
    const uint32_t ticket = static_cast<uint32_t>(word) >> 1;
    if (on) {
        if (!gIdleBlank.until || gIdleBlank.edge != edge) return false;
        if (!pid) {
            if (word != gIdleBlank.until || mach_absolute_time() < word) return false;
            if (gIdleBlank.claiming && gLockDisplay.stage == kNextWake &&
                gLockDisplay.owner == gIdleBlank.pid &&
                gLockDisplay.ticket == static_cast<int>(gIdleBlank.ticket)) forgetLockDisplay();
            return gLockDisplay.stage == kResting;
        }
        return gLockDisplay.stage == kResting && edge == word >> 32 &&
               gIdleBlank.pid == pid && gIdleBlank.ticket == ticket &&
               mach_absolute_time() < gIdleBlank.until;
    }
    if (gLockDisplay.stage != kResting || edge != word >> 32 ||
        tb710fu_backlight_is_off() || !panel_level_supported() ||
        mach_absolute_time() < gLockDisplay.cooldown) return false;
    if (!gIdleBlank.fallback) {
        gIdleBlank.fallback = thread_call_allocate_with_options(idleBlankTimeout, nullptr,
            THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    }
    return gIdleBlank.fallback != nullptr;
}

static void startIdleBlankLocked(uint64_t word, int pid)
{
    gIdleBlank.transferable = true;
    gIdleBlank.claiming = false;
    gIdleBlank.edge = tb710fu_backlight_power_gen();
    gIdleBlank.ticket = static_cast<uint32_t>(word) >> 1;
    gIdleBlank.pid = pid;
    gIdleBlank.until = lockDeadline(6200);
    thread_call_enter1_delayed(gIdleBlank.fallback,
        reinterpret_cast<thread_call_param_t>(gIdleBlank.until), gIdleBlank.until);
}

static int darkenIdlePanelLocked()
{
    const int rc = physical_backlight_op(kOpPowerOff, 0, true);
    if (rc && physical_backlight_op(kOpPowerOn, 0, true))
        gBlPanelLevelUncertain = true;
    return rc;
}

static void forgetLockDisplay()
{
    gLockDisplay.stage = kResting;
    gLockDisplay.until = 0;
    gLockDisplay.owner = 0;
    gLockDisplay.ticket = 0;
    gLockDisplay.retries = 0;
}

static void armLockTimer(LockDisplayStage stage, unsigned ms)
{
    gLockDisplay.stage = stage;
    gLockDisplay.until = lockDeadline(ms);
    thread_call_enter1_delayed(gLockDisplay.watchdog,
        reinterpret_cast<thread_call_param_t>(gLockDisplay.until), gLockDisplay.until);
}

static int revealLockDisplay()
{
    // Never relight an off panel, including a second sleep racing a timer.
    if (gLockDisplay.stage < kCovered || tb710fu_backlight_is_off()) {
        forgetLockDisplay();
        return 0;
    }
    const int rc = physical_backlight_op(kOpPowerOn, 0, true);
    if (rc && gLockDisplay.retries < 3) {
        armLockTimer(kRestoring, 100u << gLockDisplay.retries++);
    } else {
        if (rc) {
            // Future real display operations must not be suppressed.
            gBlPanelLevelUncertain = true;
            BL_LOG("lock display restore failed on dual backlight rc=%d\n", rc);
        }
        forgetLockDisplay();
    }
    return rc ? EIO : 0;
}

static void lockDisplayTimeout(thread_call_param_t, thread_call_param_t deadline)
{
    IOLockLock(gBlLock);
    // An already dispatched timeout may belong to an earlier transition.
    // A new cover has its own deadline. An arm alone never touches LEDs.
    if (gLockDisplay.stage >= kCovered &&
        reinterpret_cast<uintptr_t>(deadline) == gLockDisplay.until &&
        mach_absolute_time() >= gLockDisplay.until) {
        if (gLockDisplay.stage == kCovered) {
            gLockDisplay.cooldown = lockDeadline(5000);
            BL_LOG("lock display timeout, restoring backlight\n");
        }
        (void)revealLockDisplay();
    }
    IOLockUnlock(gBlLock);
}

static void expireLockArm()
{
    if (gLockDisplay.stage != kNextWake) return;
    if (gLockDisplay.until) {
        if (mach_absolute_time() >= gLockDisplay.until) forgetLockDisplay();
        return;
    }
    const task_t owner = gLockDisplay.parkedTask;
    if (!owner || !task_is_active(owner) || task_is_halting(owner) ||
        !tb710fu_backlight_is_off() || tb710fu_backlight_power_gen() != gLockDisplay.parkedEdge)
        forgetLockDisplay();
}

static int requestLockDisplayLocked(int command, int pid, int ticket, bool claiming = false)
{
    expireLockArm();
    if (gLockDisplay.owner && (gLockDisplay.owner != pid || gLockDisplay.ticket != ticket))
        return EBUSY;
    if (command == 3) {
        if (!gIdleBlank.claiming || gLockDisplay.stage != kNextWake ||
            current_task() != gLockDisplay.parkedTask) return EINVAL;
        endIdleBlank();
        return revealLockDisplay();
    }
    if (gLockDisplay.stage == kNextWake && gLockDisplay.parkedTask &&
        (command != 0 || current_task() != gLockDisplay.parkedTask)) return EBUSY;
    if (gLockDisplay.stage == kRestoring) return EBUSY;
    if (command == 0) return revealLockDisplay();
    if (mach_absolute_time() < gLockDisplay.cooldown) return EBUSY;
    if (gLockDisplay.stage == kCovered) return command == 2 ? 0 : EBUSY;
    if (!panel_level_supported() || gBlPanelLevelUncertain) return ENXIO;
    if (!gLockDisplay.watchdog) {
        gLockDisplay.watchdog = thread_call_allocate_with_options(lockDisplayTimeout, nullptr,
            THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        if (!gLockDisplay.watchdog) return ENOMEM;
    }
    gLockDisplay.owner = pid;
    gLockDisplay.ticket = ticket;
    if (command == 1 || tb710fu_backlight_is_off()) {
        if (!claiming) endIdleBlank();
        if (gLockDisplay.stage != kNextWake) {
            gLockDisplay.stage = kNextWake;
            gLockDisplay.until = lockDeadline(45000);
        }
        return 0;
    }
    armLockTimer(kCovered, 4500);
    if (physical_backlight_op(kOpPowerOff, 0, true)) {
        // Even a failed transaction may have extinguished one chip.
        (void)revealLockDisplay();
        return EIO;
    }
    return 0;
}

static int run_backlight_op(BlOp op, uint32_t level)
{
    const bool litRequest = op == kOpPowerOn || (op == kOpSetLevel && level);
    const bool offRequest = op == kOpPowerOff || (op == kOpSetLevel && !level);
    if (litRequest) expireLockArm();
    if (litRequest && tb710fu_backlight_is_off() && gLockDisplay.stage == kNextWake) {
        if (panel_level_supported() && !gBlPanelLevelUncertain &&
            !gEngines[0].curLevel && !gEngines[1].curLevel) {
            armLockTimer(kCovered, 4500);
        } else {
            forgetLockDisplay();
        }
    }
    if (gLockDisplay.stage >= kCovered && !offRequest && op != kOpProbe) {
        // Cache the latest native, auto, manual or CDC level while both
        // chips are off. A reveal uses these levels, never a stale snapshot.
        if (level) {
            for (auto &engine : gEngines) engine.savedLevel = tb710fu_backlight_clamp(level);
        }
        return 0;
    }
    if (offRequest && gLockDisplay.stage == kCovered) {
        // The pair is already physically off. Consume the real power edge.
        forgetLockDisplay();
        return 0;
    }
    const int rc = physical_backlight_op(op, level);
    if (offRequest && gLockDisplay.stage == kRestoring && !rc) forgetLockDisplay();
    return rc;
}

int set_panel_level_locked(uint32_t level)
{
    if (!level || level > TB710FU_SY7758_MAX_LEVEL) return EINVAL;
    if (!panel_level_supported()) return ENXIO;
    if (tb710fu_backlight_is_off()) {
        for (auto &engine : gEngines) engine.savedLevel = level;
    } else {
        gBlLastResult = run_backlight_op(kOpPanelLevel, level);
        if (gBlLastResult) return -gBlLastResult;
    }
    ++gBlSets;
    return 0;
}

static constexpr uint32_t kNativeLevelOff = 0xFFFFFFFFu;
static constexpr uint64_t kLockScreenWakeSuppressNs = 12000000000ULL;
static volatile uint32_t gBlPowerGen = 0u;
static uint32_t gBlNativeZero = 0u;
static uint32_t gBlNativeOwnsOff = 0u;
static uint32_t gBlNativeSuppressedLogged = 0u;
static uint64_t gBlNativeOffTicks = 0u;

extern "C" void native_legacy_blank_power(bool off) __attribute__((weak));

static bool native_wake_suppress_elapsed(void)
{
    const uint64_t offTicks = __atomic_load_n(&gBlNativeOffTicks, __ATOMIC_ACQUIRE);
    const uint64_t nowTicks = mach_absolute_time();
    uint64_t elapsedNs = 0;
    if (offTicks != 0 && nowTicks >= offTicks) {
        absolutetime_to_nanoseconds(nowTicks - offTicks, &elapsedNs);
    }
    return elapsedNs >= kLockScreenWakeSuppressNs;
}

void apply_native_brightness(thread_call_param_t, thread_call_param_t)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return;
    IOLockLock(lock);
    uint64_t request = __atomic_load_n(&gBlNativeRequest, __ATOMIC_ACQUIRE);
    const uint32_t level = static_cast<uint32_t>(request);
    if (level == kNativeLevelOff) {
        IOLockUnlock(lock);
        uint32_t edge = 0;
        if (tb710fu_backlight_park(&edge)) {
            __atomic_store_n(&gBlNativeOffTicks, mach_absolute_time(), __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeSuppressedLogged, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeOwnsOff, 1u, __ATOMIC_RELEASE);
            BL_LOG("native brightness 0 -> backlight OFF\n");
        }
        return;
    }
    bool wakeAfterLevel = false;
    if (level) {
        if (set_panel_level_locked(level) == 0) {
            record_manual_trim_locked(level);
            __atomic_add_fetch(&gBlNativeSets, 1u, __ATOMIC_RELAXED);
            if (tb710fu_backlight_is_off() &&
                __atomic_load_n(&gBlNativeOwnsOff, __ATOMIC_ACQUIRE) != 0u) {
                const uint64_t offTicks = __atomic_load_n(&gBlNativeOffTicks, __ATOMIC_ACQUIRE);
                const uint64_t nowTicks = mach_absolute_time();
                uint64_t elapsedNs = 0;
                if (offTicks != 0 && nowTicks >= offTicks) {
                    absolutetime_to_nanoseconds(nowTicks - offTicks, &elapsedNs);
                }
                if (elapsedNs < kLockScreenWakeSuppressNs) {
                    /* Keep gBlNativeOwnsOff set so a real wake after the lock-screen
                     * suppression window still turns the backlight back ON. */
                    if (!__atomic_exchange_n(&gBlNativeSuppressedLogged, 1u, __ATOMIC_ACQ_REL)) {
                        BL_LOG("suppressing lock-screen native wake (%llu ms after off) -> backlight stays OFF\n",
                               (unsigned long long)(elapsedNs / 1000000ULL));
                    }
                } else {
                    wakeAfterLevel = true;
                }
            }
        } else {
            // A failed attempt only clears its own target so a repeated
            // request can try again without discarding a newer submission.
            const uint64_t cleared = request & ~uint64_t(UINT32_MAX);
            __atomic_compare_exchange_n(&gBlNativeRequest, &request, cleared, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    }
    IOLockUnlock(lock);
    if (wakeAfterLevel && tb710fu_backlight_power(true)) {
        BL_LOG("native brightness %u -> backlight ON\n", (unsigned)level);
    }
}

} /* namespace */

extern "C" int tb710fu_lock_display_state(void)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return -1;
    IOLockLock(lock);
    expireLockArm();
    int state = gLockDisplay.stage;
    unlockDisplayTransition(lock);
    return state;
}

extern "C" int tb710fu_lock_display_park(uint64_t value, int pid)
{
    const uint32_t edge = static_cast<uint32_t>(value >> 32);
    const bool claiming = (value & 0x80000000u) != 0;
    const uint32_t ticket = static_cast<uint32_t>(value) & 0x7fffffffu;
    if (pid <= 0 || !ticket || ticket > 0x1fffffffu) return EINVAL;
    task_t owner = current_task();
    if (IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeConsoleUser)
        != kIOReturnSuccess) return EPERM;
    IOLock *lock = ensure_bl_lock();
    if (!lock) return ENOMEM;
    task_reference(owner);
    IOLockLock(lock);
    expireLockArm();
    int rc = EBUSY;
    if (!tb710fu_backlight_is_off() || tb710fu_backlight_power_gen() != edge) {
        rc = ESTALE;
    } else if (claiming && !allowIdleBlankLocked(true, (uint64_t(edge) << 32) | (ticket << 1), pid)) {
        rc = ESTALE;
    } else if (gLockDisplay.stage == kResting) {
        // Reuse the same checks, ownership and watchdog as ordinary ARM.
        // No hardware writes, delayed callbacks or simulated wakes on OFF.
        rc = requestLockDisplayLocked(1, pid, static_cast<int>(ticket), claiming);
        if (!rc) {
            task_t stale = gLockDisplay.parkedTask;
            gLockDisplay.parkedTask = owner;
            gLockDisplay.parkedEdge = edge;
            gLockDisplay.until = 0;
            if (claiming) {
                // Keep a failure deadline until actual console departure.
                // A normal native OFF/ON cancels this independently.
                gIdleBlank.claiming = true;
                gIdleBlank.until = lockDeadline(4500);
                thread_call_enter1_delayed(gIdleBlank.fallback,
                    reinterpret_cast<thread_call_param_t>(gIdleBlank.until), gIdleBlank.until);
            }
            owner = stale;
        }
    }
    unlockDisplayTransition(lock);
    if (owner) task_deallocate(owner);
    return rc;
}

extern "C" int tb710fu_lock_display_request(int value, int pid)
{
    const int command = value & 3;
    if (pid <= 0 || value < 4) return EINVAL;
    if ((command == 1 || command == 2) && IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeConsoleUser)
                       != kIOReturnSuccess) return EPERM;
    IOLock *lock = ensure_bl_lock();
    if (!lock) return ENOMEM;
    IOLockLock(lock);
    const int rc = requestLockDisplayLocked(command, pid, value >> 2);
    unlockDisplayTransition(lock);
    return rc;
}

extern "C" void tb710fu_pen_dock_init(void)
{
    // Called once, after the shared VDDIO vote and PM registration. Publish
    // the lock last so neither the poller nor sleep can see a partial map.
    IOLock *lock = IOLockAlloc();
    if (!lock) return;
    if (!gDockIo.setup()) { IOLockFree(lock); return; }
    __atomic_store_n(&gDockLock, lock, __ATOMIC_RELEASE);
}

extern "C" void tb710fu_pen_dock_poll(uint64_t now_ms)
{
    IOLock *lock = __atomic_load_n(&gDockLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    gDock.tick(gDockIo, now_ms, tb710fu_pen_get() != 0,
               !__atomic_load_n(&gDockSleeping, __ATOMIC_ACQUIRE) && !tb710fu_backlight_is_off());
    __atomic_store_n(&gPenSearchPeer, gDock.peerState(now_ms) ? gDock.peer : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenHallSample, gDock.hallSample(now_ms), __ATOMIC_RELEASE);
    __atomic_store_n(&gPenDockState, gDock.activity(), __ATOMIC_RELEASE);
    IOLockUnlock(lock);
}

extern "C" tb710fu_pen_dock_snapshot tb710fu_pen_dock_read(uint64_t now_ms)
{
    IOLock *lock = __atomic_load_n(&gDockLock, __ATOMIC_ACQUIRE);
    if (!lock) return {-1, -1, 0, "unavailable", "not-ready", "unknown", -1, -1, 0};
    IOLockLock(lock);
    const auto result = gDock.snapshot(__atomic_load_n(&gPenHallSample, __ATOMIC_ACQUIRE), now_ms);
    IOLockUnlock(lock);
    return result;
}

// Called only for public LE advertising / connection addresses. Zero
// means that there is no reliable comparison for this search.
extern "C" int tb710fu_pen_dock_compare(const uint8_t *address, uint64_t now_ms)
{
    if (!address || !tb710fu_pen_pairing_get()) return 0;
    const uint64_t hall = __atomic_load_n(&gPenHallSample, __ATOMIC_ACQUIRE);
    int age = -1;
    const int mask = Tb710fuPenDock::hallStatus(hall, now_ms, &age);
    if (mask < 0) return 0;
    const uint64_t peer = __atomic_load_n(&gPenSearchPeer, __ATOMIC_ACQUIRE);
    const uint64_t tip = mask == 0 ? tb710fu_pen_search_tip() : 0;
    if (hall != __atomic_load_n(&gPenHallSample, __ATOMIC_ACQUIRE)) return 0;
    return Tb710fuPenDock::compareSearch(mask, peer, tip, address);
}

extern "C" uint32_t tb710fu_pen_dock_state(void)
{
    return __atomic_load_n(&gPenDockState, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_pen_dock_off(void)
{
    IOLock *lock = __atomic_load_n(&gDockLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    gDock.tick(gDockIo, 0, false, !__atomic_load_n(&gDockSleeping, __ATOMIC_ACQUIRE));
    __atomic_store_n(&gPenSearchPeer, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenHallSample, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenDockState, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
}

extern "C" void tb710fu_pen_dock_suspend(int sleeping)
{
    __atomic_store_n(&gDockSleeping, sleeping != 0, __ATOMIC_RELEASE);
    if (sleeping) tb710fu_pen_dock_off();
}

extern "C" void tb710fu_backlight_init(void)
{
    int enabled = 1;
    PE_parse_boot_argn("tb710fu-backlight", &enabled, sizeof(enabled));
    if (enabled == 0) {
        BL_LOG("disabled (tb710fu-backlight=0)\n");
        return;
    }
    IOLock *lock = ensure_bl_lock();
    if (!lock) return;
    IOLockLock(lock);
    if (!gBlProbed) {
        gBlProbed = true;
        gBlLastResult = run_backlight_op(kOpProbe, 0u);
        gBlEnabled = (gBlLastResult == 0);
        for (unsigned i = 0; i < 2u; ++i) {
            const auto &e = gEngines[i];
            BL_LOG("se=%u mode=%s present=%u id=0x%02x ctl=0x%02x 12bit=%u led=0x%02x level=%u "
                   "pins=%x/%x branch=0x%08x fw=0x%08x if=0x%x clk=0x%x scl=0x%x err=0x%x\n",
                   e.seNum, e.usedGpio ? "gpio" : "geni", e.present ? 1u : 0u,
                   (unsigned)e.devId, (unsigned)e.devCtl, e.is12Bit ? 1u : 0u,
                   (unsigned)e.savedLedEnable, e.curLevel, e.pins[0], e.pins[1],
                   e.branch, e.fw, e.ifDis, e.clk, e.scl, e.failure);
        }
        BL_LOG("probe rc=%d enabled=%u votes=%x/%x/%x\n",
               gBlLastResult, gBlEnabled ? 1u : 0u, gBlVoteBefore, gBlVoteHeld, gBlVoteAfter);
    }
    IOLockUnlock(lock);
}

extern "C" volatile uint32_t native_legacy_panel_off = 0u;

extern "C" void tb710fu_sensors_panel_changed(void) __attribute__((weak_import));

// Workers re-read the panel state after the backlight lock is released.
// Both edges must interrupt active and idle waits, including an OFF edge
// just before the governors switch to their long dark-panel timeout.
static void notifyPanelChange()
{
    tb710fu_touch_panel_changed();
    if (tb710fu_sensors_panel_changed) tb710fu_sensors_panel_changed();
    tb710fu_governor_policy_changed();
}

// Under the backlight lock. Count display PM edges. A temporary LED hold
// has no PM edge and must not affect the sleep/pen generation.
// Mach uptime excludes platform sleep. No timer, display query or I2C read.
static uint64_t gBlDarkStart, gBlDarkTotal;
static uint32_t gBlFailures;

static void accountPanelEdge(bool on)
{
    const uint64_t now = mach_absolute_time();
    if (!on) gBlDarkStart = now;
    else if (now >= gBlDarkStart) gBlDarkTotal += now - gBlDarkStart;
    else ++gBlFailures;
    __atomic_add_fetch(&gBlPowerGen, 1u, __ATOMIC_ACQ_REL);
}

extern "C" int tb710fu_backlight_snapshot(uint32_t *edges, uint64_t *awakeMs,
                                           uint64_t *darkMs, uint32_t *failures)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock || !IOLockTryLock(lock)) return -1;
    const uint64_t now = mach_absolute_time();
    const bool dark = tb710fu_backlight_is_off();
    const bool valid = gBlEnabled && !gBlLastResult && (!dark || now >= gBlDarkStart);
    const uint64_t total = gBlDarkTotal + (dark && valid ? now - gBlDarkStart : 0);
    *edges = __atomic_load_n(&gBlPowerGen, __ATOMIC_ACQUIRE);
    *failures = gBlFailures;
    IOLockUnlock(lock);
    if (!valid || total > now) return -1;
    uint64_t a = 0, d = 0;
    absolutetime_to_nanoseconds(now, &a);
    absolutetime_to_nanoseconds(total, &d);
    *awakeMs = a / 1000000ull;
    *darkMs = d / 1000000ull;
    return dark ? 1 : 0;
}

// For a sleep transition, capture or check the physical edge under the
// same lock as the I2C operation. Ordinary requests remain idempotent.
static bool changeBacklightPower(bool on, uint32_t *ticket, uint64_t idle = 0, int pid = 0)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return false;
    IOLockLock(lock);
    if (!gBlProbed) {
        int enabled = 1;
        PE_parse_boot_argn("tb710fu-backlight", &enabled, sizeof(enabled));
        if (enabled != 0) {
            gBlProbed = true;
            gBlLastResult = run_backlight_op(kOpProbe, 0u);
            gBlEnabled = (gBlLastResult == 0);
        }
    }
    if (!gBlEnabled) {
        IOLockUnlock(lock);
        return false;
    }
    const bool currentlyOff = (__atomic_load_n(&gBlPanelOff, __ATOMIC_ACQUIRE) != 0u);
    if (idle && !allowIdleBlankLocked(on, idle, pid)) {
        IOLockUnlock(lock);
        return false;
    }
    if (!idle && !on && currentlyOff) {
        const bool adopted = adoptIdleBlankLocked(ticket);
        IOLockUnlock(lock);
        return !ticket || adopted;
    }
    if (currentlyOff != on) {
        IOLockUnlock(lock);
        return !ticket && !idle;
    }
    if (ticket && on && *ticket != __atomic_load_n(&gBlPowerGen, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(lock);
        return false;
    }
    /* Preserve the GOP scanout. With an armed lock transition the SY7758s
     * remain dark while WindowServer prepares the new session. */
    // A delayed successful relight must not end the next sleep request.
    const uint64_t penToken = on ? tb710fu_pen_sleep_token() : 0;
    if (idle && !on) {
        gBlLastResult = darkenIdlePanelLocked();
    } else {
        gBlLastResult = run_backlight_op(on ? kOpPowerOn : kOpPowerOff, 0u);
    }
    if (gBlLastResult == 0) {
        accountPanelEdge(on);
        if (idle && !on) startIdleBlankLocked(idle, pid);
        else { endIdleBlank(); gIdleBlank.transferable = false; }
        if (ticket && !on) *ticket = __atomic_load_n(&gBlPowerGen, __ATOMIC_RELAXED);
        __atomic_store_n(&gBlPanelOff, on ? 0u : 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&native_legacy_panel_off, on ? 0u : 1u, __ATOMIC_RELEASE);
        if (on) {
            __atomic_store_n(&gBlNativeOwnsOff, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeSuppressedLogged, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeZero, 0u, __ATOMIC_RELEASE);
            ++gBlWakes;
            gAutoJumpNext = true;
        }
        else ++gBlSleeps;
        BL_LOG("power %s ok (sleeps=%u wakes=%u level=%u/%u)\n",
               on ? "ON" : "OFF", gBlSleeps, gBlWakes, gEngines[0].curLevel, gEngines[1].curLevel);
    } else {
        ++gBlFailures;
        BL_LOG("power %s FAILED rc=%d (err=%x/%x)\n",
               on ? "ON" : "OFF", gBlLastResult, gEngines[0].failure, gEngines[1].failure);
    }
    const bool ok = (gBlLastResult == 0);
    unlockDisplayTransition(lock);
    if (ok) notifyPanelChange();
    if (ok && penToken) tb710fu_pen_sleep_relit(penToken);
    return ok;
}

extern "C" bool tb710fu_backlight_is_off(void)
{
    return __atomic_load_n(&gBlPanelOff, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" uint32_t tb710fu_backlight_power_gen(void)
{
    return __atomic_load_n(&gBlPowerGen, __ATOMIC_ACQUIRE);
}

extern "C" bool tb710fu_backlight_power(bool on)
{
    return changeBacklightPower(on, nullptr);
}

extern "C" bool tb710fu_backlight_park(uint32_t *offGeneration)
{
    return offGeneration && changeBacklightPower(false, offGeneration);
}

extern "C" bool tb710fu_backlight_unpark(uint32_t offGeneration)
{
    return changeBacklightPower(true, &offGeneration);
}

extern "C" int tb710fu_backlight_set_level(uint32_t level)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return -12;
    IOLockLock(lock);
    if (!gBlEnabled) {
        IOLockUnlock(lock);
        return -19;
    }
    const bool currentlyOff = tb710fu_backlight_is_off();
    const bool waking = level && currentlyOff;
    const bool sleeping = !level && !currentlyOff;
    const uint64_t penToken = waking ? tb710fu_pen_sleep_token() : 0;
    gBlLastResult = run_backlight_op(kOpSetLevel, level);
    if (gBlLastResult == 0) {
        endIdleBlank();
        gIdleBlank.transferable = false;
        ++gBlSets;
        if (waking || sleeping) accountPanelEdge(waking);
        __atomic_store_n(&gBlPanelOff, level == 0u ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&native_legacy_panel_off, level == 0u ? 1u : 0u, __ATOMIC_RELEASE);
        if (waking) {
            __atomic_store_n(&gBlNativeOwnsOff, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeSuppressedLogged, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gBlNativeZero, 0u, __ATOMIC_RELEASE);
        }
    }
    if (gBlLastResult != 0) ++gBlFailures;
    const int rc = gBlLastResult;
    unlockDisplayTransition(lock);
    if (!rc && (waking || sleeping)) notifyPanelChange();
    if (!rc && penToken) tb710fu_pen_sleep_relit(penToken);
    return rc;
}

namespace {
static void idleBlankTimeout(thread_call_param_t, thread_call_param_t deadline)
{
    // A stopped controller must not leave an unlocked display blank. Never
    // override native display sleep, a closed lid, another OFF or a handoff.
    (void)changeBacklightPower(true, nullptr, reinterpret_cast<uintptr_t>(deadline));
}
}

extern "C" int tb710fu_idle_blank(uint64_t value, int pid)
{
    const uint32_t ticket = static_cast<uint32_t>(value) >> 1;
    if (pid <= 0 || !ticket || ticket > 0x1fffffffu) return EINVAL;
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeConsoleUser)
        != kIOReturnSuccess) return EPERM;
    return changeBacklightPower(!(value & 1), nullptr, value, pid) ? 0 : EBUSY;
}

extern "C" int tb710fu_backlight_panel_get(int *percent)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return ENOMEM;
    IOLockLock(lock);
    int error = 0;
    if (!panel_level_supported()) {
        error = ENXIO;
    } else if ((!tb710fu_backlight_is_off() && gBlPanelLevelUncertain) ||
               gEngines[0].savedLevel != gEngines[1].savedLevel) {
        error = EIO;
    } else {
        *percent = (int)tb710fu_backlight_percent_for_level(gEngines[0].savedLevel);
    }
    IOLockUnlock(lock);
    return error;
}

extern "C" int tb710fu_backlight_panel_set(int percent)
{
    if (percent < 1 || percent > 100) return EINVAL;
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeConsoleUser) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return EPERM;

    IOLock *lock = ensure_bl_lock();
    if (!lock) return ENOMEM;
    IOLockLock(lock);
    const uint32_t level = tb710fu_backlight_level_for_percent((unsigned)percent);
    const int error = set_panel_level_locked(level);
    if (error == 0) record_manual_trim_locked(level);
    IOLockUnlock(lock);
    return error;
}

extern "C" void tb710fu_backlight_auto_enable(int enabled)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return;
    IOLockLock(lock);
    gAutoEnabled = enabled ? 1 : 0;
    if (gAutoEnabled) gAutoJumpNext = true;
    IOLockUnlock(lock);
}

extern "C" int tb710fu_backlight_auto_get_enabled(void)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return 0;
    IOLockLock(lock);
    const int v = gAutoEnabled;
    IOLockUnlock(lock);
    return v;
}

extern "C" void tb710fu_backlight_auto_lux(uint32_t milli_lux)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return;
    IOLockLock(lock);
    gAutoLastMlux = milli_lux;
    if (!gAutoHasLux || gAutoJumpNext) {
        gAutoEmaMlux = milli_lux;
    } else {
        // Asymmetric EMA: 40% new weight on brightening, 25% on darkening for calm indoor feel
        const uint32_t w = (milli_lux > gAutoEmaMlux) ? 4u : 2u;
        gAutoEmaMlux = (uint32_t)(((uint64_t)gAutoEmaMlux * (10u - w) + (uint64_t)milli_lux * w) / 10u);
    }
    gAutoHasLux = true;
    const uint32_t base = tb710fu_backlight_level_for_mlux(gAutoEmaMlux);
    const uint32_t goal = clamp_auto_level((int32_t)base + gAutoTrim);
    const uint32_t cur = gEngines[0].savedLevel ? gEngines[0].savedLevel : base;
    const uint32_t diff = (goal > cur) ? (goal - cur) : (cur - goal);
    // Deadband of 40 levels (~1%) unless jumping immediately on wake or large swing
    if (gAutoJumpNext || !gAutoBaseLevel || diff >= 40u) {
        gAutoBaseLevel = base;
        gAutoGoalLevel = goal;
    }
    if (gAutoEnabled && gAutoJumpNext && panel_level_supported() && !tb710fu_backlight_is_off()) {
        if (set_panel_level_locked(gAutoGoalLevel) == 0) {
            ++gAutoSets;
            gAutoJumpNext = false;
        }
    }
    IOLockUnlock(lock);
}

extern "C" bool tb710fu_backlight_auto_tick(void)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return false;
    IOLockLock(lock);
    if (!gAutoEnabled || !gAutoHasLux || !gAutoGoalLevel || !panel_level_supported() || tb710fu_backlight_is_off()) {
        IOLockUnlock(lock);
        return false;
    }
    const uint32_t cur = gEngines[0].savedLevel;
    const uint32_t goal = gAutoGoalLevel;
    if (!cur || cur == goal) {
        IOLockUnlock(lock);
        return false;
    }
    uint32_t next = goal;
    if (!gAutoJumpNext) {
        const uint32_t dist = (goal > cur) ? (goal - cur) : (cur - goal);
        uint32_t step = dist / 4u;
        if (step < 24u) step = 24u;
        if (step > 140u) step = 140u;
        if (dist <= step) {
            next = goal;
        } else {
            next = (goal > cur) ? (cur + step) : (cur - step);
        }
    }
    if (set_panel_level_locked(next) == 0) {
        ++gAutoSets;
        gAutoJumpNext = false;
    }
    const bool more = (gEngines[0].savedLevel != goal);
    IOLockUnlock(lock);
    return more;
}

extern "C" void tb710fu_backlight_auto_get_info(uint32_t *out_mlux, int32_t *out_trim,
                                                uint32_t *out_goal, uint32_t *out_cur)
{
    IOLock *lock = ensure_bl_lock();
    if (!lock) return;
    IOLockLock(lock);
    if (out_mlux) *out_mlux = gAutoLastMlux;
    if (out_trim) *out_trim = gAutoTrim;
    if (out_goal) *out_goal = gAutoGoalLevel;
    if (out_cur)  *out_cur  = gEngines[0].savedLevel;
    IOLockUnlock(lock);
}

extern "C" bool tb710fu_backlight_start_native(int *percent)
{
    int mode = 1;
    PE_parse_boot_argn("tb710fu-backlight", &mode, sizeof(mode));
    if (mode < 2 || tb710fu_backlight_panel_get(percent) != 0) return false;
    IOLockLock(gBlLock);
    if (!__atomic_load_n(&gBlNativeCall, __ATOMIC_ACQUIRE)) {
        const auto call = thread_call_allocate_with_options(apply_native_brightness, nullptr,
            THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        __atomic_store_n(&gBlNativeCall, call, __ATOMIC_RELEASE);
    }
    const bool ready = gBlNativeCall != nullptr;
    IOLockUnlock(gBlLock);
    return ready;
}

extern "C" bool tb710fu_backlight_native_is_zero(void)
{
    return __atomic_load_n(&gBlNativeZero, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" void tb710fu_backlight_submit_native(uint64_t bits)
{
    const auto call = __atomic_load_n(&gBlNativeCall, __ATOMIC_ACQUIRE);
    if (!call) return;
    const bool zeroNits = ((bits & 0x7fffffffffffffffULL) == 0ULL);
    uint32_t level = 0u;
    bool clearedNativeZero = false;
    if (zeroNits) {
        __atomic_store_n(&gBlNativeZero, 1u, __ATOMIC_RELEASE);
        level = kNativeLevelOff;
    } else {
        level = tb710fu_backlight_level_for_swap_nits(bits);
        if (!level) return;
        clearedNativeZero = (__atomic_exchange_n(&gBlNativeZero, 0u, __ATOMIC_ACQ_REL) != 0u);
    }
    if (clearedNativeZero && tb710fu_backlight_is_off() &&
        __atomic_load_n(&gBlNativeOwnsOff, __ATOMIC_ACQUIRE) == 0u &&
        native_legacy_blank_power) {
        native_legacy_blank_power(false);
    }
    const bool pendingNativeWake =
        !zeroNits && tb710fu_backlight_is_off() &&
        __atomic_load_n(&gBlNativeOwnsOff, __ATOMIC_ACQUIRE) != 0u &&
        native_wake_suppress_elapsed();
    uint64_t previous = __atomic_load_n(&gBlNativeRequest, __ATOMIC_RELAXED);
    do {
        if (static_cast<uint32_t>(previous) == level &&
            !(zeroNits && !tb710fu_backlight_is_off()) &&
            !pendingNativeWake) return;
        const uint32_t sequence = static_cast<uint32_t>(previous >> 32) + 1u;
        const uint64_t next = (uint64_t(sequence) << 32) | level;
        if (__atomic_compare_exchange_n(&gBlNativeRequest, &previous, next, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            thread_call_enter(call);
            return;
        }
    } while (true);
}

extern "C" void tb710fu_backlight_report(void)
{
    printf("TB710FU Backlight: enabled=%u off=%u rc=%d sleeps=%u wakes=%u sets=%u native=%u votes=%x/%x/%x\n",
           gBlEnabled ? 1u : 0u, (unsigned)__atomic_load_n(&gBlPanelOff, __ATOMIC_ACQUIRE),
           gBlLastResult, gBlSleeps, gBlWakes, gBlSets,
           __atomic_load_n(&gBlNativeSets, __ATOMIC_RELAXED), gBlVoteBefore, gBlVoteHeld, gBlVoteAfter);
    for (unsigned i = 0; i < 2u; ++i) {
        const auto &e = gEngines[i];
        printf("TB710FU Backlight:   se=%u mode=%s present=%u id=0x%02x ctl=0x%02x 12bit=%u "
               "led=0x%02x cur=%u saved=%u pins=%x/%x branch=%x fw=%x if=%x clk=%x scl=%x err=%x\n",
               e.seNum, e.usedGpio ? "gpio" : "geni", e.present ? 1u : 0u,
               (unsigned)e.devId, (unsigned)e.devCtl, e.is12Bit ? 1u : 0u,
               (unsigned)e.savedLedEnable, e.curLevel, e.savedLevel, e.pins[0], e.pins[1],
               e.branch, e.fw, e.ifDis, e.clk, e.scl, e.failure);
    }
}
