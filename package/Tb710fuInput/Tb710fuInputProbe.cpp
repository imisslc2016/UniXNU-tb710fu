/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB710FU touchscreen (Novatek NT36532 over QUPv3 GENI SPI) and PMIC keys.
 *
 * This file is the only part that touches IOKit. Every decision it makes is
 * implemented in the C layer next to it and host-tested:
 *   Tb710fuGeni.c        SE register model and FIFO transfer
 *   Tb710fuNvt.c         NT36532 framing, chip id, 60x40 decode
 *   Tb710fuTracker.c     stable contact identifiers and clamping
 *   Tb710fuHid.c         descriptors and report packing
 *   Tb710fuKeys.c        PON/GPIO key policy
 *   Tb710fuSpmi.c        arbiter v7 observer reads
 *
 * IOKit-side facts that are not negotiable on macOS 27.3 arm64e:
 *
 *   - IOHIDDevice belongs to a prelinked Apple kext. Naming it in C++ would
 *     create link symbols this fileset does not export, so the device is
 *     allocated by the live metaclass (`OSMetaClass::allocClassWithName`, which
 *     runs the class's own constructor and field initialisers) and its vtable
 *     is adopted: every entry is copied, re-signed for the new slot address
 *     with the diversity the shipped table carries, and exactly one slot
 *     (newReportDescriptor, 284) is replaced. The table and the named slots
 *     come from this board's prelinked kernel, see Tb710fuInputHidSlots.h.
 *   - the vptr itself is signed with ptrauth_key_cxx_vtable_pointer and the
 *     OSMetaClassBase diversity 0xcda1 blended with the object address, the
 *     same convention package/Tb710fuEthernet.cpp uses.
 *   - MMIO is mapped through IODeviceMemory and touched only through the
 *     aligned 32-bit helpers in Tb710fuMem.h: no memcpy/memset over a mapping
 *     (ESR 0x96000061 on SM8650) and no volatile++ arithmetic.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "ArmCpuSleep.h"
#include "Tb710fuStandby.h"
#include "Tb710fuPenSleep.h"
#include "Tb710fuTouchPacing.h"
#include "../Tb710fuPowerPolicy.h"
#include "Tb710fuPogoTrackpad.h"
#include "Opd2515TouchProto.h"
#include "Opd2515TouchGesture.h"
#include "Tb710fuKeyboard.h"
#include "Tb710fuVirtualKeyboard.h"
#include "Tb710fuTouchRouting.h"
#include "Tb710fuTorch.h"

extern "C" int armcpu_sleep_register(const struct armcpu_sleep_board *);
extern "C" volatile struct armcpu_sleep_stats armcpu_sleep_stats;
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *state, uint64_t *count) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
extern "C" void tb710fu_cdc_sleep_suspend(void) __attribute__((weak_import));
extern "C" void tb710fu_cdc_sleep_resume(void) __attribute__((weak_import));
extern "C" uint32_t tb710fu_cdc_usb_session(void) __attribute__((weak_import));
extern "C" void tb710fu_gop_sleep_suspend(void) __attribute__((weak_import));
extern "C" bool tb710fu_gop_sleep_resume(void) __attribute__((weak_import));
extern "C" uint32_t tb710fu_gop_scanout_stops(void) __attribute__((weak_import));
extern "C" bool tb710fu_gop_retry_on_power(bool *ready) __attribute__((weak_import));
extern "C" void tb710fu_cpu_sleep_prepare(void) __attribute__((weak_import));
extern "C" void tb710fu_cpu_sleep_resume(void) __attribute__((weak_import));
extern "C" void tb710fu_a750_sleep_prepare(void) __attribute__((weak_import));
extern "C" void tb710fu_a750_sleep_resume(void) __attribute__((weak_import));
extern "C" void tb710fu_audio_sleep_suspend(void) __attribute__((weak_import));
extern "C" void tb710fu_audio_sleep_resume(void) __attribute__((weak_import));
extern "C" void tb710fu_lpm_init_boot(void) __attribute__((weak_import));
extern "C" void tb710fu_lpm_before_sleep(void) __attribute__((weak_import));
extern "C" void tb710fu_lpm_enter_masked(void) __attribute__((weak_import));
extern "C" int tb710fu_lpm_exit_masked(void) __attribute__((weak_import));
extern "C" int tb710fu_lpm_pmic_should_wake(void) __attribute__((weak_import));
extern "C" void tb710fu_lpm_after_wake(void) __attribute__((weak_import));
extern "C" volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern "C" unsigned int tb710fu_wake_ready;
#include <IOKit/IOLocks.h>
extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void) __attribute__((weak_import));
extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t address, uint32_t mask, uint32_t value) __attribute__((weak_import));
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/IOCatalogue.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>

extern "C" {
#include "Tb710fuGeni.h"
#include "Tb710fuHid.h"
#include "Tb710fuInput.h"
#include "Tb710fuInputConfig.h"
#include "Tb710fuInputHardware.h"
#include "Tb710fuInputHidSlots.h"
#include "Tb710fuKeys.h"
#include "Tb710fuMem.h"
#include "Tb710fuNvt.h"
#include "Tb710fuNvtFirmware.h"
#include "Tb710fuSpmi.h"
#include "Tb710fuTracker.h"
#include "Tb710fuPogoLed.h"

int tb710fu_fw_open_addon_path(const char *path, void **handle, uint64_t *size) __attribute__((weak_import));
int tb710fu_fw_read(void *handle, uint64_t offset, void *to, size_t length) __attribute__((weak_import));
void tb710fu_fw_close(void *handle) __attribute__((weak_import));
}

#if defined(__arm64e__)
#include <ptrauth.h>
#else
#error "TB710FU input targets arm64e: pointer authentication is part of the ABI"
#endif

#define TB710FU_LOG(fmt, ...) IOLog("TB710FU input: " fmt, ##__VA_ARGS__)

/* Must have external linkage: it is the kernel's own kmod_info, resolved at
 * link time against the fileset. Declaring it inside the anonymous namespace
 * below gives it internal linkage and fails -Wundefined-internal. */
extern kmod_info_t g_kernel_kmod_info;

/* Kernel libkern XML unserializer (external C++ linkage, exported symbol
 * __Z16OSUnserializeXMLPKcPP8OSString in prelinked kernel.macho). */
extern OSObject *OSUnserializeXML(const char *xmlString, OSString **errorString);

namespace {

/* ---- mapping ---- */

/* Plain data so the file has no static constructors: every global below is
 * trivially initialised and nothing runs before the service list calls in. */
struct Region {
    IOMemoryMap *keep;
    uintptr_t va;
};

bool map_region(uint64_t phys, uint64_t length, Region &region)
{
    IODeviceMemory *memory = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)length);

    if (!memory) return false;
    region.keep = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    region.va = region.keep ? (uintptr_t)region.keep->getVirtualAddress() : 0;
    return region.va != 0;
}

inline uint32_t rd32(const Region &region, uint32_t offset)
{
    return tb710fu_mmio_read32((const void *)region.va, offset);
}

inline void wr32(const Region &region, uint32_t offset, uint32_t value)
{
    tb710fu_mmio_write32((void *)region.va, offset, value);
    tb710fu_mmio_fence();
}

#include "Tb710fuPogo.h"

/* ---- state ---- */

Region gSe;
Region gWrap;
Region gSpiPins;
Region gSpmiCore;
Region gSpmiObs;
Region gSpmiCnfg;
Region gCoverPin;
Region gFlashCh;
int gFlashApid = -1;
int gRtcApid = -1;
char gRtcStatus[224] = "rtc: uninit";
uint8_t gRtcCtrl = 0u;
uint8_t gRtcOwner = 0xFFu;
uint32_t gRtcAnchorRaw = 0u;
uint64_t gRtcAnchorSec = 0u;
uint64_t gRtcAnchorUsec = 0u;
uint32_t gRtcAnchorSeq = 0u;
int gRtcAnchorValid = 0;
struct sysctl_oid gRtcStatusOid;
IOLock *gTorchLock = nullptr;
tb710fu_torch::Gate gTorchGate = {};
void torchPark(bool terminal);
void torchResume();
void torchExpire(bool sampled);
Region gQupVote;
IOLock *gQupVoteLock = nullptr;
bool gUseGpioSpi = false;

struct tb710fu_geni_spi gGeni;
struct tb710fu_nvt_bus gNvtBus;
struct tb710fu_nvt_chip gChip;
struct tb710fu_tracker gTracker;
struct tb710fu_spmi gSpmi;
struct tb710fu_keys gKeys;
struct tb710fu_key_filter gKeyFilter;
struct tb710fu_input_options gOptions;

bool rtc_read_counter(uint32_t *out);
void rtc_update_anchor(void);

enum HidDeviceKind {
    kHidTouch = 0,
    kHidKeys = 1,
    kHidPointer = 2,
    kHidKeyboard = 3,
    kHidAls = 4,
    kHidAccel = 5,
    kHidPen = 6,
    kHidTrackpad = 8,
    kHidTouchCtrl = 9,
    kHidPogoTrackpad = 10,
    kHidVirtualKeyboard = 11,
};

struct InputBuffers {
    struct tb710fu_nvt_core core;
    uint8_t scratch[TB710FU_NVT_READ_MAX];
    uint8_t rx[TB710FU_NVT_READ_MAX];
    uint8_t frame[TB710FU_NVT_READ_BYTES];
    uint64_t touchVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t keysVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t pointerVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t keyboardVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t virtualKeyboardVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t alsVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t accelVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t penVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t trackpadVtable[TB710FU_HID_VTABLE_SLOTS];
    uint64_t touchCtrlVtable[TB710FU_HID_VTABLE_SLOTS];
    opd2515_touch::TouchGestureEngine gesture;
    tb_touch::Control requested;
    tb_touch::Routing routing;
    uint64_t pogoTrackpadVtable[TB710FU_HID_VTABLE_SLOTS];
};
InputBuffers *gBuf = nullptr;

::IOService *gTouchDevice = nullptr;
::IOService *gKeysDevice = nullptr;
::IOService *gPointerDevice = nullptr;
::IOService *gKeyboardDevice = nullptr;
::IOService *gVirtualKeyboardDevice = nullptr;
::IOService *gAlsDevice = nullptr;
::IOService *gAccelDevice = nullptr;
::IOService *gPenDevice = nullptr;
IONotifier *gPenInterfaceObserver = nullptr;
IONotifier *gPenServiceObserver = nullptr;
int gPenPublishedTip = -1;
::IOService *gTrackpadDevice = nullptr;
::IOService *gTouchCtrlDevice = nullptr;
::IOService *gPogoTrackpadDevice = nullptr;
::IOService *gHidResource = nullptr;

bool gTouchVtableReady = false;
bool gKeysVtableReady = false;
bool gPointerVtableReady = false;
bool gKeyboardVtableReady = false;
bool gAlsVtableReady = false;
bool gAccelVtableReady = false;
bool gPenVtableReady = false;
bool gTrackpadVtableReady = false;
bool gTouchCtrlVtableReady = false;
bool gPogoTrackpadVtableReady = false;
bool gHidMetaAttempted = false;
bool gTouchReportSent = false;
bool gKeysReportSent = false;
bool gPointerReportSent = false;
bool gPenReleasePending = false;
bool gPenActive = false;
volatile uint32_t gAlsReady = 0u;
volatile uint32_t gAccelReady = 0u;
IOLock *gSensorHidLock = nullptr;

thread_t gTouchThread = nullptr;
thread_t gKeysThread = nullptr;
thread_t gPogoThread = nullptr;
int gStop = 0;

IOBufferMemoryDescriptor *gTouchReport = nullptr;
IOBufferMemoryDescriptor *gKeysReport = nullptr;
IOBufferMemoryDescriptor *gPointerReport = nullptr;
IOBufferMemoryDescriptor *gKeyboardReport = nullptr;
IOBufferMemoryDescriptor *gVirtualKeyboardReport = nullptr;
IOBufferMemoryDescriptor *gAlsReport = nullptr;
IOBufferMemoryDescriptor *gAccelReport = nullptr;
IOBufferMemoryDescriptor *gPenReport = nullptr;
IOBufferMemoryDescriptor *gTrackpadReport = nullptr;
IOBufferMemoryDescriptor *gPogoTrackpadReport = nullptr;
uint8_t gPogoTrackpadGetReply[160];
size_t gPogoTrackpadGetReplyLength = 0u;
bool gPogoTrackpadGetReplyValid = false;
bool gPogoNativeKextLoadAttempted = false;
int gPogoNativeKextLoadResult = -1;
int gPogoMultitouchKextLoadResult = -1;
bool gPogoTrackpadPersonalityInstalled = false;

/* Field diagnostics for the native trackpad handshake.  These are plain
 * counters and bounded logs published as device properties, so a failed
 * bring-up can be diagnosed from ioreg without rebuilding or an external
 * debugger. */
uint32_t gPogoTpDiagStats[16];
uint8_t gPogoTpDiagGet[32u * 4u];
uint8_t gPogoTpDiagSet[32u * 16u];

static void pogo_tp_diag_publish(uint32_t submitCall = 0u)
{
    if (!gPogoTrackpadDevice) return;
    {
        OSData *data = OSData::withBytes(gPogoTpDiagStats, sizeof(gPogoTpDiagStats));
        if (data) {
            gPogoTrackpadDevice->setProperty("Tb710fuTpDiagStats", data);
            data->release();
        }
    }
    {
        uint32_t calls = __atomic_load_n(&gPogoTpDiagStats[8], __ATOMIC_RELAXED);
        if (calls > 32u) calls = 32u;
        if (calls != 0u) {
            OSData *data = OSData::withBytes(gPogoTpDiagGet, calls * 4u);
            if (data) {
                gPogoTrackpadDevice->setProperty("Tb710fuTpDiagGet", data);
                data->release();
            }
        }
    }
    {
        uint32_t calls = __atomic_load_n(&gPogoTpDiagStats[9], __ATOMIC_RELAXED);
        if (calls > 32u) calls = 32u;
        if (calls != 0u) {
            OSData *data = OSData::withBytes(gPogoTpDiagSet, calls * 16u);
            if (data) {
                gPogoTrackpadDevice->setProperty("Tb710fuTpDiagSet", data);
                data->release();
            }
        }
    }
    (void)submitCall;
}

static void pogo_tp_diag_note_get(uint8_t report_id, uint32_t report_type,
                                  uint32_t options, IOByteCount length)
{
    const uint32_t call = __atomic_fetch_add(&gPogoTpDiagStats[8], 1u, __ATOMIC_RELAXED);
    gPogoTpDiagStats[12] = report_id;
    gPogoTpDiagStats[14] = (uint32_t)length;
    if (call < 32u) {
        uint8_t *entry = &gPogoTpDiagGet[call * 4u];
        entry[0] = report_id;
        entry[1] = (uint8_t)report_type;
        entry[2] = (uint8_t)(options >> 8);
        entry[3] = (uint8_t)(length > 255u ? 255u : length);
    }
    pogo_tp_diag_publish();
}

static void pogo_tp_diag_note_set(uint8_t report_id, uint32_t report_type,
                                  uint32_t options, IOByteCount length,
                                  const uint8_t *sample, unsigned sample_length)
{
    const uint32_t call = __atomic_fetch_add(&gPogoTpDiagStats[9], 1u, __ATOMIC_RELAXED);
    gPogoTpDiagStats[13] = report_id;
    if (call < 32u) {
        uint8_t *entry = &gPogoTpDiagSet[call * 16u];
        unsigned i;
        entry[0] = report_id;
        entry[1] = (uint8_t)report_type;
        entry[2] = (uint8_t)(options >> 8);
        entry[3] = (uint8_t)(length > 255u ? 255u : length);
        for (i = 0u; i < 8u; ++i) entry[4u + i] = i < sample_length ? sample[i] : 0u;
        for (i = 0u; i < 4u; ++i) entry[12u + i] = 0u;
    }
    pogo_tp_diag_publish();
}

/* OPD Touch Control / Gesture / 6KRO Virtual Keyboard state */
// Only the frame worker owns gesture state, active mode and contact history.
// Feature callbacks commit complete requests under gTouchCfgLock.
IOLock *gTouchCfgLock = nullptr;
uint32_t gTouchActiveMode = opd2515_touch::kModeTouch;
uint32_t gTouchModeSeq = 1u;
volatile uint32_t gTouchCfgSeq = 1u;
uint32_t gTouchAppliedCfgSeq = 0u;
volatile uint32_t gTouchActionSeq = 0u;
volatile uint32_t gTouchSmartZoomed = 0u;
// Publish the six key codes and modifiers together for Feature getReport.
uint64_t gKbdActivePacked = 0u;
volatile uint64_t gKbdDirectRectPacked = 0ULL;
volatile uint64_t gKbdDirectRect2Packed = 0ULL;
volatile uint32_t gKbdInjectCount = 0u;
IOLock *gKbdQueueLock = nullptr;

using KbdAction = tb710fu_vk::Action;
using KbdInjectItem = tb710fu_vk::Item;
tb710fu_vk::Queue gKbdQueue = {};
bool gKbdRunning, gKbdSleeping, gKbdReset;
// Coalesce property notifications independently of the key queue. A full
// 6KRO queue must not drop a mode change or associate it with a newer seq.
uint32_t gPendingMode, gPendingModeSeq;
uint64_t gKbdRectDeadlineMs;
bool gSwapVolume;
thread_t gKbdInjectThread = nullptr;
uint64_t now_ns(void);

IOReturn kbd_enqueue_item(const KbdInjectItem &item)
{
    if (!gKbdQueueLock || !__atomic_load_n(&gKbdRunning, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    IOLockLock(gKbdQueueLock);
    IOReturn rc = kIOReturnNotReady;
    const bool notification = item.type == KbdAction::Gesture;
    const bool staleChord = item.type == tb710fu_vk::AccessibilityChord::event &&
                            (gKbdQueue.count || gKbdReset);
    if (!__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) && !gKbdSleeping &&
        !staleChord && (notification || gVirtualKeyboardReport)) {
        rc = gKbdQueue.push(item) ? kIOReturnSuccess : kIOReturnNoSpace;
        if (rc == kIOReturnSuccess) IOLockWakeup(gKbdQueueLock, &gKbdQueue, true);
    }
    IOLockUnlock(gKbdQueueLock);
    return rc;
}

void kbd_clear_rects_locked()
{
    gKbdRectDeadlineMs = 0;
    __atomic_store_n(&gKbdDirectRectPacked, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&gKbdDirectRect2Packed, 0ULL, __ATOMIC_RELEASE);
}

IOReturn kbd_update_rect(uint64_t packed, bool secondary)
{
    if (!gKbdQueueLock || !__atomic_load_n(&gKbdRunning, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    IOLockLock(gKbdQueueLock);
    const bool ready = !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) && !gKbdSleeping && gVirtualKeyboardReport;
    if (ready) {
        const bool previous = gKbdRectDeadlineMs != 0;
        if (!secondary && !packed) kbd_clear_rects_locked();
        else {
            __atomic_store_n(secondary ? &gKbdDirectRect2Packed : &gKbdDirectRectPacked, packed, __ATOMIC_RELEASE);
            const bool active = __atomic_load_n(&gKbdDirectRectPacked, __ATOMIC_ACQUIRE) ||
                                __atomic_load_n(&gKbdDirectRect2Packed, __ATOMIC_ACQUIRE);
            gKbdRectDeadlineMs = active ? now_ns() / 1000000ull + tb710fu_vk::rectTimeoutMs : 0;
        }
        if (!previous && gKbdRectDeadlineMs) IOLockWakeup(gKbdQueueLock, &gKbdQueue, true);
    }
    IOLockUnlock(gKbdQueueLock);
    return ready ? kIOReturnSuccess : kIOReturnNotReady;
}

void kbd_set_sleeping(bool sleeping)
{
    if (!gKbdQueueLock) return;
    IOLockLock(gKbdQueueLock);
    gKbdSleeping = sleeping;
    if (sleeping) {
        gKbdQueue.count = 0;
        gKbdReset = true;
        kbd_clear_rects_locked();
    }
    IOLockWakeup(gKbdQueueLock, &gKbdQueue, true);
    IOLockUnlock(gKbdQueueLock);
}

void kbd_enqueue_tap(uint8_t mods, uint16_t usage)
{
    KbdInjectItem it = {};
    it.type = KbdAction::Tap;
    it.mods = mods;
    it.usage = usage;
    kbd_enqueue_item(it);
}

IOReturn kbd_enqueue_event(KbdAction type, uint8_t mods, uint16_t usage)
{
    KbdInjectItem it = {};
    it.type = type;
    it.mods = mods;
    it.usage = usage;
    return kbd_enqueue_item(it);
}

IOReturn kbd_enqueue_6kro(uint8_t mods, const uint8_t keys[6])
{
    KbdInjectItem it = {};
    it.type = KbdAction::SetKeys;
    it.mods = mods;
    if (keys) memcpy(it.keys, keys, 6u);
    return kbd_enqueue_item(it);
}
uint8_t gLastTouch[TB710FU_HID_TOUCH_BYTES];
uint8_t gLastKeys[TB710FU_HID_KEY_BYTES];
uint8_t gLastPointer[TB710FU_HID_POINTER_BYTES];
tb710fu_pen_delivery gPenDelivery = {};
tb710fu_pen_motion gPenMotion = {};

volatile int32_t gPenEnabled = 1;
volatile uint32_t gPenDirty = 0u;
volatile int32_t gPenLastCmdRc = -1;
uint64_t gPenPairUntilNs;
uint64_t gPenPairActiveUntilNs; // touch worker only
uint64_t gPenTipPeer, gPenTipUntilNs;

// Only the touch worker may populate a hint. The public status exposes
// only a validity flag. A new request never inherits a peer.
static inline void pen_tip_for_search(const uint8_t *page, size_t n, uint64_t request)
{
    uint64_t peer = 0;
    if (page && n >= 7 && page[0] == 0xf0u && request) {
        for (unsigned i = 0; i < 6; ++i) peer |= uint64_t(page[1+i]) << (8u*i);
        if (peer == 0xffffffffffffull) peer = 0;
    }
    __atomic_store_n(&gPenTipUntilNs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenTipPeer, peer, __ATOMIC_RELEASE);
    if (peer) __atomic_store_n(&gPenTipUntilNs, request, __ATOMIC_RELEASE);
}
uint64_t gPenProUntilNs;
// Independent of BLE identity. Explicit, volatile Tab Pen Pro selection
// for a native SPI pen. Never infer pairing from an ACK or pressure.
int gPenInk;
int gPenQuiet = 1;
int gPenProManual;
int gPenProSent; // touch worker only, avoid retrying a failed sequence each poll
int gPenProAck = -1;
tb710fu_nvt_pen_cmd gPenCommand = {};
volatile uint32_t gPenCmdPending = 0u;
// One reader snapshot: signed result (high word), attempts, opcode,
// and pending flag. Keep support-setting retries independent of discovery.
uint64_t gPenCommandStatus = (uint64_t(UINT32_MAX) << 32) | 0xffu;
volatile uint32_t gPenHidReady = 0u;
volatile uint32_t gPenLive = 0u; // low byte HID flags, next byte valid NT36532 battery reading
volatile uint32_t gPenFrames = 0u;
volatile uint32_t gPenSamples = 0u;
volatile uint32_t gPenTipDown = 0u, gPenTipUp = 0u, gPenLightDown = 0u;
// Only the SPI poller owns the edge tracker. Readers see aggregate counts.
uint64_t gPenPositiveNs = 0;
volatile uint32_t gPenRaw[TB710FU_NVT_PEN_BINS] = {};
volatile uint32_t gPenFirst[TB710FU_NVT_PEN_BINS] = {};
volatile uint32_t gPenSwitchOnly = 0u, gPenSwitchHeld = 0u;
volatile uint32_t gPenMetadata = 0u;
volatile int32_t gPenModeEvent = -1;
volatile uint32_t gPenModeFrames = 0u;
volatile uint32_t gPenInvalid = 0u;
volatile uint32_t gPenHidErrors = 0u;
volatile uint32_t gPenTailReleases = 0u;
volatile uint64_t gPenLastSampleNs = 0u;
// Peaks are counted only for strokes delivered through the native HID.
uint16_t gPenPeak;
uint32_t gPenNativePeaks[TB710FU_NVT_PEN_BINS] = {};
// Single touch worker writes, sysctl reads. No coordinates or stroke history.
struct PenRange {
    uint32_t peak;
    void record(uint16_t value) {
        if (value > 8191u) return;
        if (value > __atomic_load_n(&peak, __ATOMIC_RELAXED))
            __atomic_store_n(&peak, uint32_t(value), __ATOMIC_RELAXED);
    }
};
PenRange gPenSpiRange{}, gPenHidRange{};
uint32_t gPenApproaches = 0u;
volatile int32_t gPogoEnabled = 1;
struct tb710fu_pogo_state gPogoState;
struct tb710fu_pogo_led_state gPogoLed;
IOLock *gPogoLedLock = nullptr;
volatile uint32_t gPogoLedResyncPending = 0u;
uint64_t now_ns(void);
/* macOS routes physical Caps Lock to input-source switching and echoes an LED
 * Output report with Caps=0 (or no report). Keep the locally mirrored Caps bit
 * for this window; host LED updates outside it stay authoritative. */
uint64_t gPogoLedLocalToggleNs = 0u;
#define TB710FU_POGO_LED_LOCAL_WINDOW_NS 1000000000ull
// The attached UART worker polls every millisecond. Keep the common
// no-change check lock-free. All writers publish while holding the lock.
static uint32_t gPogoLedWantSend = 0u;

static inline void pogo_led_publish_want_locked(void)
{
    __atomic_store_n(&gPogoLedWantSend,
                     tb710fu_pogo_led_wants_send(&gPogoLed) ? 1u : 0u,
                     __ATOMIC_RELEASE);
}

static IOLock *pogo_led_lock(void)
{
    IOLock *lock = __atomic_load_n(&gPogoLedLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gPogoLedLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

static void pogo_led_note_host(uint8_t led)
{
    IOLock *lock = pogo_led_lock();
    if (!lock) return;
    IOLockLock(lock);
    const uint64_t now = now_ns();
    const uint64_t toggled = gPogoLedLocalToggleNs;
    const bool suppressCaps = toggled != 0u && now >= toggled &&
                              (now - toggled) < TB710FU_POGO_LED_LOCAL_WINDOW_NS;
    if (suppressCaps) {
        tb710fu_pogo_led_note_host_caps_suppressed(&gPogoLed);
    } else {
        tb710fu_pogo_led_note_host_caps(&gPogoLed,
                                        (led & TB710FU_HID_KEYBOARD_LED_CAPS) != 0u);
    }
    pogo_led_publish_want_locked();
    IOLockUnlock(lock);
}

static void pogo_led_note_local_toggle(void)
{
    IOLock *lock = pogo_led_lock();
    if (!lock) return;
    IOLockLock(lock);
    gPogoLedLocalToggleNs = now_ns();
    tb710fu_pogo_led_note_local_toggle(&gPogoLed);
    pogo_led_publish_want_locked();
    IOLockUnlock(lock);
}

static void pogo_led_note_link_lost(void)
{
    IOLock *lock = pogo_led_lock();
    if (!lock) return;
    IOLockLock(lock);
    tb710fu_pogo_led_note_link_lost(&gPogoLed);
    pogo_led_publish_want_locked();
    IOLockUnlock(lock);
}

static void pogo_led_note_link_refresh(void)
{
    IOLock *lock = pogo_led_lock();
    if (!lock) return;
    IOLockLock(lock);
    tb710fu_pogo_led_note_link_refresh(&gPogoLed);
    pogo_led_publish_want_locked();
    IOLockUnlock(lock);
}

static int pogo_led_wants_send(uint8_t *desired_caps)
{
    if (!__atomic_load_n(&gPogoLedWantSend, __ATOMIC_ACQUIRE)) return 0;
    IOLock *lock = pogo_led_lock();
    int want = 0;
    if (!lock) return 0;
    IOLockLock(lock);
    want = tb710fu_pogo_led_wants_send(&gPogoLed);
    if (desired_caps) *desired_caps = gPogoLed.desired_caps;
    IOLockUnlock(lock);
    return want;
}

static void pogo_led_note_send(uint8_t sent_caps, int ok)
{
    IOLock *lock = pogo_led_lock();
    if (!lock) return;
    IOLockLock(lock);
    tb710fu_pogo_led_note_send(&gPogoLed, sent_caps, ok);
    pogo_led_publish_want_locked();
    IOLockUnlock(lock);
}
uint32_t gPogoPadEpoch;
Tb710fuTouchResume gTouchResume;
uint32_t gTouchCancelResume;
IOLock *gTouchFwLock = nullptr;
uint32_t gTouchRawContacts;
struct {
    uint32_t stops, info, prefix, loads, ok, cause, reset, page, ms, stage, attempt;
    int rc;
} gTouchWake;

/* Diagnostic counters for COM5 `input` command */
volatile uint32_t gTouchFrames = 0u;
volatile uint32_t gTouchErrors = 0u;
volatile uint32_t gTouchContacts = 0u;
volatile uint32_t gTouchActiveReports = 0u;
volatile uint32_t gTouchReportFailures = 0u;
// Read-only summaries. Only the touch worker writes these fields.
uint32_t gDirectPeak, gKeyPeak, gCancelled, gTrackpadFailures, gTrackpadReleases;
uint32_t gTouchHotSwitches, gTouchSwitchUs;
uint64_t gPublishedMode = (1ull << 32) | opd2515_touch::kModeTouch;
volatile uint32_t gTouchLastX = 0u;
volatile uint32_t gTouchLastY = 0u;
volatile uint32_t gPointerReports = 0u;
volatile uint32_t gKeyPowerPresses = 0u;
volatile uint32_t gKeyVolUpPresses = 0u;
volatile uint32_t gKeyVolDownPresses = 0u;
volatile uint32_t gKeyWakes = 0u;
volatile uint32_t gKeySleeps = 0u;
volatile int32_t  gCoverClosed = -1;
volatile uint32_t gCoverCloses = 0u;
volatile uint32_t gCoverOpens = 0u;
volatile int32_t  gTorchMa = 0;
volatile uint64_t gTorchDeadlineNs = 0u;
bool gTorchBoardRestored;
volatile int32_t  gDtwEnabled = 0;
volatile int32_t  gNoSleepEnabled = 0;
volatile uint32_t gDtwWakes = 0u;
volatile uint32_t gTouchReady = 0u;
volatile uint32_t gKeysReady = 0u;
volatile uint32_t gTouchSpiMode = 0u;
volatile uint32_t gTouchFwVer = 0u;
uint8_t *gTouchFw = nullptr;
size_t gTouchFwBytes = 0u;
int gTouchFwAddonRc = -1;

uint64_t now_ns(void)
{
    static uint32_t tbNumer = 0u;
    static uint32_t tbDenom = 0u;
    if (tbNumer == 0u || tbDenom == 0u) {
        mach_timebase_info_data_t info = {};
        clock_timebase_info(&info);
        tbNumer = info.numer ? info.numer : 1u;
        tbDenom = info.denom ? info.denom : 1u;
    }
    const uint64_t ticks = mach_absolute_time();
    return (ticks / tbDenom) * tbNumer + ((ticks % tbDenom) * tbNumer) / tbDenom;
}

void compute_display_container_uuid(char out[37])
{
    /* Exact FNV-1a v5 UUID used by NativeLegacyDisplay::containerID() so
     * WindowServer binds our touch digitizer to the 3200x2000 display. */
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    static const char label[] = "builtin-display-container";
    uint64_t h = 0xcbf29ce484222325ull;
    uint8_t u[16];
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned half = 0; half < 2u; ++half) {
        for (const char *c = label; *c; ++c) {
            h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
        }
        h = (h ^ half) * 0x100000001b3ull;
        for (unsigned i = 0; i < 8u; ++i) {
            u[half * 8u + i] = (uint8_t)(h >> (8u * i));
        }
    }
    u[6] = (uint8_t)((u[6] & 0x0fu) | 0x50u);
    u[8] = (uint8_t)((u[8] & 0x3fu) | 0x80u);
    snprintf(out, 37,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

/* ---- GENI callbacks ---- */

uint32_t geni_read(void *, uint32_t offset)
{
    return rd32(gSe, offset);
}

void geni_write(void *, uint32_t offset, uint32_t value)
{
    wr32(gSe, offset, value);
}

uint32_t geni_read_wrapper(void *, uint32_t offset)
{
    return rd32(gWrap, offset);
}

void geni_delay_us(void *, unsigned microseconds)
{
    IODelay(microseconds);
}

/* ---- SPMI callbacks: `window` is the Region the probe registered ---- */

uint32_t spmi_read(void *, void *window, uint32_t offset)
{
    return rd32(*(const Region *)window, offset);
}

void spmi_write(void *, void *window, uint32_t offset, uint32_t value)
{
    wr32(*(const Region *)window, offset, value);
}

void spmi_barrier(void *)
{
    tb710fu_mmio_fence();
}

/* ---- NT36532 bus callback: GENI SPI FIFO or TLMM GPIO bit-bang SPI Mode 0 ---- */

inline void gpio_spi_pin(unsigned pinIdx, bool high)
{
    wr32(gSpiPins, pinIdx * TB710FU_TLMM_GPIO_STRIDE + 4u, high ? 2u : 0u);
}

inline void gpio_spi_half_period(void)
{
    uint64_t start = 0, now = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
    } while ((now - start) < 6ull);
}

Region gTouchIrqPin{};
volatile uint32_t gTouchIrqAttached = 0u;
volatile uint32_t gTouchIrqCount = 0u;
volatile uint32_t gTouchIrqWakeGen = 0u;
volatile uint32_t gTouchIrqSpurious = 0u;
uint32_t gTouchIrqEvent = 0u;

void touch_tlmm_isr(void *)
{
    if (!gTouchIrqPin.va) return;
    const uint32_t st = rd32(gTouchIrqPin, 0x0Cu);
    if (st & 1u) {
        wr32(gTouchIrqPin, 0x0Cu, 0u);
        __atomic_store_n(&gTouchIrqSpurious, 0u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gTouchIrqCount, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gTouchIrqWakeGen, 1u, __ATOMIC_RELEASE);
        thread_wakeup(event_t(&gTouchIrqEvent));
    } else {
        const uint32_t sp = __atomic_add_fetch(&gTouchIrqSpurious, 1u, __ATOMIC_RELAXED);
        if (sp >= 32u && armcpu_spi_mask) {
            (void)armcpu_spi_mask(TB710FU_TLMM_SUMMARY_GIC_SPI + 32u, true);
            __atomic_store_n(&gTouchIrqAttached, 2u, __ATOMIC_RELEASE);
        }
    }
}

// A dark panel must not poll faster just because the touch IRQ is noisy.
// Watch only display/configuration edges. Capture before processing the
// frame, then recheck after enqueue to cover a relight during pen teardown.
uint32_t gDarkTouchEvent = 0;

static bool touch_dark_gesture_valid(uint32_t ticket)
{
    return __atomic_load_n(&gDtwEnabled, __ATOMIC_ACQUIRE) &&
           tb710fu_cover_is_closed() != 1 && tb710fu_backlight_is_off() &&
           __atomic_load_n(&gDarkTouchEvent, __ATOMIC_ACQUIRE) == ticket;
}

void touch_wait_dark(unsigned timeoutMs, uint32_t ticket)
{
    if (assert_wait_timeout(event_t(&gDarkTouchEvent), THREAD_UNINT, timeoutMs,
                            NSEC_PER_MSEC) != THREAD_WAITING) return;
    if (__atomic_load_n(&gDarkTouchEvent, __ATOMIC_ACQUIRE) != ticket || !tb710fu_backlight_is_off())
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        (void)thread_block(THREAD_CONTINUE_NULL);
}

void touch_wait_next_frame(unsigned timeoutMs, uint32_t seenGen)
{
    if (__atomic_load_n(&gTouchIrqAttached, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&gTouchIrqCount, __ATOMIC_ACQUIRE) == 0u) {
        IOSleep(timeoutMs);
        return;
    }
    if (__atomic_load_n(&gTouchIrqWakeGen, __ATOMIC_ACQUIRE) != seenGen) return;
    if (assert_wait_timeout(event_t(&gTouchIrqEvent), THREAD_UNINT, timeoutMs, NSEC_PER_MSEC) == THREAD_WAITING) {
        if (__atomic_load_n(&gTouchIrqWakeGen, __ATOMIC_ACQUIRE) != seenGen) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            (void)thread_block(THREAD_CONTINUE_NULL);
        }
    }
}

void touch_setup_pins_geni(void)
{
    if (!gSpiPins.va) return;
    /* sm8650.dtsi qup_spi4_data_clk + qup_spi4_cs: func=1 (qup1_se4), 6 mA (2<<6), bias-disable */
    const uint32_t cfg = (TB710FU_FUNC_QUP1_SE4 << TB710FU_TLMM_MUX_SHIFT) | (2u << 6);
    for (unsigned i = 0; i < 4u; ++i) {
        wr32(gSpiPins, i * TB710FU_TLMM_GPIO_STRIDE, cfg);
    }
    TB710FU_LOG("touch: muxed pins 48..51 -> qup1_se4 (%04x/%04x/%04x/%04x)\n",
                rd32(gSpiPins, 0u), rd32(gSpiPins, 0x1000u),
                rd32(gSpiPins, 0x2000u), rd32(gSpiPins, 0x3000u));
}

void touch_setup_pins_gpio(void)
{
    if (!gSpiPins.va) return;
    /* GPIO mode 0 bit-bang: MISO(0)=input 6mA, MOSI(1)/CLK(2)/CS(3)=output 6mA, CS idle HIGH */
    wr32(gSpiPins, 0u * TB710FU_TLMM_GPIO_STRIDE, (2u << 6));
    gpio_spi_pin(3u, true);
    gpio_spi_pin(2u, false);
    gpio_spi_pin(1u, false);
    const uint32_t outCfg = (2u << 6) | (1u << 9);
    wr32(gSpiPins, 3u * TB710FU_TLMM_GPIO_STRIDE, outCfg);
    wr32(gSpiPins, 2u * TB710FU_TLMM_GPIO_STRIDE, outCfg);
    wr32(gSpiPins, 1u * TB710FU_TLMM_GPIO_STRIDE, outCfg);
    gUseGpioSpi = true;
    TB710FU_LOG("touch: switched pins 48..51 -> GPIO bit-bang SPI mode 0\n");
}

int gpio_spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!gSpiPins.va || !tx || len == 0u) return -1;
    gpio_spi_pin(3u, false);
    IODelay(1);
    for (size_t n = 0; n < len; ++n) {
        uint8_t inByte = 0u;
        const uint8_t outByte = tx[n];
        for (unsigned bit = 0; bit < 8u; ++bit) {
            gpio_spi_pin(1u, (outByte & (0x80u >> bit)) != 0u);
            gpio_spi_half_period();
            gpio_spi_pin(2u, true);
            gpio_spi_half_period();
            if (rx) {
                inByte = (uint8_t)((inByte << 1) | (rd32(gSpiPins, 4u) & 1u));
            }
            gpio_spi_pin(2u, false);
        }
        if (rx) rx[n] = inByte;
    }
    IODelay(1);
    gpio_spi_pin(3u, true);
    IODelay(1);
    return 0;
}

int nvt_bus_xfer(void *, const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (gUseGpioSpi) {
        return gpio_spi_xfer(tx, rx, len);
    }
    return tb710fu_geni_transfer(&gGeni, tx, rx, len, 0) == TB710FU_GENI_OK ? 0 : -1;
}

/* ---- HID adoption ---- */

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1; /* "_ZTV15OSMetaClassBase" */

bool is_kernel_pointer(const void *pointer)
{
    const uintptr_t value = (uintptr_t)pointer;

    /* Kernel text and data are canonical addresses above 0xfffff00000000000;
     * an authentication failure leaves a poisoned pointer outside that range. */
    return value >= (uintptr_t)0xfffff00000000000ULL && value != (uintptr_t)~0ULL;
}

/* IOHIDDevice vtable slots verified against tb710fu_hid_slot_diversity[] via
 * clang ptrauth_string_discriminator: 278=_ZNK11IOHIDDevice17newVendorIDNumberEv
 * (0x4897), 279=_ZNK11IOHIDDevice18newProductIDNumberEv (0x01c8),
 * 286=_ZN11IOHIDDevice9getReportEP18IOMemoryDescriptor15IOHIDReportTypej (0x9296),
 * 287=_ZN11IOHIDDevice9setReportEP18IOMemoryDescriptor15IOHIDReportTypej (0xad83). */
constexpr unsigned kHidSlotNewVendorId  = 278u;
constexpr unsigned kHidSlotNewProductId = 279u;
constexpr unsigned kHidSlotGetReport    = 286u;
constexpr unsigned kHidSlotSetReport    = 287u;
/* Additional IOHIDDevice identity getters used by the native trackpad.  Their
 * slots were resolved from the same vtable table by hashing these mangled
 * names (see scripts/build-tb710fu-input.py NAMED_SLOTS). */
constexpr unsigned kHidSlotNewTransportString    = 275u;
constexpr unsigned kHidSlotNewManufacturerString = 276u;
constexpr unsigned kHidSlotNewProductString      = 277u;
constexpr unsigned kHidSlotNewVersionNumber      = 280u;
constexpr unsigned kHidSlotNewSerialNumberString = 295u;
constexpr unsigned kHidSlotNewLocationIDNumber   = 296u;

uint32_t gAlsLastMlux = 50000u;
uint32_t gAlsReportIntervalMs = 200u;

IOReturn hid_new_report_descriptor(const void *self, IOMemoryDescriptor **out);
const OSMetaClass *hid_get_meta_class(const void *self);
OSNumber *hid_new_vendor_id_number(const void *self);
OSNumber *hid_new_product_id_number(const void *self);
OSString *hid_new_transport_string(const void *self);
OSString *hid_new_manufacturer_string(const void *self);
OSString *hid_new_product_string(const void *self);
OSString *hid_new_serial_number_string(const void *self);
OSNumber *hid_new_version_number(const void *self);
OSNumber *hid_new_location_id_number(const void *self);
IOReturn hid_get_report(const void *self, IOMemoryDescriptor *report, uint32_t reportType, uint32_t options);
IOReturn hid_set_report(const void *self, IOMemoryDescriptor *report, uint32_t reportType, uint32_t options);

/* The desktop bridge filters its own typing endpoint by this product
 * string before counting external keyboards. A Virtual transport alone
 * only affects the separate lock-screen check. Keep our own VID/PID. */
constexpr char kVirtualKeyboardProduct[] = "OPD2515 Virtual Keyboard";
constexpr char kVirtualKeyboardTransport[] = "Virtual";

OSString *virtual_keyboard_product(const void *)
{
    return OSString::withCString(kVirtualKeyboardProduct);
}

OSString *virtual_keyboard_transport(const void *)
{
    return OSString::withCString(kVirtualKeyboardTransport);
}

/* Defined further down with the rest of the family plumbing; the runtime
 * metaclass needs both before then. */
const OSMetaClass *find_meta_class(const char *name);
bool ensure_hid_family(void);

void install_hid_override(uint64_t *table, unsigned slot, void *function)
{
    void *raw = ptrauth_strip(function, ptrauth_key_function_pointer);
    table[slot] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
        raw, ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(&table[slot], tb710fu_hid_slot_diversity[slot]));
}

bool adopt_vtable(::IOService *device, uint64_t *table, HidDeviceKind kind)
{
    /* The live object's vptr is signed with the C++ vtable key; strip it before
     * treating the result as a table of function pointers. */
    void *live = ptrauth_strip(*(void **)(void *)device, ptrauth_key_cxx_vtable_pointer);
    unsigned index;

    if (!live || !is_kernel_pointer(live)) {
        TB710FU_LOG("hid: live vtable pointer unusable\n");
        return false;
    }
    for (index = 0u; index < TB710FU_HID_VTABLE_SLOTS; ++index) {
        const uint64_t entry = ((const uint64_t *)live)[index];
        const void *raw = ptrauth_strip((const void *)(uintptr_t)entry,
                                        ptrauth_key_function_pointer);

        if (!entry || !is_kernel_pointer(raw)) {
            TB710FU_LOG("hid: slot %u does not strip to kernel text\n", index);
            return false;
        }
        table[index] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
            (void *)raw, ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&table[index],
                                        tb710fu_hid_slot_diversity[index]));
    }
    /* Expose the runtime metaclass and replace the family's pure virtual
     * newReportDescriptor with the implementation for this probe. */
    install_hid_override(table, TB710FU_HID_SLOT_GET_META_CLASS, (void *)&hid_get_meta_class);
    install_hid_override(table, TB710FU_HID_SLOT_NEW_REPORT_DESC, (void *)&hid_new_report_descriptor);
    install_hid_override(table, kHidSlotNewVendorId, (void *)&hid_new_vendor_id_number);
    install_hid_override(table, kHidSlotNewProductId, (void *)&hid_new_product_id_number);
    if (kind == kHidPogoTrackpad) {
        /* The family publishes these values to both the device and its
         * IOHIDInterface nubs.  The native trackpad personality matches the
         * interface on Transport=FIFO, so returning the identity through the
         * real getters is required in addition to the device properties. */
        install_hid_override(table, kHidSlotNewTransportString, (void *)&hid_new_transport_string);
        install_hid_override(table, kHidSlotNewManufacturerString, (void *)&hid_new_manufacturer_string);
        install_hid_override(table, kHidSlotNewProductString, (void *)&hid_new_product_string);
        install_hid_override(table, kHidSlotNewVersionNumber, (void *)&hid_new_version_number);
        install_hid_override(table, kHidSlotNewSerialNumberString, (void *)&hid_new_serial_number_string);
        install_hid_override(table, kHidSlotNewLocationIDNumber, (void *)&hid_new_location_id_number);
    } else if (kind == kHidVirtualKeyboard) {
        /* Publish the same identity to the IOHIDInterface nubs. */
        install_hid_override(table, kHidSlotNewProductString, (void *)&virtual_keyboard_product);
        install_hid_override(table, kHidSlotNewTransportString, (void *)&virtual_keyboard_transport);
    }
    if (kind == kHidAls || kind == kHidPogoTrackpad ||
        kind == kHidTrackpad || kind == kHidTouchCtrl) {
        install_hid_override(table, kHidSlotGetReport, (void *)&hid_get_report);
        install_hid_override(table, kHidSlotSetReport, (void *)&hid_set_report);
    } else if (kind == kHidKeyboard) {
        /* Only the LED output report is host-to-device; leave the family's
         * getReport alone so input report reads keep their original path. */
        install_hid_override(table, kHidSlotSetReport, (void *)&hid_set_report);
    }
    {
        void *vptr = ptrauth_sign_unauthenticated(
            (void *)table, ptrauth_key_cxx_vtable_pointer,
            ptrauth_blend_discriminator((void *)device, kMetaClassBaseDiversity));

        *(void **)(void *)device = vptr;
    }
    if (kind == kHidTouch) {
        gTouchVtableReady = true;
    } else if (kind == kHidPointer) {
        gPointerVtableReady = true;
    } else if (kind == kHidVirtualKeyboard) {
        // The worker is started only after the report buffer is allocated.
        return true;
    } else if (kind == kHidKeyboard) {
        gKeyboardVtableReady = true;
    } else if (kind == kHidAls) {
        gAlsVtableReady = true;
    } else if (kind == kHidAccel) {
        gAccelVtableReady = true;
    } else if (kind == kHidPen) {
        gPenVtableReady = true;
    } else if (kind == kHidTrackpad) {
        gTrackpadVtableReady = true;
    } else if (kind == kHidTouchCtrl) {
        gTouchCtrlVtableReady = true;
    } else if (kind == kHidPogoTrackpad) {
        gPogoTrackpadVtableReady = true;
    } else {
        gKeysVtableReady = true;
    }
    return true;
}

typedef IOReturn (*HidReportFunction)(::IOService *, IOMemoryDescriptor *, uint32_t, uint32_t);

IOReturn submit_report(::IOService *device, uint64_t *table, IOBufferMemoryDescriptor *report,
                       const uint8_t *bytes, unsigned length)
{
    const unsigned slot = TB710FU_HID_SLOT_HANDLE_REPORT;
    void *function;

    if (!device || !table || !report || !bytes || length == 0u) return kIOReturnBadArgument;
    report->setLength(length);
    if (report->writeBytes(0, bytes, length) != length) return kIOReturnNoSpace;
    function = ptrauth_auth_and_resign(
        (void *)(uintptr_t)table[slot], ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(&table[slot], tb710fu_hid_slot_diversity[slot]),
        ptrauth_key_function_pointer, 0);
    if (!function) return kIOReturnNotPermitted;
    return ((HidReportFunction)function)(device, report, 0u /* kIOHIDReportTypeInput */, 0u);
}

const uint8_t kRelTrackpadDescriptor[] = {
    OPD2515_REL_TRACKPAD_DESC
};

const uint8_t kVendorCtrlDescriptor[] = {
    OPD2515_VENDOR_CTRL_WITH_KBD_DESC
};

/* USB HID Sensor Page (0x20) Ambient Light (0x41):
 * - Input (4 bytes): 32-bit unsigned Illuminance (0x04D1), Unit Exponent -3 (mlux -> lux).
 * - Feature (5 bytes): Connection Type PC Integrated (0x0830 = 1 -> Built-In) +
 *   Report Interval (0x030E, 32-bit ms) so AppleHIDALS.plugin marks Built-In=1
 *   and CoreBrightness CBAutoBrightnessModuleSKL enables native auto-brightness. */
const uint8_t kAlsReportDescriptor[] = {
    0x05u, 0x20u,                   /* Usage Page (Sensor) */
    0x09u, 0x41u,                   /* Usage (Light: Ambient Light) */
    0xA1u, 0x01u,                   /* Collection (Application) */
    0x0Au, 0xD1u, 0x04u,            /*   Usage (Data Field: Light Illuminance) */
    0x15u, 0x00u,                   /*   Logical Minimum (0) */
    0x27u, 0x00u, 0xE1u, 0xF5u, 0x05u, /* Logical Maximum (100000000 mlux) */
    0x55u, 0x0Du,                   /*   Unit Exponent (-3) */
    0x75u, 0x20u,                   /*   Report Size (32) */
    0x95u, 0x01u,                   /*   Report Count (1) */
    0x81u, 0x02u,                   /*   Input (Data, Var, Abs) */
    0x0Au, 0x30u, 0x08u,            /*   Usage (Connection Type: PC Integrated) */
    0x15u, 0x00u,                   /*   Logical Minimum (0) */
    0x25u, 0x01u,                   /*   Logical Maximum (1) */
    0x55u, 0x00u,                   /*   Unit Exponent (0) */
    0x75u, 0x08u,                   /*   Report Size (8) */
    0x95u, 0x01u,                   /*   Report Count (1) */
    0xB1u, 0x02u,                   /*   Feature (Data, Var, Abs) */
    0x0Au, 0x0Eu, 0x03u,            /*   Usage (Property: Report Interval) */
    0x15u, 0x00u,                   /*   Logical Minimum (0) */
    0x27u, 0xFFu, 0xFFu, 0x00u, 0x00u, /* Logical Maximum (65535 ms) */
    0x75u, 0x20u,                   /*   Report Size (32) */
    0x95u, 0x01u,                   /*   Report Count (1) */
    0xB1u, 0x02u,                   /*   Feature (Data, Var, Abs) */
    0xC0u                           /* End Collection */
};

/* USB HID Sensor Page (0x20) 3D Accelerometer (0x73): 3x 16-bit signed axes
 * (0x0453 X, 0x0454 Y, 0x0455 Z) with Unit Exponent -3 (milli-G). */
const uint8_t kAccelReportDescriptor[] = {
    0x05u, 0x20u,                   /* Usage Page (Sensor) */
    0x09u, 0x73u,                   /* Usage (Motion: Accelerometer 3D) */
    0xA1u, 0x01u,                   /* Collection (Application) */
    0x0Au, 0x53u, 0x04u,            /*   Usage (Acceleration Axis X) */
    0x0Au, 0x54u, 0x04u,            /*   Usage (Acceleration Axis Y) */
    0x0Au, 0x55u, 0x04u,            /*   Usage (Acceleration Axis Z) */
    0x16u, 0x00u, 0x80u,            /*   Logical Minimum (-32768) */
    0x26u, 0xFFu, 0x7Fu,            /*   Logical Maximum (32767) */
    0x55u, 0x0Du,                   /*   Unit Exponent (-3, milli-G) */
    0x75u, 0x10u,                   /*   Report Size (16) */
    0x95u, 0x03u,                   /*   Report Count (3) */
    0x81u, 0x02u,                   /*   Input (Data, Var, Abs) */
    0xC0u                           /* End Collection */
};

/* The family calls this through the adopted table; `self` is the IOHIDDevice
 * instance, which is how the descriptors are told apart. */
IOReturn hid_new_report_descriptor(const void *self, IOMemoryDescriptor **out)
{
    const uint8_t *descriptor;
    unsigned length;

    if (!out) return kIOReturnBadArgument;
    if ((const void *)self == (const void *)gTouchDevice) {
        descriptor = tb710fu_hid_touch_descriptor;
        length = tb710fu_hid_touch_descriptor_bytes;
    } else if ((const void *)self == (const void *)gPointerDevice) {
        descriptor = tb710fu_hid_pointer_descriptor;
        length = tb710fu_hid_pointer_descriptor_bytes;
    } else if ((const void *)self == (const void *)gKeysDevice) {
        descriptor = tb710fu_hid_keys_descriptor;
        length = tb710fu_hid_keys_descriptor_bytes;
    } else if ((const void *)self == (const void *)gKeyboardDevice) {
        descriptor = tb710fu_hid_keyboard_descriptor;
        length = tb710fu_hid_keyboard_descriptor_bytes;
    } else if ((const void *)self == (const void *)gVirtualKeyboardDevice) {
        descriptor = tb710fu_vk::descriptor;
        length = sizeof(tb710fu_vk::descriptor);
    } else if ((const void *)self == (const void *)gAlsDevice) {
        descriptor = kAlsReportDescriptor;
        length = (unsigned)sizeof(kAlsReportDescriptor);
    } else if ((const void *)self == (const void *)gAccelDevice) {
        descriptor = kAccelReportDescriptor;
        length = (unsigned)sizeof(kAccelReportDescriptor);
    } else if ((const void *)self == (const void *)gPenDevice) {
        descriptor = tb710fu_hid_pen_descriptor;
        length = tb710fu_hid_pen_descriptor_bytes;
    } else if ((const void *)self == (const void *)gTrackpadDevice) {
        descriptor = kRelTrackpadDescriptor;
        length = (unsigned)sizeof(kRelTrackpadDescriptor);
    } else if ((const void *)self == (const void *)gTouchCtrlDevice) {
        descriptor = kVendorCtrlDescriptor;
        length = (unsigned)sizeof(kVendorCtrlDescriptor);
    } else if ((const void *)self == (const void *)gPogoTrackpadDevice) {
        descriptor = tb710fu_pogo_tp_descriptor;
        length = (unsigned)tb710fu_pogo_tp_descriptor_bytes;
    } else {
        return kIOReturnNotAttached;
    }
    *out = IOBufferMemoryDescriptor::withBytes(descriptor, length, kIODirectionNone);
    return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

OSNumber *hid_new_vendor_id_number(const void *self)
{
    uint32_t vid = 0x17EFu;
    if ((const void *)self == (const void *)gAlsDevice) {
        vid = 0x05ACu;
    } else if ((const void *)self == (const void *)gTrackpadDevice ||
               (const void *)self == (const void *)gTouchCtrlDevice) {
        vid = 0x27C6u;
    } else if ((const void *)self == (const void *)gPogoTrackpadDevice) {
        vid = 0x0u;
    }
    return OSNumber::withNumber(vid, 32);
}

OSString *hid_new_transport_string(const void *)
{
    return OSString::withCString("FIFO");
}

OSString *hid_new_manufacturer_string(const void *)
{
    return OSString::withCString("Apple Inc.");
}

OSString *hid_new_product_string(const void *)
{
    return OSString::withCString("Apple Internal Keyboard / Trackpad");
}

OSString *hid_new_serial_number_string(const void *)
{
    return OSString::withCString("TB710FU Built-in Trackpad");
}

OSNumber *hid_new_version_number(const void *)
{
    return OSNumber::withNumber(0x0804u, 32);
}

OSNumber *hid_new_location_id_number(const void *)
{
    return OSNumber::withNumber(0x14400000u, 32);
}


IOReturn hid_get_report(const void *self, IOMemoryDescriptor *report, uint32_t reportType, uint32_t options)
{
    if (!report) return kIOReturnBadArgument;
    if ((const void *)self == (const void *)gTrackpadDevice ||
        (const void *)self == (const void *)gTouchCtrlDevice) {
        if (reportType != 2u /* kIOHIDReportTypeFeature */) return kIOReturnUnsupported;
        const uint8_t id = (uint8_t)(options & 0xffu);
        if (id == opd2515_touch::kTouchCtrlReportId && gBuf) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {};
            if (!gTouchCfgLock) return kIOReturnNotReady;
            IOLockLock(gTouchCfgLock);
            const tb_touch::Control request = gBuf->requested;
            IOLockUnlock(gTouchCfgLock);
            auto cfg = request.cfg;
            cfg.imuValid = false;
            cfg.imuOrient = 0u;
            opd2515_touch::encodeTouchControlReport(
                request.mode, request.modeSeq, cfg,
                opd2515_touch::kCtrlApplyMode | opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation,
                pkt);
            const IOByteCount cap = report->getLength();
            if (cap >= sizeof(pkt)) {
                return report->writeBytes(0, pkt, sizeof(pkt)) == sizeof(pkt) ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            if (cap == sizeof(pkt) - 1u) {
                return report->writeBytes(0, pkt + 1, sizeof(pkt) - 1u) == sizeof(pkt) - 1u ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            return kIOReturnNoSpace;
        }
        if ((const void *)self == (const void *)gTouchCtrlDevice && id == opd2515_kbd::kKbdInjectReportId) {
            uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {};
            uint8_t keys[opd2515_kbd::kKbdMaxKeys] = {};
            const uint64_t packed = __atomic_load_n(&gKbdActivePacked, __ATOMIC_ACQUIRE);
            const uint8_t mods = (uint8_t)(packed >> 48);
            opd2515_kbd::unpackKeys6(packed, keys);
            opd2515_kbd::encodeKbdSetKeyState(mods, keys, opd2515_kbd::kKbdMaxKeys, pkt);
            const IOByteCount cap = report->getLength();
            if (cap >= sizeof(pkt)) {
                return report->writeBytes(0, pkt, sizeof(pkt)) == sizeof(pkt) ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            if (cap == sizeof(pkt) - 1u) {
                return report->writeBytes(0, pkt + 1, sizeof(pkt) - 1u) == sizeof(pkt) - 1u ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            return kIOReturnNoSpace;
        }
        return kIOReturnUnsupported;
    }
    if ((const void *)self == (const void *)gPogoTrackpadDevice) {
        uint8_t answer[160];
        size_t answer_length = 0u;
        const uint8_t report_id = (uint8_t)(options & 0xffu);
        pogo_tp_diag_note_get(report_id, reportType, options, report->getLength());
        const int found = tb710fu_pogo_tp_get_report(report_id,
                                                     gPogoTrackpadGetReply,
                                                     gPogoTrackpadGetReplyLength,
                                                     answer, sizeof(answer),
                                                     &answer_length);
        if (!found || answer_length == 0u) {
            /* _cacheDeviceProperties skips optional reports such as 0xDB on
             * kIOReturnUnsupported and falls back to the individual feature
             * reports.  Returning success without data is never safe. */
            return kIOReturnUnsupported;
        }
        if (IOBufferMemoryDescriptor *buf =
                OSDynamicCast(IOBufferMemoryDescriptor, report)) {
            if (buf->getCapacity() < (IOByteCount)answer_length) return kIOReturnNoSpace;
            buf->setLength((IOByteCount)answer_length);
        } else if (answer_length > (size_t)report->getLength()) {
            return kIOReturnNoSpace;
        }
        return report->writeBytes(0, answer, (IOByteCount)answer_length) ==
               (IOByteCount)answer_length ? kIOReturnSuccess : kIOReturnNoSpace;
    }
    if ((const void *)self != (const void *)gAlsDevice) return kIOReturnUnsupported;
    if (reportType == 2u /* kIOHIDReportTypeFeature */) {
        const uint32_t iv = __atomic_load_n(&gAlsReportIntervalMs, __ATOMIC_ACQUIRE);
        const uint8_t feat[5] = {
            1u, /* Connection Type: PC Integrated (0x0830) -> Built-In = true */
            (uint8_t)(iv & 0xffu),
            (uint8_t)((iv >> 8) & 0xffu),
            (uint8_t)((iv >> 16) & 0xffu),
            (uint8_t)((iv >> 24) & 0xffu),
        };
        const IOByteCount n = report->getLength() < sizeof(feat) ? report->getLength() : sizeof(feat);
        return report->writeBytes(0, feat, n) == n ? kIOReturnSuccess : kIOReturnNoSpace;
    }
    if (reportType == 0u /* kIOHIDReportTypeInput */) {
        const uint32_t mlux = __atomic_load_n(&gAlsLastMlux, __ATOMIC_ACQUIRE);
        const uint8_t pkt[4] = {
            (uint8_t)(mlux & 0xffu),
            (uint8_t)((mlux >> 8) & 0xffu),
            (uint8_t)((mlux >> 16) & 0xffu),
            (uint8_t)((mlux >> 24) & 0xffu),
        };
        const IOByteCount n = report->getLength() < sizeof(pkt) ? report->getLength() : sizeof(pkt);
        return report->writeBytes(0, pkt, n) == n ? kIOReturnSuccess : kIOReturnNoSpace;
    }
    return kIOReturnUnsupported;
}

IOReturn hid_set_report(const void *self, IOMemoryDescriptor *report, uint32_t reportType, uint32_t options)
{
    if ((const void *)self == (const void *)gPogoTrackpadDevice) {
        if (!report) return kIOReturnBadArgument;
        const uint8_t report_id = (uint8_t)(options & 0xffu);
        {
            uint8_t sample[8] = {};
            const IOByteCount available = report->getLength();
            const IOByteCount take = available < (IOByteCount)sizeof(sample)
                                         ? available : (IOByteCount)sizeof(sample);
            if (take != 0u) (void)report->readBytes(0, sample, take);
            pogo_tp_diag_note_set(report_id, reportType, options, available,
                                  sample, (unsigned)take);
        }
        if (report_id != 0x01u) return kIOReturnSuccess;
        const IOByteCount length = report->getLength();
        uint8_t request[128];
        const IOByteCount take = length < (IOByteCount)sizeof(request)
                                     ? length : (IOByteCount)sizeof(request);
        if (take < 2u) return kIOReturnBadArgument;
        if (report->readBytes(0, request, take) != take) return kIOReturnBadArgument;
        {
            size_t reply_length = 0u;
            const int built = tb710fu_pogo_tp_make_reply(request, (size_t)take,
                                                         gPogoTrackpadGetReply,
                                                         sizeof(gPogoTrackpadGetReply),
                                                         &reply_length);
            gPogoTrackpadGetReplyLength = built ? reply_length : 0u;
            gPogoTrackpadGetReplyValid = true;
        }
        return kIOReturnSuccess;
    }
    if ((const void *)self == (const void *)gTrackpadDevice ||
        (const void *)self == (const void *)gTouchCtrlDevice) {
        if (!report || reportType != 2u /* kIOHIDReportTypeFeature */) return kIOReturnUnsupported;
        const uint8_t id = (uint8_t)(options & 0xffu);
        if ((const void *)self == (const void *)gTouchCtrlDevice && id == opd2515_kbd::kKbdInjectReportId) {
            uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {};
            const IOByteCount len = report->getLength();
            if (len >= sizeof(pkt)) {
                if (report->readBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) return kIOReturnBadArgument;
            } else if (len == sizeof(pkt) - 1u) {
                pkt[0] = opd2515_kbd::kKbdInjectReportId;
                if (report->readBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) return kIOReturnBadArgument;
            } else {
                return kIOReturnBadArgument;
            }
            opd2515_kbd::KbdInjectDecoded dec = {};
            if (!opd2515_kbd::decodeKbdInjectReport(pkt, dec)) return kIOReturnBadArgument;
            __atomic_add_fetch(&gKbdInjectCount, 1u, __ATOMIC_RELAXED);
            switch (dec.op) {
                case opd2515_kbd::kKbdOpSetKeyState:
                    return kbd_enqueue_6kro(dec.mods, dec.keys);
                case opd2515_kbd::kKbdOpClearAll:
                    return kbd_enqueue_event(KbdAction::Clear, 0u, 0u);
                case opd2515_kbd::kKbdOpSetDirectRect:
                    return kbd_update_rect(opd2515_kbd::packDirectRect(dec.rect),
                                           (dec.rectFlags & opd2515_kbd::kKbdRectFlagSecondary) != 0);
                case opd2515_kbd::kKbdOpConsumerTap:
                    return kbd_enqueue_event(KbdAction::ConsumerTap, 0u, dec.consumerUsage);
                default:
                    return kIOReturnBadArgument;
            }
        }
        if (id == opd2515_touch::kTouchCtrlReportId && gBuf) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {};
            const IOByteCount len = report->getLength();
            if (len >= sizeof(pkt)) {
                if (report->readBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) return kIOReturnBadArgument;
            } else if (len == sizeof(pkt) - 1u) {
                pkt[0] = opd2515_touch::kTouchCtrlReportId;
                if (report->readBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) return kIOReturnBadArgument;
            } else {
                return kIOReturnBadArgument;
            }
            if (!gTouchCfgLock || !gBuf) return kIOReturnNotReady;
            IOLockLock(gTouchCfgLock);
            const bool ok = gBuf->requested.request(pkt);
            if (ok) __atomic_add_fetch(&gTouchCfgSeq, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(gTouchCfgLock);
            return ok ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        return kIOReturnUnsupported;
    }
    if ((const void *)self == (const void *)gKeyboardDevice) {
        /* Host LED Output is authoritative outside the 1s local-toggle
         * window; within that window its immediate Caps=0 input-source
         * echo is ignored while the physical key edge sets the indicator. */
        if (!report || reportType != 1u /* kIOHIDReportTypeOutput */) return kIOReturnUnsupported;
        if (report->getLength() < 1u) return kIOReturnBadArgument;
        uint8_t led = 0u;
        if (report->readBytes(0, &led, 1u) != 1u) return kIOReturnBadArgument;
        pogo_led_note_host(led);
        return kIOReturnSuccess;
    }
    if ((const void *)self != (const void *)gAlsDevice) return kIOReturnUnsupported;
    if (report && reportType == 2u /* kIOHIDReportTypeFeature */ && report->getLength() >= 5u) {
        uint8_t feat[5] = {};
        if (report->readBytes(0, feat, sizeof(feat)) == sizeof(feat)) {
            const uint32_t iv = (uint32_t)feat[1] | ((uint32_t)feat[2] << 8) |
                                ((uint32_t)feat[3] << 16) | ((uint32_t)feat[4] << 24);
            if (iv > 0u) __atomic_store_n(&gAlsReportIntervalMs, iv, __ATOMIC_RELEASE);
        }
    }
    return kIOReturnSuccess;
}

OSNumber *hid_new_product_id_number(const void *self)
{
    uint32_t pid = 0x0001u;
    if ((const void *)self == (const void *)gTouchDevice) {
        pid = 0x0001u;
    } else if ((const void *)self == (const void *)gKeysDevice) {
        pid = 0x0002u;
    } else if ((const void *)self == (const void *)gPointerDevice) {
        pid = 0x0003u;
    } else if ((const void *)self == (const void *)gKeyboardDevice) {
        pid = 0x0004u;
    } else if ((const void *)self == (const void *)gVirtualKeyboardDevice) {
        pid = 0x0008u;
    } else if ((const void *)self == (const void *)gAlsDevice) {
        pid = 0x8262u;
    } else if ((const void *)self == (const void *)gAccelDevice) {
        pid = 0x0006u;
    } else if ((const void *)self == (const void *)gPenDevice) {
        pid = 0x0007u;
    } else if ((const void *)self == (const void *)gTrackpadDevice) {
        pid = 0x9968u;
    } else if ((const void *)self == (const void *)gTouchCtrlDevice) {
        pid = 0x9969u;
    } else if ((const void *)self == (const void *)gPogoTrackpadDevice) {
        pid = 0x0u;
    }
    return OSNumber::withNumber(pid, 32);
}

/* ---- HID device construction ---- */

/* 26C5035r facts, read out of .local/prelink-kernel.macho and asserted by
 * scripts/build-tb710fu-input.py: IOHIDDevice is abstract (its metaclass
 * reports instanceSize 0xd0 but alloc() is absent), so allocClassWithName()
 * returns NULL. The same problem Tb710fuEthernet.cpp solved for
 * IOEthernetController applies here: register a runtime OSMetaClass derived
 * from the *live* IOHIDDevice metaclass, then run the family's real C2 with
 * that metaclass so the object's vptr is the family's own table. */
constexpr uintptr_t kIohidDeviceMetaClassVA = 0xfffffff00cc24958ULL; /* __ZN11IOHIDDevice10gMetaClassE */
constexpr uintptr_t kIohidDeviceC2VA = 0xfffffff00ab353f0ULL;        /* __ZN11IOHIDDeviceC2EPK11OSMetaClass */
constexpr unsigned kIohidDeviceInstanceBytes = TB710FU_HID_INSTANCE_BYTES; /* 0xd0 */

/* The probe's storage is exactly the family instance: IOHIDDevice's
 * instanceSize is 0xd0 on 26C5035r and its state lives inside it. */
struct Tb710fuHidObj {
    uint8_t familyStorage[kIohidDeviceInstanceBytes];
};

static_assert(sizeof(Tb710fuHidObj) == kIohidDeviceInstanceBytes,
              "HID storage must match the 26C5035r IOHIDDevice instance size");

class Tb710fuHidMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    Tb710fuHidMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    /* Allocation stays with the probe so the object is zeroed and the vtable
     * is adopted before any family code runs. */
    OSObject *alloc() const override { return nullptr; }
};

alignas(Tb710fuHidMetaClass) unsigned char gHidMetaStorage[sizeof(Tb710fuHidMetaClass)];
const OSMetaClass *gHidMetaClass = nullptr;

const OSMetaClass *hid_get_meta_class(const void *)
{
    return gHidMetaClass;
}

uintptr_t kernel_slide()
{
    const uintptr_t metaAddr = (uintptr_t)find_meta_class("IOHIDDevice");

    return metaAddr ? (metaAddr - kIohidDeviceMetaClassVA) : 0;
}

/* Register the runtime subclass exactly once; both the touch and the key
 * device share it. Returns NULL when the family is absent or the slide is not
 * page aligned, which means the pinned profile no longer matches. */
const OSMetaClass *ensure_hid_metaclass()
{
    if (gHidMetaClass) return gHidMetaClass;
    if (gHidMetaAttempted) return nullptr;
    gHidMetaAttempted = true;

    const OSMetaClass *super = find_meta_class("IOHIDDevice");
    if (!super) {
        TB710FU_LOG("hid: IOHIDDevice metaclass absent\n");
        return nullptr;
    }
    if (super->getClassSize() != kIohidDeviceInstanceBytes) {
        TB710FU_LOG("hid: IOHIDDevice extent 0x%x, expected 0x%x\n",
                    (unsigned)super->getClassSize(), (unsigned)kIohidDeviceInstanceBytes);
        return nullptr;
    }
    if ((kernel_slide() & 0x3fffull) != 0) {
        TB710FU_LOG("hid: unaligned kernel slide, refusing the runtime metaclass\n");
        return nullptr;
    }
    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        TB710FU_LOG("hid: preModLoad failed for runtime metaclass\n");
        return nullptr;
    }
    Tb710fuHidMetaClass *meta = new (gHidMetaStorage) Tb710fuHidMetaClass(
        "Tb710fuHidDevice", super, (unsigned int)sizeof(Tb710fuHidObj));
    const OSReturn status = OSMetaClass::postModLoad(modHandle);
    TB710FU_LOG("hid: runtime metaclass=%p super=%p size=0x%x postModLoad=%x\n",
                (const void *)meta, (const void *)super,
                (unsigned)sizeof(Tb710fuHidObj), (unsigned)status);
    if (status != kOSReturnSuccess) {
        TB710FU_LOG("hid: runtime metaclass registration failed, refusing devices\n");
        return nullptr;
    }
    gHidMetaClass = meta;
    return meta;
}

::IOService *create_hid_device(const char *product, unsigned usage_page, unsigned usage,
                               unsigned vendor, unsigned product_id, uint64_t *table,
                               HidDeviceKind kind)
{
    const OSMetaClass *meta;
    ::IOService *device;

    if (!ensure_hid_family()) return nullptr;
    meta = ensure_hid_metaclass();
    if (!meta) return nullptr;

    /* The family constructor, not OSObject::operator new + init(): C2 installs
     * the IOHIDDevice vptr and the metaclass back-pointer the family's own
     * methods authenticate against. */
    Tb710fuHidObj *object = (Tb710fuHidObj *)OSObject::operator new(sizeof(Tb710fuHidObj));
    if (!object) {
        TB710FU_LOG("hid: allocation failed (%s)\n", product);
        return nullptr;
    }
    memset(object, 0, sizeof(Tb710fuHidObj));

    {
        const uintptr_t c2Addr = kIohidDeviceC2VA + kernel_slide();
        typedef void (*C2Fn)(void *, const OSMetaClass *);
        C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
            (void *)c2Addr, ptrauth_key_function_pointer, 0));

        c2(object, meta);
    }
    device = reinterpret_cast<::IOService *>(object);
    if (!adopt_vtable(device, table, kind)) {
        device->release();
        return nullptr;
    }
    if (!device->init()) {
        TB710FU_LOG("hid: init failed (%s)\n", product);
        device->release();
        return nullptr;
    }

    /* Property keys are the literal HID property names; the family's own
     * constants live in headers this fileset does not export. */
    device->setProperty("Product", product);
    device->setProperty("VendorID", vendor, 32);
    device->setProperty("ProductID", product_id, 32);
    device->setProperty("VersionNumber", 0x0100, 32);
    device->setProperty("Transport",
                        kind == kHidVirtualKeyboard ? kVirtualKeyboardTransport : kind == kHidKeys ? "SPMI"
                        : (kind == kHidAls || kind == kHidAccel) ? "ADSP" : "SPI");
    if (kind == kHidTouch || kind == kHidPen) {
        char uuid[37];
        compute_display_container_uuid(uuid);
        device->setProperty("kUSBContainerID", uuid);
        device->setProperty("displayUUID", uuid);
        device->setProperty("DisplayIntegrated", kOSBooleanTrue);
        device->setProperty("DigitizerCollectionDispatch",
                            kind == kHidPen ? kOSBooleanFalse : kOSBooleanTrue);
    }
    if (kind == kHidPogoTrackpad) {
        /* Present the Pogo panel as an Apple embedded trackpad so the
         * AppleMultitouchTrackpadHIDEventDriver personality matches and the
         * native multitouch stack owns pointer motion, scroll physics,
         * inertia, taps and multi-finger gestures.  macOS 27.3 keys that
         * personality on DeviceUsagePairs (Mouse), Transport=FIFO,
         * TrackpadEmbedded, MTEventSource and the platform ModelNumber.
         * HIDDefaultBehavior is deliberately absent: it routes the interface
         * to the generic AppleUserHIDEventDriver, which does not parse the
         * extended trackpad report. */
        device->setProperty("Product", "Apple Internal Keyboard / Trackpad");
        device->setProperty("Manufacturer", "Apple Inc.");
        device->setProperty("SerialNumber", "TB710FU Built-in Trackpad");
        device->setProperty("Transport", "FIFO");
        device->setProperty("ModelNumber", "Mac14,6");
        device->setProperty("TrackpadEmbedded", kOSBooleanTrue);
        device->setProperty("MTEventSource", kOSBooleanTrue);
        device->setProperty("VersionNumber", 0x0804, 32);
        device->setProperty("LocationID", 0x14400000u, 32);
        device->setProperty("VendorID", (uint64_t)0, 32);
        device->setProperty("ProductID", (uint64_t)0, 32);
    }
    device->setProperty("PrimaryUsagePage", usage_page, 32);
    device->setProperty("PrimaryUsage", usage, 32);
    device->setProperty("Built-In", kOSBooleanTrue);
    /* The generic event personality: without it the family creates the
     * interface but no event service, and nothing reaches WindowServer.
     * ALS and the physical trackpad have dedicated drivers. OPD Touch
     * Control is a feature-only interface, not an input event source. */
    if (kind != kHidAls && kind != kHidPogoTrackpad && kind != kHidTouchCtrl) {
        device->setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    }
    return device;
}

::IOService *wait_for_hid_resource(unsigned timeout_ms)
{
    ::IOService *resource = ::IOService::getResourceService();

    /* macOS 27.3: IOHIDResource is gated by IOResourceMatch=IOBSD and is only
     * the virtual-HID nub; kernel transport IOHIDDevices attach to IOResources
     * directly (as AppleKeyStore and SoftwareAES do in the same boot list). */
    while (!resource && !gStop && timeout_ms >= 10u) {
        IOSleep(10);
        timeout_ms -= 10u;
        resource = ::IOService::getResourceService();
    }
    return resource;
}

// This board has one physical stylus. In collection mode the generic service
// populates the child's pressure but leaves the root at zero. IOHIDDevice
// does not propagate the dispatch key to IOHIDInterface on this build.
// Request individual transducers on our pen's interface before driver match.
// Never change the service's read-only Digitizer.collectionDispatch record.
static bool pen_interface_published(void *owner, void *, ::IOService *interface, IONotifier *)
{
    if (owner && interface && interface->getProvider() == owner &&
        !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE))
        interface->setProperty("DigitizerCollectionDispatch", kOSBooleanFalse);
    return true;
}

// The desktop pointer translator reads DigitizerTipThreshold as it registers
// the event service. A later write to the service dictionary can read back
// correctly without changing that per-service state. Set the initial value
// on this pen's event service, before matched clients see it. Do not send a
// synchronous setProperties call back into a starting DriverKit service.
static bool pen_service_published(void *owner, void *, ::IOService *service, IONotifier *)
{
    if (!owner || !service || __atomic_load_n(&gStop, __ATOMIC_ACQUIRE)) return true;
    auto *interface = service->getProvider();
    if (!interface || interface->getProvider() != owner) return true;
    constexpr unsigned light = 5;
    constexpr const char *key = "DigitizerTipThreshold";
    constexpr const char *group = "HIDEventServiceProperties";
    OSObject *top = service->copyProperty(key);
    OSObject *settings = service->copyProperty(group);
    auto *dict = OSDynamicCast(OSDictionary, settings);
    OSObject *saved = dict ? dict->getObject(key) : nullptr;
    auto canSet = [](OSObject *value) {
        auto *number = OSDynamicCast(OSNumber, value);
        return !value || (number && (number->unsigned64BitValue() == 75 ||
                                    number->unsigned64BitValue() == light));
    };
    int published = -1;
    if ((!settings || dict) && canSet(top) && canSet(saved)) {
        // DriverKit currently seeds a nested 75. Preserve every other key
        // and publish the same value for direct and dictionary readers.
        auto *updated = saved ? OSDictionary::withDictionary(dict) : nullptr;
        auto *threshold = OSNumber::withNumber((uint64_t)light, 32);
        if (threshold && (!saved || (updated && updated->setObject(key, threshold))) &&
            service->setProperty(key, threshold)) {
            if (!saved || service->setProperty(group, updated)) {
                published = light;
            } else if (top) {
                service->setProperty(key, top);
            } else {
                service->removeProperty(key);
            }
        }
        if (threshold) threshold->release();
        if (updated) updated->release();
    }
    if (top) top->release();
    if (settings) settings->release();
    __atomic_store_n(&gPenPublishedTip, published, __ATOMIC_RELEASE);
    return true;
}

static void forget_pen_service()
{
    auto *nub = __atomic_exchange_n(&gPenInterfaceObserver, nullptr, __ATOMIC_ACQ_REL);
    if (nub) nub->remove();
    auto *observer = __atomic_exchange_n(&gPenServiceObserver, nullptr, __ATOMIC_ACQ_REL);
    if (observer) observer->remove();
    __atomic_store_n(&gPenPublishedTip, -1, __ATOMIC_RELEASE);
}

static void watch_pen_service(::IOService *device)
{
    OSDictionary *match = IOService::serviceMatching("IOHIDInterface");
    if (match) {
        auto *nub = IOService::addMatchingNotification(
            gIOFirstPublishNotification, match, pen_interface_published, device);
        match->release();
        __atomic_store_n(&gPenInterfaceObserver, nub, __ATOMIC_RELEASE);
    }
    match = IOService::serviceMatching("AppleUserHIDEventService");
    if (match) {
        auto *observer = IOService::addMatchingNotification(
            gIOFirstPublishNotification, match, pen_service_published, device);
        match->release();
        __atomic_store_n(&gPenServiceObserver, observer, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&gStop, __ATOMIC_ACQUIRE)) forget_pen_service();
}

bool start_hid_device(::IOService *device, const char *product)
{
    if (!device) return false;
    if (!gHidResource) {
        TB710FU_LOG("hid: no IOResources provider (%s)\n", product);
        return false;
    }
    if (!device->attach(gHidResource)) {
        TB710FU_LOG("hid: attach failed (%s)\n", product);
        return false;
    }
    if (device == gPenDevice) watch_pen_service(device);
    if (!device->start(gHidResource)) {
        TB710FU_LOG("hid: start failed (%s)\n", product);
        if (device == gPenDevice) forget_pen_service();
        device->detach(gHidResource);
        return false;
    }
    device->registerService();
    TB710FU_LOG("%s started\n", product);
    return true;
}

const OSMetaClass *find_meta_class(const char *name)
{
    const OSSymbol *symbol = OSSymbol::withCString(name);
    const OSMetaClass *meta = nullptr;

    if (!symbol) return nullptr;
    meta = OSMetaClass::getMetaClassWithName(symbol);
    symbol->release();
    return meta;
}

bool ensure_hid_family(void)
{
    const OSMetaClass *meta = find_meta_class("IOHIDDevice");

    /* IOHIDFamily is prelinked in this fileset; loading it explicitly is a
     * no-op when present and makes an absent kext a clear log line instead of
     * a link-time surprise. The class lookup below is the authority. */
    if (!meta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        meta = find_meta_class("IOHIDDevice");
    }
    if (!meta) {
        TB710FU_LOG("hid: IOHIDDevice metaclass absent\n");
        return false;
    }
    if (meta->getClassSize() != TB710FU_HID_INSTANCE_BYTES) {
        TB710FU_LOG("hid: IOHIDDevice extent 0x%x, expected 0x%x\n",
                    (unsigned)meta->getClassSize(), TB710FU_HID_INSTANCE_BYTES);
        return false;
    }
    return true;
}

/* ---- touch path ---- */

void touch_loop(void);

void touch_thread_entry(void *, wait_result_t)
{
    touch_loop();
}

bool touch_vote_clocks(void)
{
    Region wrapCbcr{};
    Region seCbcr{};
    if (!map_region(TB710FU_GCC_WRAP1_CBCR_BASE, 0x1000u, wrapCbcr) ||
        !map_region(TB710FU_GCC_SE_CBCR_BASE, 0x1000u, seCbcr)) {
        if (wrapCbcr.keep) wrapCbcr.keep->release();
        if (seCbcr.keep) seCbcr.keep->release();
        TB710FU_LOG("touch: GCC CBCR windows did not map\n");
        return false;
    }

    const uint32_t wanted = TB710FU_GCC_WRAP1_COMMON | TB710FU_GCC_SE4_VOTE_MASK;
    const uint32_t before = tb710fu_qup1_vote_update(wanted, wanted);
    const uint32_t held = tb710fu_qup1_vote_update(0u, 0u);
    if (before == UINT32_MAX || held == UINT32_MAX) {
        wrapCbcr.keep->release();
        seCbcr.keep->release();
        TB710FU_LOG("touch: GCC QUP1 vote register unusable\n");
        return false;
    }

    const uint32_t wrapOffs[4] = {0x154u, 0x144u, 0x13Cu, 0x140u};
    uint32_t branches[5] = {};
    bool running = false;
    for (unsigned retry = 0; retry < 25u; ++retry) {
        for (unsigned i = 0; i < 4u; ++i) {
            branches[i] = rd32(wrapCbcr, wrapOffs[i]);
        }
        branches[4] = rd32(seCbcr, TB710FU_GCC_SE4_CBCR - 0x18000u);
        running = ((held & wanted) == wanted);
        for (unsigned i = 0; i < 5u; ++i) {
            const uint32_t cb = branches[i];
            const bool ahbHwGate = (i == 2u || i == 3u) && ((cb & 2u) != 0u);
            if (cb == UINT32_MAX || ((cb & TB710FU_GCC_BRANCH_OFF) && !ahbHwGate)) {
                running = false;
            }
        }
        if (running) break;
        IOSleep(1);
    }
    wrapCbcr.keep->release();
    seCbcr.keep->release();
    TB710FU_LOG("touch: GCC vote=%08x->%08x wrap=%x/%x/%x/%x se4=%x running=%u\n",
                before, held, branches[0], branches[1], branches[2], branches[3],
                branches[4], running ? 1u : 0u);
    return running;
}

bool touch_prepare(void)
{
    /* Vote SM8650 GCC QUP1 wrapper + SE4 clocks before touching 0xac0000 / 0xa90000:
     * reading an unclocked QUPv3 SE window causes a synchronous SError bus abort. */
    if (!touch_vote_clocks()) {
        TB710FU_LOG("touch: SE4 clocks did not start; skipping GENI MMIO\n");
        return false;
    }

    if (!map_region(TB710FU_TLMM_BASE + TB710FU_GPIO_SPI_MISO * TB710FU_TLMM_GPIO_STRIDE,
                    4u * TB710FU_TLMM_GPIO_STRIDE, gSpiPins)) {
        TB710FU_LOG("touch: TLMM SPI pins window did not map\n");
        return false;
    }
    {
        uint32_t p[4];
        for (unsigned i = 0; i < 4u; ++i) {
            p[i] = rd32(gSpiPins, i * TB710FU_TLMM_GPIO_STRIDE);
        }
        TB710FU_LOG("touch: TLMM pins 48..51=%04x/%04x/%04x/%04x (mux=%u/%u/%u/%u)\n",
                    p[0], p[1], p[2], p[3],
                    (p[0] >> TB710FU_TLMM_MUX_SHIFT) & TB710FU_TLMM_MUX_MASK,
                    (p[1] >> TB710FU_TLMM_MUX_SHIFT) & TB710FU_TLMM_MUX_MASK,
                    (p[2] >> TB710FU_TLMM_MUX_SHIFT) & TB710FU_TLMM_MUX_MASK,
                    (p[3] >> TB710FU_TLMM_MUX_SHIFT) & TB710FU_TLMM_MUX_MASK);
    }
    {
        Region rstPin{};
        uint32_t irqCfg = 0, irqAfter = 0, irqIo = 0, rstCfg = 0, rstIo = 0;
        if (map_region(TB710FU_TLMM_BASE + TB710FU_GPIO_TS_IRQ * TB710FU_TLMM_GPIO_STRIDE,
                       TB710FU_TLMM_GPIO_STRIDE, gTouchIrqPin)) {
            irqCfg = rd32(gTouchIrqPin, 0u);
            /* DTS irq-gpios = <&tlmm 162 0x2001> (ACTIVE_LOW | PULL_UP). UEFI leaves
             * pull-down (0x0001) which holds active-low IRQ low; switch to input +
             * pull-up (3) + 8 mA (3<<6). */
            const uint32_t wantIrq = (irqCfg & ~(3u | (15u << 2) | (7u << 6) | (1u << 9))) |
                                     3u | (3u << 6);
            wr32(gTouchIrqPin, 0u, wantIrq);
            irqAfter = rd32(gTouchIrqPin, 0u);
            irqIo = rd32(gTouchIrqPin, 4u);
            /* Configure TLMM GPIO162 NEG_EDGE IRQ routed to APSS (TARGET_PROC=3):
             * bit0=ENABLE, bit1=0(NEG), bits[3:2]=2(NEG_EDGE), bit4=RAW_STATUS_EN, bits[7:5]=3(APSS). */
            wr32(gTouchIrqPin, 0x0Cu, 0u);
            wr32(gTouchIrqPin, 0x08u, 0x79u);
            wr32(gTouchIrqPin, 0x0Cu, 0u);
            if (armcpu_spi_attach) {
                uint32_t irqState = 0u;
                const IOReturn irqKr = armcpu_spi_attach(TB710FU_TLMM_SUMMARY_GIC_SPI + 32u, false,
                                                         touch_tlmm_isr, nullptr, &irqState, nullptr);
                if (irqKr == kIOReturnSuccess && (irqState & 7u) == 3u) {
                    __atomic_store_n(&gTouchIrqAttached, 1u, __ATOMIC_RELEASE);
                }
                TB710FU_LOG("touch: TLMM GPIO162 IRQ attach intid=%u kr=%x state=%x attached=%u\n",
                            TB710FU_TLMM_SUMMARY_GIC_SPI + 32u, irqKr, irqState,
                            __atomic_load_n(&gTouchIrqAttached, __ATOMIC_RELAXED));
            }
        }
        if (map_region(TB710FU_TLMM_BASE + TB710FU_GPIO_PANEL_RESET * TB710FU_TLMM_GPIO_STRIDE,
                       TB710FU_TLMM_GPIO_STRIDE, rstPin)) {
            rstCfg = rd32(rstPin, 0u);
            rstIo = rd32(rstPin, 4u);
            rstPin.keep->release();
        }
        TB710FU_LOG("touch: TLMM irq162=%04x->%04x/%x rst133=%04x/%x\n",
                    irqCfg, irqAfter, irqIo, rstCfg, rstIo);
    }

    if (!map_region(TB710FU_SE4_BASE, TB710FU_SE4_BYTES, gSe)) {
        TB710FU_LOG("touch: SE4 window did not map\n");
        return false;
    }
    if (!map_region(TB710FU_QUP_WRAP1_BASE, TB710FU_QUP_WRAP1_BYTES, gWrap)) {
        TB710FU_LOG("touch: QUP wrapper window did not map\n");
        return false;
    }
    gGeni.io.read = geni_read;
    gGeni.io.write = geni_write;
    gGeni.io.read_wrapper = geni_read_wrapper;
    gGeni.io.delay_us = geni_delay_us;
    gGeni.io.ctx = nullptr;
    gGeni.poll_only = gOptions.use_irq ? 0 : 1;
    gGeni.poll_limit = 200000u;
    gGeni.state = TB710FU_GENI_RESET;
    gUseGpioSpi = false;

    {
        /* Always inspect IF_DISABLE now that SE4 GCC clocks are verified ON. */
        int result = tb710fu_geni_read_info(&gGeni, 1);

        if (result != TB710FU_GENI_OK) {
            TB710FU_LOG("touch: SE4 identity failed (%d): falling back to GPIO SPI\n", result);
            gUseGpioSpi = true;
            return true;
        }
    }
    TB710FU_LOG("touch: SE4 geni-fw=0x%08x proto=%u qup-hw=0x%08x fifo=%u/%u status=0x%08x if_disable=0x%08x\n",
                gGeni.info.fw_revision, gGeni.info.protocol, gGeni.info.qup_hw_version,
                gGeni.info.tx_fifo_depth, gGeni.info.fifo_width_bits, gGeni.info.geni_status,
                gGeni.info.if_disable);
    if (gGeni.info.fifo_disabled) {
        TB710FU_LOG("touch: SE4 FIFO disabled by hardware; selecting GPIO bit-bang SPI\n");
        gUseGpioSpi = true;
    }
    return true;
}

bool touch_engine(void)
{
    if (gUseGpioSpi) {
        touch_setup_pins_gpio();
        return true;
    }
    touch_setup_pins_geni();
    int result = tb710fu_geni_init(&gGeni);

    if (result != TB710FU_GENI_OK) {
        TB710FU_LOG("touch: GENI init failed (%d) state=%s; falling back to GPIO SPI\n",
                    result, tb710fu_geni_state_name(gGeni.state));
        touch_setup_pins_gpio();
        return true;
    }
    /* Start in SPI mode 0 (CPOL=0, CPHA=0) as NT36532 DTS declares; touch_start()
     * also retries mode 3 and GPIO bit-bang SPI if identification does not answer. */
    result = tb710fu_geni_setup(&gGeni, 0u, TB710FU_TS_CS);
    if (result != TB710FU_GENI_OK) {
        TB710FU_LOG("touch: GENI setup failed (%d); falling back to GPIO SPI\n", result);
        touch_setup_pins_gpio();
        return true;
    }
    /* The SE parent is the 19.2 MHz TCXO: 9.6 MHz divides it by two exactly,
     * and unlike GPLL0 it is guaranteed on for a QUP the firmware handed over. */
    result = tb710fu_geni_set_clock(&gGeni, TB710FU_TOUCH_SPI_HZ, 19200000u, 0u);
    if (result != TB710FU_GENI_OK) {
        TB710FU_LOG("touch: clock programming failed (%d); falling back to GPIO SPI\n", result);
        touch_setup_pins_gpio();
        return true;
    }
    TB710FU_LOG("touch: engine idle, spi=%u Hz\n", gGeni.cur_speed_hz);
    return true;
}

static volatile uint64_t gTouchLastMach = 0;

// A parked stamp is invisible to the governors, but still orders a delayed
// pre-sleep writer against the first wake event. Bit 63 is more than 12,000
// years away on the 24 MHz counter. The timestamp is the entire payload.
static constexpr uint64_t kTouchParked = 1ull << 63;

extern "C" uint64_t tb710fu_touch_last_mach(void)
{
    const uint64_t stamp = __atomic_load_n(&gTouchLastMach, __ATOMIC_RELAXED);
    return stamp & kTouchParked ? 0 : stamp;
}

static inline uint64_t record_touch_last_mach(uint64_t now, bool park = false)
{
    const uint64_t next = park ? (now | kTouchParked) : now;
    uint64_t prev = __atomic_load_n(&gTouchLastMach, __ATOMIC_RELAXED);
    // Absolute time can stand still during suspend. Accept a new edge in
    // the same tick as the park, without reviving older interaction hints.
    while (now >= (prev & ~kTouchParked)) {
        if (__atomic_compare_exchange_n(&gTouchLastMach, &prev, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return prev & kTouchParked ? 0 : prev;
    }
    return prev & ~kTouchParked;
}

static inline void note_hid_interaction(void)
{
    const uint64_t now = mach_absolute_time();
    const uint64_t prev = record_touch_last_mach(now);
    uint64_t gapNs = 0;
    if (prev && now > prev) absolutetime_to_nanoseconds(now - prev, &gapNs);
    if (!prev || gapNs > 120000000ull) tb710fu_interaction_started(now);
}

// The touch worker is the only writer of the command mailbox. Leave the
// bus available for point reports during the controller's 20 ms ACK wait.
void apply_pen_mode()
{
    __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
}

void publish_pen_command(int mode, unsigned attempts, int rc, bool pending)
{
    const uint64_t word = (uint64_t(uint32_t(rc)) << 32) | (uint64_t(attempts) << 16) |
                          (pending ? 0x100u : 0u) | uint8_t(mode);
    __atomic_store_n(&gPenCommandStatus, word, __ATOMIC_RELEASE);
}

bool pen_needs_service()
{
    // Touch-worker-owned state plus acquire loads of cross-thread requests.
    return gPenCommand.pending || gPenPairActiveUntilNs || gPenProSent ||
           __atomic_load_n(&gPenDirty, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gPenTipUntilNs, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gPenProUntilNs, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gPenProManual, __ATOMIC_ACQUIRE);
}

void service_pen_pairing()
{
    auto &cmd = gPenCommand;
    const uint64_t now = now_ns();
    const bool awake = !tb710fu_backlight_is_off();
    if (!awake) __atomic_store_n(&gPenProUntilNs, 0ull, __ATOMIC_RELEASE);
    const int pro = awake && tb710fu_pen_get() &&
        (__atomic_load_n(&gPenProUntilNs, __ATOMIC_ACQUIRE) > now ||
         __atomic_load_n(&gPenProManual, __ATOMIC_ACQUIRE));
    uint64_t until = __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE);
    if (until && (now >= until || !tb710fu_pen_get() || !awake)) {
        if (__atomic_compare_exchange_n(&gPenPairUntilNs, &until, 0ull, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) until = 0;
    }
    const uint64_t savedTip = __atomic_load_n(&gPenTipUntilNs, __ATOMIC_ACQUIRE);
    if (savedTip && savedTip != until) pen_tip_for_search(nullptr, 0, 0);
    if (cmd.pending && now < cmd.due_ns) return;
    if (cmd.pending && ((cmd.haptics && (!awake || cmd.mode != pro || gPenActive || until)) ||
                        (cmd.mode == 2 && until != gPenPairActiveUntilNs) ||
                        (cmd.mode <= 1 && __atomic_load_n(&gPenDirty, __ATOMIC_ACQUIRE)))) {
        // Do not retry a superseded command. A start without an ACK may
        // still be active, so the path below always sends discovery stop.
        if (cmd.haptics) gPenProSent = -1; // unknown until reissued at idle
        cmd.pending = 0;
        __atomic_store_n(&gPenCmdPending, 0u, __ATOMIC_RELEASE);
    }
    if (!cmd.pending) {
        if (gPenPairActiveUntilNs && (until != gPenPairActiveUntilNs ||
                                      __atomic_load_n(&gPenDirty, __ATOMIC_ACQUIRE))) {
            tb710fu_nvt_pen_begin(&cmd, 3);
        } else if (__atomic_exchange_n(&gPenDirty, 0u, __ATOMIC_ACQ_REL)) {
            tb710fu_nvt_pen_begin(&cmd, tb710fu_pen_get());
        } else if (until && !gPenPairActiveUntilNs) {
            gPenPairActiveUntilNs = until;
            tb710fu_nvt_pen_begin(&cmd, 2);
        } else if (!until && awake && !gPenActive && pro != gPenProSent &&
                   tb710fu_pen_get() && __atomic_load_n(&gPenLastCmdRc, __ATOMIC_ACQUIRE) == TB710FU_NVT_OK) {
            // 495 nvt_haptics_store selects 8191 and sends 7c 01 for
            // Parker. Never reconfigure during a stroke or pairing.
            gPenProSent = pro;
            __atomic_store_n(&gPenProAck, -1, __ATOMIC_RELEASE);
            tb710fu_nvt_pen_haptics_begin(&cmd, pro);
        } else {
            return;
        }
        __atomic_store_n(&gPenCmdPending, 1u, __ATOMIC_RELEASE);
    }
    tb710fu_nvt_pen_step(&gChip, &cmd, now);
    if (!cmd.haptics) publish_pen_command(cmd.mode, cmd.attempts, cmd.rc, cmd.pending);
    if (cmd.rc == TB710FU_NVT_ERR_BUS && !gUseGpioSpi) (void)tb710fu_geni_recover(&gGeni);
    if (cmd.pending) {
        cmd.due_ns = now_ns() + TB710FU_NVT_PEN_ACK_MS * 1000000ull;
        return;
    }
    if (cmd.haptics) {
        __atomic_store_n(&gPenProAck, cmd.mode ? int(cmd.rc == TB710FU_NVT_OK) : -1, __ATOMIC_RELEASE);
    } else if (cmd.mode == 3) {
        gPenPairActiveUntilNs = 0;
        apply_pen_mode(); // restore support even after a lost stop ACK
    } else if (cmd.mode == 2) {
        if (cmd.rc != TB710FU_NVT_OK) {
            uint64_t failed = gPenPairActiveUntilNs;
            __atomic_compare_exchange_n(&gPenPairUntilNs, &failed, 0ull, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    } else {
        __atomic_store_n(&gPenLastCmdRc, cmd.rc, __ATOMIC_RELEASE);
        if (cmd.mode == 1 && (pro || gPenProSent)) {
            // Support is reapplied on resume and firmware recovery. Renew
            // the active profile once, or explicitly release an old link.
            gPenProSent = -1;
            __atomic_store_n(&gPenProAck, -1, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&gPenCmdPending, 0u, __ATOMIC_RELEASE);
}

static uint16_t pen_report_word(const uint8_t *bytes)
{
    return uint16_t(unsigned(bytes[0]) | (unsigned(bytes[1]) << 8));
}

static int pen_write(void *, const uint8_t *report, int synthetic)
{
    auto motion = gPenMotion;
    uint8_t wire[TB710FU_HID_PEN_BYTES];
    memcpy(wire, report, sizeof(wire));
    (void)tb710fu_hid_pen_position(&motion, wire, now_ns(),
        gPenDelivery.pending_up || (gPenReleasePending && motion.held), tb710fu_pen_ink_get());
    if (!gPenReport || !gPenVtableReady || !gPenDevice ||
        submit_report(gPenDevice, gBuf->penVtable, gPenReport, wire, sizeof(wire)) != kIOReturnSuccess) {
        __atomic_add_fetch(&gPenHidErrors, 1u, __ATOMIC_RELAXED);
        // Preserve the last delivered switch state but never refresh an old battery.
        __atomic_fetch_and(&gPenLive, 0xffu, __ATOMIC_RELEASE);
        return false;
    }
    gPenMotion = motion;
    if (report[1] & 1u) {
        const uint16_t pressure = pen_report_word(report + 6);
        gPenHidRange.record(pressure);
        if (pressure > gPenPeak) gPenPeak = pressure;
    } else if (gPenDelivery.last[1] & 1u) {
        __atomic_add_fetch(&gPenNativePeaks[tb710fu_nvt_pen_bin(gPenPeak)], 1u, __ATOMIC_RELAXED);
        gPenPeak = 0;
    }
    // The writer runs before the delivery state advances. Count successful
    // edges, including recovered releases, never raw polls or rejected writes.
    if ((gPenDelivery.last[1] ^ report[1]) & 1u) {
        if (report[1] & 1u) {
            __atomic_add_fetch(&gPenTipDown, 1u, __ATOMIC_RELAXED);
            const unsigned p = report[6] | ((unsigned)report[7] << 8);
            if (p && p <= 64u)
                __atomic_add_fetch(&gPenLightDown, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_add_fetch(&gPenTipUp, 1u, __ATOMIC_RELAXED);
        }
    }
    if (synthetic) {
        // A recovered release can succeed even when the following press fails.
        __atomic_store_n(&gPenLive, (uint32_t)report[1], __ATOMIC_RELEASE);
    } else if (report[1] & 0x10u) {
        __atomic_add_fetch(&gPenFrames, 1u, __ATOMIC_RELAXED);
        note_hid_interaction();
    }
    return true;
}

bool pen_submit(int in_range, int tip, int barrel1, int barrel2,
                uint16_t x, uint16_t y, uint16_t pressure,
                int8_t tilt_x, int8_t tilt_y, bool synthetic = false)
{
    uint8_t report[TB710FU_HID_PEN_BYTES];
    if (!in_range) tip = barrel1 = barrel2 = 0;
    if (!tip) pressure = 0;
    if (!tb710fu_hid_pen_report(in_range, tip, barrel1, barrel2, x, y, pressure,
                                tilt_x, tilt_y, report, sizeof(report))) return false;
    if (!synthetic && tip && !gPenReleasePending && tb710fu_pen_quiet_get() &&
        tb710fu_hid_pen_quiet(&gPenMotion, &gPenDelivery, report, now_ns(),
                              __atomic_load_n(&gPenPublishedTip, __ATOMIC_ACQUIRE))) {
        return true;
    }
    return tb710fu_hid_pen_deliver(&gPenDelivery, report, synthetic, pen_write, nullptr);
}

/* Complete a missing tip-up at the last accepted HID location. */
static void pen_leave()
{
    gPenPositiveNs = 0;
    if (!gPenActive) return;
    gPenReleasePending = true;
    const auto &last = gPenDelivery.last;
    const uint16_t x = pen_report_word(last + 2);
    const uint16_t y = pen_report_word(last + 4);
    // Release either barrel switch even when there was only hover, then leave.
    if (last[1] & 7u) {
        if (!pen_submit(1, 0, 0, 0, x, y, 0, 0, 0, true)) return;
    }
    if (!pen_submit(0, 0, 0, 0, x, y, 0, 0, 0, true)) return;
    gPenActive = false;
    gPenReleasePending = false;
}

void pogo_trackpad_submit(const struct tb710fu_pogo_tp_report *report)
{
    if (!report || report->length == 0u || report->length > TB710FU_MT2_REPORT_MAX) return;
    if (!gPogoTrackpadReport || !gPogoTrackpadVtableReady || !gPogoTrackpadDevice) return;
    note_hid_interaction();
    const uint32_t call = __atomic_add_fetch(&gPogoTpDiagStats[0], 1u, __ATOMIC_RELAXED);
    const IOReturn result = submit_report(gPogoTrackpadDevice, gBuf->pogoTrackpadVtable,
                                          gPogoTrackpadReport, report->bytes, report->length);
    gPogoTpDiagStats[3] = (uint32_t)result;
    gPogoTpDiagStats[4] = report->length;
    gPogoTpDiagStats[5] = report->bytes[1];
    gPogoTpDiagStats[6] = report->bytes[7];
    gPogoTpDiagStats[7] = report->length > 15u ? report->bytes[15] : 0u;
    {
        /* Diagnostics: raw ticks, both ns conversions, and the full 21-bit
         * timestamp in the report.  Slots 10/11/13/15 are otherwise unused on
         * the trackpad (setReport diagnostics are zero for this interface). */
        const uint64_t tickNow = mach_absolute_time();
        uint64_t oldNs = 0u;
        absolutetime_to_nanoseconds(tickNow, &oldNs);
        gPogoTpDiagStats[10] = (uint32_t)tickNow;
        gPogoTpDiagStats[11] = (uint32_t)now_ns();
        gPogoTpDiagStats[13] = (uint32_t)oldNs;
        gPogoTpDiagStats[15] =
            (((uint32_t)report->bytes[1] | ((uint32_t)report->bytes[2] << 8) |
              ((uint32_t)report->bytes[3] << 16)) >> 3);
    }
    if (result == kIOReturnSuccess) {
        __atomic_add_fetch(&gPogoTpDiagStats[1], 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&gPogoTpDiagStats[2], 1u, __ATOMIC_RELAXED);
    }
    if (call <= 8u || (call & 0xFu) == 0u || result != kIOReturnSuccess)
        pogo_tp_diag_publish(call);
}

static const char kMacMtpDefaultMultitouchXml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "	<key>ActuationSupported</key>\n"
    "	<false/>\n"
    "	<key>ForceSupported</key>\n"
    "	<false/>\n"
    "	<key>HIDAccelCurves</key>\n"
    "	<array>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>0</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>484966</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1376256</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>5243</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>64881</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>32768</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>8192</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>478413</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1310720</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>6554</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>64225</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>43254</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>32768</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>471859</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1245184</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>7864</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>62915</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>54395</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>45056</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>465306</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1179648</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>9830</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>61604</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>57344</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1114112</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>11796</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>60293</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>75366</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>1048576</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>13763</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>58327</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>85197</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>98304</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>983040</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>15729</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>56361</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>95027</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>131072</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>917504</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>18350</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>54395</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>108790</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>163840</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>851968</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainCubic</key>\n"
    "			<integer>23593</integer>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>123208</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>196608</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "	</array>\n"
    "	<key>HIDPointerAccelerationTable</key>\n"
    "	<data>\n"
    "	AACAAFVTQioABwAAAAAAAgAEAAAABAAAABAAAAAQAAAAACAAAA0AAIAAAACAAAABQAAA\n"
    "	AYAAAAIAAAAC4AAAAwAAAATgAAAEAAAAB0AAAAUAAAAKAAAABgAAAA1AAAAIAAAAFgAA\n"
    "	AArAAAAjAAAADQAAAC8AAAAOwAAAOMAAABBAAABBAAAAEcAAAEjAAAAAUAAADwAAgAAA\n"
    "	AIAAAAEAAAABQAAAAYAAAAJAAAACAAAAA4AAAAKAAAAE4AAAAwAAAAZgAAAEAAAACgAA\n"
    "	AAUAAAAOQAAABgAAABNAAAAIAAAAHsAAAArAAAAuwAAADQAAADyAAAAOwAAARwAAABBA\n"
    "	AABPwAAAEcAAAFiAAAAAgAAADwAAgAAAAIAAAAEAAAABYAAAAYAAAAKgAAACAAAABEAA\n"
    "	AAKAAAAGAAAAAwAAAAgAAAAEAAAADQAAAAUAAAASwAAABgAAABkAAAAIAAAAKAAAAArA\n"
    "	AAA7wAAADQAAAEuAAAAOwAAAV0AAABBAAABgQAAAEcAAAGkAAAAAsAAADwAAgAAAAIAA\n"
    "	AAEAAAABoAAAAYAAAAMAAAACAAAABQAAAAKAAAAHQAAAAwAAAAnAAAAEAAAAEEAAAAUA\n"
    "	AAAXgAAABgAAAB/AAAAIAAAAMgAAAArAAABKAAAADQAAAFyAAAAOwAAAaQAAABBAAABy\n"
    "	wAAAEcAAAHrAAAAA4AAADwAAgAAAAKAAAAEAAAABwAAAAYAAAANgAAACAAAABeAAAAKA\n"
    "	AAAIoAAAAwAAAAvAAAAEAAAAE8AAAAUAAAAdQAAABgAAACfAAAAIAAAAPcAAAArAAABZ\n"
    "	AAAADQAAAG3AAAAOwAAAe0AAABBAAACFQAAAEcAAAIxAAAABAAAADwAAgAAAAMAAAAEA\n"
    "	AAACAAAAAYAAAAPgAAACAAAABsAAAAKAAAAKQAAAAwAAAA5gAAAEAAAAGMAAAAUAAAAk\n"
    "	wAAABgAAADLAAAAIAAAATUAAAArAAABugAAADQAAAIMAAAAOwAAAj0AAABBAAACXAAAA\n"
    "	EcAAAJxA\n"
    "	</data>\n"
    "	<key>HIDPointerAccelerationType</key>\n"
    "	<string>HIDTrackpadAcceleration</string>\n"
    "	<key>HIDPointerReportRate</key>\n"
    "	<integer>120</integer>\n"
    "	<key>HIDScrollAccelCurves</key>\n"
    "	<array>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>0</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>393216</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>62259</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>39322</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>8192</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>406323</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>58982</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>58982</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>32768</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>419430</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>55706</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>78643</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>45056</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>432538</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>52429</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>91750</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>57344</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>445645</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>49152</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>104858</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>65536</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>458752</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>45875</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>117965</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>98304</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>471859</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>42598</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>131072</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>131072</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>484966</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>39322</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>144179</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>163840</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>498074</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "		<dict>\n"
    "			<key>HIDAccelGainLinear</key>\n"
    "			<integer>36045</integer>\n"
    "			<key>HIDAccelGainParabolic</key>\n"
    "			<integer>157286</integer>\n"
    "			<key>HIDAccelIndex</key>\n"
    "			<integer>196608</integer>\n"
    "			<key>HIDAccelTangentSpeedLinear</key>\n"
    "			<integer>511181</integer>\n"
    "			<key>HIDAccelTangentSpeedParabolicRoot</key>\n"
    "			<integer>786432</integer>\n"
    "		</dict>\n"
    "	</array>\n"
    "	<key>HIDScrollAccelerationTable</key>\n"
    "	<data>\n"
    "	AACAAFVTQioABwAAAAAAAQABAAAAAQAAAAAgAAAQAABxOwAATOMAAwAAAAdgAAAEwAAA\n"
    "	DoAAAAbxSgAX6V4ACVeCACMQWgALZ6EALBF7AA2N1AA03ToAD36aADvQuAASWKAARl01\n"
    "	ABUAAABO2dgAF8AAAFXK7QAas+UAW2FQAB2QAABe0qoAIL75AGEgywAkLXsAYnXvACew\n"
    "	AABjRl8AAIAAABMAAHE7AABWfwABAAAAAuAAAAIAAAAJYAAAAwAAABIAAAAEwAAAIMAA\n"
    "	AAaAAAAwgAAACGp5AEH9tgAK7bUAV4ZuAA0B2ABrPTkADv1/AIEEcAAQy5gAkdRWABJo\n"
    "	uQCe3VAAE+c/AKikCgAXAucAtn2SABot3ADARE4AHVjQAMX4OgAg35IAytuYACQ4bgDO\n"
    "	7mUAJ6CXANIwowAAsAAAFAAAcTsAAGFOAADAAAABwAAAAQAAAANgAAACAAAADCAAAAMA\n"
    "	AAAW4AAABMAAACnAAAAGQAAAOsAAAAfOggBP7OcACgWAAGo8rgAL658AhMCkAA2RCwCf\n"
    "	R+EADzjIALWDbwAQ/k8AxqbEABLNUQDUeCMAFepmAOTKxwAZoVYA8qFmAB1CvwD7fXwA\n"
    "	IQuCAQFpdAAkS20BBVKIACegAAEIK4wAAOAAABQAAHE7AABtdwAAwAAAAeAAAAEAAAAD\n"
    "	4AAAAgAAAA6AAAADAAAAHEAAAATAAAA0AAAABgAAAEdAAAAHN4wAXL7hAAkAAACAwAAA\n"
    "	CoAAAKGAAAALz7IAvU7UAA01yQDadikADvtPAPKF4gARLu4BCSWiABUlDwEfV8QAGT9o\n"
    "	ASzRKgAdChkBNQrGACDz5QE6cR4AJEARAT3XdgAnn1YBQMHWAABQAAATAABxOwAAS7AA\n"
    "	AQAAAAJgAAACAAAABuAAAAMAAAAMYAAABMAAABcAAAAGwAAAJAAAAAkAAAAyAAAACz1u\n"
    "	AEFngAANcE8AUMGhAA+sTQBgSTMAEagdAG5NTAATT9YAd9WQABTQfgB+26MAF3odAIbY\n"
    "	XQAagocAjp+lAB2J6QCTvnkAIN/yAJdcWwAkO0IAmYu9ACegOACacdcAAQAAABUAAHE7\n"
    "	AABWfwAAwAAAAiAAAAEAAAAEgAAAAYAAAAqAAAACAAAAEaAAAAMAAAAhgAAABMAAAD6A\n"
    "	AAAFwAAAVEAAAAbAAABrAAAACAAAAIxAAAAJAAAAqYAAAApAAADKwAAAC8AAAPTAAAAN\n"
    "	wAABJAAAABAAAAFEn9IAFEAAAV49zAAZAAABbrsYABzQAAFz78AAIOAAAXhvwAAkIAAB\n"
    "	em/AACegAAF8JGg=\n"
    "	</data>\n"
    "	<key>HIDScrollAccelerationType</key>\n"
    "	<string>HIDTrackpadScrollAcceleration</string>\n"
    "	<key>HIDScrollResolution</key>\n"
    "	<integer>26214400</integer>\n"
    "	<key>HIDScrollResolutionX</key>\n"
    "	<integer>26214400</integer>\n"
    "	<key>HIDScrollResolutionY</key>\n"
    "	<integer>26214400</integer>\n"
    "	<key>HIDScrollResolutionZ</key>\n"
    "	<integer>26214400</integer>\n"
    "	<key>HIDServiceSupport</key>\n"
    "	<true/>\n"
    "	<key>HSTouchHIDService</key>\n"
    "	<true/>\n"
    "	<key>MT Built-In</key>\n"
    "	<true/>\n"
    "	<key>MTHIDDevice</key>\n"
    "	<true/>\n"
    "	<key>MTPowerStatsDisable</key>\n"
    "	<true/>\n"
    "	<key>SupportsGestureScrolling</key>\n"
    "	<true/>\n"
    "	<key>SupportsSilentClick</key>\n"
    "	<false/>\n"
    "	<key>TrackpadFourFingerGestures</key>\n"
    "	<true/>\n"
    "	<key>TrackpadMomentumScroll</key>\n"
    "	<true/>\n"
    "	<key>TrackpadSecondaryClickCorners</key>\n"
    "	<true/>\n"
    "	<key>TrackpadThreeFingerDrag</key>\n"
    "	<true/>\n"
    "	<key>parser-options</key>\n"
    "	<integer>39</integer>\n"
    "	<key>parser-type</key>\n"
    "	<integer>1000</integer>\n"
    "</dict>\n"
    "</plist>\n";

static void pogo_personality_set_string(OSDictionary *dict, const char *key,
                                        const char *text)
{
    OSString *value = OSString::withCString(text);
    if (!value) return;
    dict->setObject(key, value);
    value->release();
}

static void pogo_personality_set_number(OSDictionary *dict, const char *key,
                                        uint64_t number)
{
    OSNumber *value = OSNumber::withNumber(number, 32);
    if (!value) return;
    dict->setObject(key, value);
    value->release();
}

/* Clone an acceleration curve array and scale its gain coefficients by
 * precomputed 16.16 degree-root multipliers.  IOHIDParametricAcceleration
 * evaluates (gain * v)^degree, so scaling each degree-d gain by m^(1/d)
 * multiplies output by m at every speed while preserving curve shape. */
static OSArray *pogo_make_scaled_curves(const OSDictionary *mp, const char *srcKey,
                                        uint32_t fL, uint32_t fP,
                                        uint32_t fC, uint32_t fQ)
{
    const OSArray *src = OSDynamicCast(OSArray, mp->getObject(srcKey));
    if (!src) return nullptr;
    OSArray *out = OSArray::withCapacity(src->getCount());
    if (!out) return nullptr;
    static const char *const kPassthroughKeys[] = {
        "HIDAccelIndex", "HIDAccelTangentSpeedLinear",
        "HIDAccelTangentSpeedParabolicRoot"
    };
    struct GainSpec { const char *key; uint32_t mult16; };
    const GainSpec gains[] = {
        {"HIDAccelGainLinear", fL},
        {"HIDAccelGainParabolic", fP},
        {"HIDAccelGainCubic", fC},
        {"HIDAccelGainQuartic", fQ}
    };
    for (unsigned int i = 0; i < src->getCount(); ++i) {
        const OSDictionary *entry =
            OSDynamicCast(OSDictionary, src->getObject(i));
        if (!entry) continue;
        OSDictionary *copy = OSDictionary::withCapacity(8);
        if (!copy) continue;
        for (unsigned int k = 0;
             k < sizeof(kPassthroughKeys) / sizeof(kPassthroughKeys[0]); ++k) {
            OSObject *v = entry->getObject(kPassthroughKeys[k]);
            if (v) copy->setObject(kPassthroughKeys[k], v);
        }
        for (unsigned int k = 0; k < sizeof(gains) / sizeof(gains[0]); ++k) {
            const OSNumber *num = OSDynamicCast(
                OSNumber, entry->getObject(gains[k].key));
            if (!num) continue;
            pogo_personality_set_number(
                copy, gains[k].key,
                tb710fu_pogo_tp_scale_gain(num->unsigned32BitValue(),
                                           gains[k].mult16));
        }
        out->setObject(copy);
        copy->release();
    }
    return out;
}

static bool pogo_install_trackpad_personality()
{
    /* Mirror AppleTopCaseDriverV2.kext's official "Mac MTP MT - Mac14,6" /
     * "Mac MTP MT - TopCase - MTP" personality verbatim (the bundle that owns
     * the embedded FIFO MT parser is com.apple.driver.AppleTopCaseHIDEventDriver,
     * NOT com.apple.driver.AppleMultitouchDriver).  Its DefaultMultitouchProperties
     * select parser-type 1000 (MTCompactV7, report 0x31) with BuildAMDAtStart and
     * HIDServiceSupport=false.  A previously bare-bones personality on the
     * MultitouchDriver bundle left the class in generic HID-event-service mode
     * (SupportedHIDEventMask=0x20000), which dropped all 0x02/0x31 contacts. */
    OSDictionary *personality = OSDictionary::withCapacity(32);
    OSDictionary *mp = OSDictionary::withCapacity(32);
    OSDictionary *usagePair = OSDictionary::withCapacity(2);
    OSArray *usagePairs = OSArray::withCapacity(1);
    OSArray *productIDs = OSArray::withCapacity(1);
    OSDictionary *pluginTypes = OSDictionary::withCapacity(1);
    OSArray *array = OSArray::withCapacity(1);
    bool added = false;

    if (!personality || !mp || !usagePair || !usagePairs || !productIDs ||
        !pluginTypes || !array) {
        if (personality) personality->release();
        if (mp) mp->release();
        if (usagePair) usagePair->release();
        if (usagePairs) usagePairs->release();
        if (productIDs) productIDs->release();
        if (pluginTypes) pluginTypes->release();
        if (array) array->release();
        return false;
    }
    pogo_personality_set_string(personality, "CFBundleIdentifier",
                                "com.apple.driver.AppleTopCaseHIDEventDriver");
    pogo_personality_set_string(personality, "IOClass",
                                "AppleMultitouchTrackpadHIDEventDriver");
    pogo_personality_set_string(personality, "IOProviderClass", "IOHIDInterface");
    pogo_personality_set_number(personality, "IOProbeScore", 9999u);
    pogo_personality_set_string(personality, "Transport", "FIFO");
    pogo_personality_set_string(personality, "ModelNumber", "Mac14,6");
    /* Keep Apple's 400dpi scroll resolution.  Lowering this to 32dpi made
     * normal two-finger gestures far too fast even after curve reduction. */
    pogo_personality_set_number(personality, "HIDScrollResolution", 26214400u);
    pogo_personality_set_number(personality, "HIDScrollResolutionX", 26214400u);
    pogo_personality_set_number(personality, "HIDScrollResolutionY", 26214400u);
    pogo_personality_set_number(personality, "HIDScrollResolutionZ", 26214400u);
    pogo_personality_set_string(personality, "HIDPointerAccelerationType",
                                "HIDTrackpadAcceleration");
    pogo_personality_set_string(personality, "HIDScrollAccelerationType",
                                "HIDTrackpadScrollAcceleration");
    pogo_personality_set_number(personality, "ApplePreferenceCapability", 2u);
    pogo_personality_set_string(personality, "ApplePreferenceIdentifier",
                                "com.apple.AppleMultitouchTrackpad");
    personality->setObject("TrackpadEmbedded", kOSBooleanTrue);
    personality->setObject("MTEventSource", kOSBooleanTrue);
    personality->setObject("BuildAMDAtStart", kOSBooleanTrue);
    personality->setObject("BuildAMDWithMTInit", kOSBooleanFalse);
    personality->setObject("SupportReportInfo", kOSBooleanFalse);
    personality->setObject("HIDServiceSupport", kOSBooleanFalse);
    personality->setObject("UnleashUnsupported", kOSBooleanTrue);
    personality->setObject("DoReportIntervalHack", kOSBooleanTrue);
    personality->setObject("HIDDisallowRemappingOfPrimaryClick", kOSBooleanTrue);

    /* DeviceUsagePairs = [{ DeviceUsagePage: 1, DeviceUsage: 2 }] */
    pogo_personality_set_number(usagePair, "DeviceUsagePage", 1u);
    pogo_personality_set_number(usagePair, "DeviceUsage", 2u);
    usagePairs->setObject(usagePair);
    personality->setObject("DeviceUsagePairs", usagePairs);


    /* Full official DefaultMultitouchProperties from AppleTopCaseDriverV2's
     * "Mac MTP MT - Mac14,6" personality: includes all 10 HIDAccelCurves and
     * 10 HIDScrollAccelCurves and the pointer/scroll acceleration tables.
     * Actuation/Force are disabled only for the missing Taptic motor. */
    {
        OSObject *parsed = OSUnserializeXML(kMacMtpDefaultMultitouchXml, nullptr);
        OSDictionary *decoded = parsed ? OSDynamicCast(OSDictionary, parsed) : nullptr;
        if (decoded) {
            decoded->retain();
            mp->release();
            mp = decoded;
        }
        if (parsed) parsed->release();
    }
    mp->setObject("ActuationSupported", kOSBooleanFalse);
    mp->setObject("ForceSupported", kOSBooleanFalse);
    mp->setObject("SupportsSilentClick", kOSBooleanFalse);
    /* Restore Apple's 400dpi scroll resolution and leave the official scroll
     * curve array untouched.  Keep only the tuned pointer curve and default
     * curve indices. */
    pogo_personality_set_number(mp, "HIDScrollResolution", 26214400u);
    pogo_personality_set_number(mp, "HIDScrollResolutionX", 26214400u);
    pogo_personality_set_number(mp, "HIDScrollResolutionY", 26214400u);
    pogo_personality_set_number(mp, "HIDScrollResolutionZ", 26214400u);
    pogo_personality_set_number(mp, "HIDTrackpadAcceleration", 45056u);
    pogo_personality_set_number(mp, "HIDTrackpadScrollAcceleration", 20480u);
    pogo_personality_set_number(personality, "HIDTrackpadAcceleration", 45056u);
    pogo_personality_set_number(personality, "HIDTrackpadScrollAcceleration", 20480u);
    {
        /* 2.5x pointer curve boost (degree roots in 16.16: L=2.5, P=sqrt(2.5),
         * C=cbrt(2.5), Q=sqrt(sqrt(2.5))). */
        OSArray *ptrCurves = pogo_make_scaled_curves(
            mp, "HIDAccelCurves", 163840u, 103622u, 88946u, 82407u);
        if (ptrCurves) {
            mp->setObject("UserPointerAccelCurvesKey", ptrCurves);
            personality->setObject("UserPointerAccelCurvesKey", ptrCurves);
            ptrCurves->release();
        }
        /* 3x scroll curve boost on top of the official 400dpi resolution
         * (degree-root multipliers for 3x, pointer curve unchanged). */
        OSArray *scrCurves = pogo_make_scaled_curves(
            mp, "HIDScrollAccelCurves", 196608u, 113512u, 94519u, 86250u);
        if (scrCurves) {
            mp->setObject("UserScrollAccelCurvesKey", scrCurves);
            personality->setObject("UserScrollAccelCurvesKey", scrCurves);
            scrCurves->release();
        }
    }
    personality->setObject("DefaultMultitouchProperties", mp);
    {
        OSDictionary *prefDef = OSDictionary::withCapacity(8);
        if (prefDef) {
            prefDef->setObject("Clicking", kOSBooleanTrue);
            prefDef->setObject("TrackpadScroll", kOSBooleanTrue);
            prefDef->setObject("TrackpadMomentumScroll", kOSBooleanTrue);
            prefDef->setObject("TrackpadRightClick", kOSBooleanTrue);
            prefDef->setObject("TrackpadPinch", kOSBooleanTrue);
            pogo_personality_set_number(prefDef, "TrackpadHorizScroll", 1u);
            pogo_personality_set_number(prefDef, "version", 12u);
            personality->setObject("ApplePreferencesDefaultPreferences", prefDef);
            prefDef->release();
        }
    }

    pogo_personality_set_string(
        pluginTypes, "0516B563-B15B-11DA-96EB-0014519758EF",
        "AppleMultitouchDriver.kext/Contents/PlugIns/MultitouchHID.plugin");
    personality->setObject("IOCFPlugInTypes", pluginTypes);
    array->setObject(personality);

    added = gIOCatalogue->addDrivers(array, true);
    personality->release();
    mp->release();
    usagePair->release();
    usagePairs->release();
    productIDs->release();
    pluginTypes->release();
    array->release();
    return added;
}

void load_native_trackpad_kext()
{
    if (gPogoNativeKextLoadAttempted) return;
    gPogoNativeKextLoadAttempted = true;
    const OSReturn multitouch = OSKext::loadKextWithIdentifier(
        "com.apple.driver.AppleMultitouchDriver", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    gPogoMultitouchKextLoadResult = (int)multitouch;
    const OSReturn topcase = OSKext::loadKextWithIdentifier(
        "com.apple.driver.AppleTopCaseHIDEventDriver", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    gPogoNativeKextLoadResult = (int)topcase;
    const OSReturn topcaseV2 = OSKext::loadKextWithIdentifier(
        "com.apple.driver.AppleTopCaseDriverV2", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    gPogoTrackpadPersonalityInstalled = pogo_install_trackpad_personality();
    TB710FU_LOG("pogo: multigesture load=0x%x topcase load=0x%x topcaseV2 load=0x%x personality=%u\n",
                (unsigned)multitouch, (unsigned)topcase, (unsigned)topcaseV2,
                gPogoTrackpadPersonalityInstalled ? 1u : 0u);
}

IOLock *gKeyboardLock = nullptr;
using tb710fu_keyboard::Report;
using KeySource = tb710fu_keyboard::Source;
tb710fu_keyboard::SharedKeyboard gKeyboardState = {};

// GPIO81 is permanently mapped once pogo_init succeeds. Only the Pogo worker
// arms this watch, after a detached read. Piggyback plug detection on the
// existing key poll while detached, without slowing the attached UART loop.
static uint32_t gPogoWatching;
static uint64_t gPogoSampleNs;

static void pogo_idle_wake()
{
    if (__atomic_exchange_n(&gPogoWatching, 0u, __ATOMIC_ACQ_REL))
        thread_wakeup(event_t(&gPogoWatching));
}

static void pogo_idle_poll(uint64_t now)
{
    if (!__atomic_load_n(&gPogoWatching, __ATOMIC_ACQUIRE)) return;
    const uint64_t last = __atomic_load_n(&gPogoSampleNs, __ATOMIC_RELAXED);
    if (last && now >= last && now - last < 30000000ull) return;
    const bool attached = (rd32(gPogoState.plugPin, 0x0004u) & 1u) == 0u;
    __atomic_store_n(&gPogoSampleNs, now, __ATOMIC_RELEASE);
    if (attached) pogo_idle_wake();
}

static void pogo_idle_wait(uint32_t epoch, uint64_t now)
{
    if (__atomic_load_n(&gKeyboardState.releasePending, __ATOMIC_ACQUIRE)) {
        IOSleep(25);
        return;
    }
    // A missing or stalled key worker must fall back to the old 50 ms poll.
    const uint64_t last = __atomic_load_n(&gPogoSampleNs, __ATOMIC_ACQUIRE);
    const bool healthy = __atomic_load_n(&gKeysReady, __ATOMIC_ACQUIRE) &&
                         last && now >= last && now - last <= 60000000ull;
    (void)__atomic_exchange_n(&gPogoWatching, 1u, __ATOMIC_ACQ_REL);
    if (assert_wait_timeout(event_t(&gPogoWatching), THREAD_UNINT, healthy ? 250u : 50u,
                            NSEC_PER_MSEC) == THREAD_WAITING) {
        // Recheck after enqueue, including a plug or release during registration.
        if (!__atomic_load_n(&gPogoWatching, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gStop, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&gPogoEnabled, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gPogoPadEpoch, __ATOMIC_ACQUIRE) != epoch ||
            __atomic_load_n(&gPogoLedResyncPending, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gKeyboardState.releasePending, __ATOMIC_ACQUIRE))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else
            (void)thread_block(THREAD_CONTINUE_NULL);
    }
    __atomic_store_n(&gPogoWatching, 0u, __ATOMIC_RELEASE);
}

bool keyboard_submit(KeySource source, const Report &report)
{
    if (!gKeyboardDevice || !gKeyboardVtableReady || !gKeyboardReport || !gBuf) return false;
    IOLock *lock = __atomic_load_n(&gKeyboardLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (fresh) {
            IOLock *expected = nullptr;
            if (__atomic_compare_exchange_n(&gKeyboardLock, &expected, fresh, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                lock = fresh;
            } else {
                IOLockFree(fresh);
                lock = expected;
            }
        }
    }
    if (!lock) return false;
    IOLockLock(lock);
    const bool sent = gKeyboardState.submit(source, report, [](const Report &bytes) {
        return submit_report(gKeyboardDevice, gBuf->keyboardVtable, gKeyboardReport,
                             bytes, sizeof(bytes)) == kIOReturnSuccess;
    });
    IOLockUnlock(lock);
    if (source != KeySource::Retry &&
        __atomic_load_n(&gKeyboardState.releasePending, __ATOMIC_ACQUIRE)) pogo_idle_wake();
    if (sent && source != KeySource::Retry) note_hid_interaction();
    return sent;
}

extern "C" unsigned native_legacy_vblank_hz(void) __attribute__((weak_import));
extern "C" uint32_t tb710fu_a750_busy_pct(void) __attribute__((weak_import));

tb_touch::History gTouchHistory = {};
tb_touch::Buttons gTrackpadButtons = {};
TbTouchPacing gTouchPacing = {};
TbTouchPacing gPointerPacing = {};
int gTouchHzOverride = 0; // 0=auto (60 Hz during 3D GPU load, <=120 Hz desktop), 30..240=fixed
struct sysctl_oid gTouchHzOid;

int touchHzControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    int val = __atomic_load_n(&gTouchHzOverride, __ATOMIC_RELAXED);
    const int err = sysctl_handle_int(oid, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && (val < 30 || val > 240)) return EINVAL;
    __atomic_store_n(&gTouchHzOverride, val, __ATOMIC_RELAXED);
    return 0;
}

void registerTouchHzSysctl(void)
{
    uint32_t parsed = 0u;
    if (PE_parse_boot_argn("tb710fu-touch-hz", &parsed, sizeof(parsed)) &&
        parsed >= 30u && parsed <= 240u) {
        __atomic_store_n(&gTouchHzOverride, static_cast<int>(parsed), __ATOMIC_RELAXED);
    }
    auto &oid = gTouchHzOid;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_touch_hz";
    oid.oid_handler = touchHzControl;
    oid.oid_fmt = "I";
    oid.oid_descr = "Continuous touch drag HID rate in Hz (0=auto: 60Hz 3D / 120Hz desktop)";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

inline uint64_t dynamic_touch_pace_ticks(void)
{
    const int overrideVal = __atomic_load_n(&gTouchHzOverride, __ATOMIC_RELAXED);
    unsigned paceHz = (overrideVal >= 30 && overrideVal <= 240) ? static_cast<unsigned>(overrideVal) : 0u;
    if (!paceHz) {
        // During active 3D rendering (smoothed GPU busy >= 15%), pace continuous
        // finger-drag HID reports at 60 Hz so macOS Catalyst AppKit/Gestures does
        // not run 2-3 redundant deserializations per game frame on main-thread;
        // desktop scrolling stays at up to 120 Hz and tap/lift remain 0-latency.
        if (tb710fu_a750_busy_pct && tb710fu_a750_busy_pct() >= 15u) {
            paceHz = 60u;
        } else {
            unsigned hz = native_legacy_vblank_hz ? native_legacy_vblank_hz() : 0u;
            if (hz < 30u || hz > 480u) hz = 120u;
            paceHz = (hz > 120u) ? 120u : hz;
        }
    }
    uint64_t ticks = 0u;
    nanoseconds_to_absolutetime(1000000000ull / paceHz, &ticks);
    return ticks;
}

tb_touch::Absolute gAbsolute = {};
uint32_t gPointerFailures = 0;

// Register only when requested. Merely attaching an absolute pointing
// device can make a pointer visible on otherwise touch-only desktops.
bool ensure_pointer()
{
    if (gPointerDevice && gPointerVtableReady && gPointerReport) return true;
    if (gPointerDevice || !gBuf) return false;
    if (!gPointerReport)
        gPointerReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_HID_POINTER_BYTES,
                                                               kIODirectionNone);
    if (!gPointerReport) return false;
    gPointerDevice = create_hid_device("TB710FU Pointer", 0x01u, 0x02u, 0x17EFu, 0x0003u,
                                       gBuf->pointerVtable, kHidPointer);
    if (!gPointerDevice) return false;
    if (!start_hid_device(gPointerDevice, "TB710FU Pointer")) {
        gPointerDevice->release();
        gPointerDevice = nullptr;
        return false;
    }
    gPointerReportSent = false;
    return gPointerVtableReady;
}

bool pointer_submit(tb_touch::PointerAction action, uint16_t x, uint16_t y)
{
    if (!gPointerReport || !gPointerVtableReady || !gPointerDevice || !gBuf) return false;
    const bool down = action == tb_touch::Press || action == tb_touch::Drag;
    const uint64_t pace = down ? dynamic_touch_pace_ticks() : 0;
    if (action == tb_touch::Drag && !gPointerPacing.due(mach_absolute_time(), pace))
        return false;
    uint8_t report[TB710FU_HID_POINTER_BYTES];
    const unsigned len = tb710fu_hid_pointer_report(down, x, y, report, sizeof(report));
    if (!len) return false;
    if (gPointerReportSent && !memcmp(report, gLastPointer, len)) return true;
    // Preserve the original move-before-click ordering for WindowServer.
    if (action == tb_touch::Press) IOSleep(1);
    if (submit_report(gPointerDevice, gBuf->pointerVtable, gPointerReport, report, len) !=
        kIOReturnSuccess) {
        __atomic_add_fetch(&gPointerFailures, 1u, __ATOMIC_RELAXED);
        return false;
    }
    if (down) gPointerPacing.sent(mach_absolute_time(), pace, action == tb_touch::Press);
    memcpy(gLastPointer, report, len);
    gPointerReportSent = true;
    __atomic_add_fetch(&gPointerReports, 1u, __ATOMIC_RELAXED);
    return true;
}

void touch_submit(const tb_touch::Frame &frame)
{
    if (!gTouchReport || !gTouchVtableReady || !gTouchDevice || !gBuf) return;
    if (!frame.count && !gTouchHistory.count && gTouchReportSent) return;
    gTouchHistory.publish(frame, [&frame](const tb710fu_hid_contact *contacts, unsigned slot,
                                    unsigned downCount, bool topologyChanged) {
        uint8_t report[TB710FU_HID_TOUCH_BYTES];
        const uint64_t submitNow = mach_absolute_time();
        const uint64_t paceTicks = dynamic_touch_pace_ticks();
        if (!topologyChanged && downCount && gTouchReportSent && !gTouchPacing.due(submitNow, paceTicks)) return false;

        const unsigned length = tb710fu_hid_touch_report(contacts, slot, report, sizeof(report));
        if (length == 0u) return false;
        if (gTouchReportSent && memcmp(report, gLastTouch, length) == 0) return true;
        if (submit_report(gTouchDevice, gBuf->touchVtable, gTouchReport, report, length) != kIOReturnSuccess) {
            const uint32_t failures = __atomic_add_fetch(&gTouchReportFailures, 1u, __ATOMIC_RELAXED);
            if (failures == 1u || failures % 100u == 0u) {
                TB710FU_LOG("touch: report rejected (%u)\n", failures);
            }
            return false;
        }
        if (downCount) __atomic_add_fetch(&gTouchActiveReports, 1u, __ATOMIC_RELAXED);
        if (topologyChanged) {
            unsigned direct = 0, key = 0, cancelled = 0;
            for (unsigned i = 0; i < downCount; ++i) {
                if (frame.keys & tb_touch::bit(contacts[i].id)) ++key;
                else ++direct;
            }
            for (unsigned i = downCount; i < slot; ++i)
                if (contacts[i].active == TB710FU_TOUCH_CANCELLED) ++cancelled;
            if (direct > __atomic_load_n(&gDirectPeak, __ATOMIC_RELAXED))
                __atomic_store_n(&gDirectPeak, direct, __ATOMIC_RELAXED);
            if (key > __atomic_load_n(&gKeyPeak, __ATOMIC_RELAXED))
                __atomic_store_n(&gKeyPeak, key, __ATOMIC_RELAXED);
            if (cancelled) __atomic_add_fetch(&gCancelled, cancelled, __ATOMIC_RELAXED);
        }
        gTouchPacing.sent(submitNow, paceTicks, topologyChanged);
        memcpy(gLastTouch, report, length);
        gTouchReportSent = true;
        return true;
    });
}

void touch_cancel_all()
{
    tb_touch::Frame frame = {};
    frame.cancelAll = true;
    touch_submit(frame);
}

bool trackpad_send(uint8_t buttons, int16_t dx, int16_t dy, int8_t scrollV, int8_t scrollH)
{
    uint8_t report[opd2515_touch::kTrackpadReportLen];
    if (!gTrackpadReport || !gTrackpadVtableReady || !gTrackpadDevice || !gBuf) return false;
    opd2515_touch::encodeTrackpadReport(buttons, dx, dy, scrollV, scrollH, report);
    if (submit_report(gTrackpadDevice, gBuf->trackpadVtable, gTrackpadReport,
                      report, sizeof(report)) == kIOReturnSuccess) return true;
    __atomic_add_fetch(&gTrackpadFailures, 1u, __ATOMIC_RELAXED);
    return false;
}

bool trackpad_release(uint8_t buttons, bool)
{
    if (!trackpad_send(buttons, 0, 0, 0, 0)) return false;
    __atomic_add_fetch(&gTrackpadReleases, 1u, __ATOMIC_RELAXED);
    return true;
}

void trackpad_submit(uint8_t buttons, int16_t dx, int16_t dy, int8_t scrollV, int8_t scrollH)
{
    if (buttons || dx || dy || scrollV || scrollH) note_hid_interaction();
    gTrackpadButtons.submit(buttons, [=](uint8_t state, bool motion) {
        if (!motion) return trackpad_release(state, false);
        return trackpad_send(state, dx, dy, scrollV, scrollH);
    });
}

void touch_notify_mode(uint32_t mode, uint32_t seq)
{
    if (gTouchCtrlDevice) {
        gTouchCtrlDevice->setProperty("Opd2515TouchMode", (unsigned long long)mode, 32);
        gTouchCtrlDevice->setProperty("Opd2515TouchModeSeq", (unsigned long long)seq, 32);
        gTouchCtrlDevice->messageClients(kIOMessageServicePropertyChange);
    }
    if (gTrackpadDevice) {
        gTrackpadDevice->setProperty("Opd2515TouchMode", (unsigned long long)mode, 32);
        gTrackpadDevice->setProperty("Opd2515TouchModeSeq", (unsigned long long)seq, 32);
        gTrackpadDevice->messageClients(kIOMessageServicePropertyChange);
    }
}

void touch_apply_config()
{
    if (!gBuf || !gTouchCfgLock ||
        __atomic_load_n(&gTouchCfgSeq, __ATOMIC_ACQUIRE) == gTouchAppliedCfgSeq) return;
    IOLockLock(gTouchCfgLock);
    const auto request = gBuf->requested;
    gTouchAppliedCfgSeq = __atomic_load_n(&gTouchCfgSeq, __ATOMIC_RELAXED);
    IOLockUnlock(gTouchCfgLock);

    const bool modeChanged = request.modeSeq != gTouchModeSeq;
    if (modeChanged && tb_touch::needsPointer(request.mode) && !ensure_pointer()) {
        // Keep a working input mode and make the fallback visible to report 6.
        // Do not overwrite an intervening request made during HID startup.
        IOLockLock(gTouchCfgLock);
        if (gBuf->requested.modeSeq == request.modeSeq) {
            gBuf->requested.mode = gTouchActiveMode;
            ++gBuf->requested.modeSeq;
            __atomic_add_fetch(&gTouchCfgSeq, 1u, __ATOMIC_RELEASE);
        }
        IOLockUnlock(gTouchCfgLock);
        TB710FU_LOG("touch: absolute pointer unavailable, retaining mode %u\n", gTouchActiveMode);
        return;
    }
    const bool rotated = request.cfg.displayRotation != gBuf->gesture.cfg.displayRotation;
    if (modeChanged || rotated) {
        gPenMotion.pressed_ns = 0;
        gAbsolute.release(false, pointer_submit);
        touch_cancel_all();
        opd2515_touch::resetGestureSession(gBuf->gesture);
        gBuf->routing.reset(true);
        trackpad_submit(0u, 0, 0, 0, 0);
    }
    gBuf->gesture.cfg = request.cfg;
    __atomic_store_n(&gSwapVolume, request.cfg.dynamicVolumeKeys &&
                     (request.cfg.displayRotation & 2u), __ATOMIC_RELEASE);
    if (rotated && gTouchCtrlDevice)
        gTouchCtrlDevice->setProperty("Opd2515DisplayRotation",
                                      (unsigned long long)(request.cfg.displayRotation & 3u), 32);
    if (!modeChanged) return;
    gTouchActiveMode = request.mode;
    gTouchModeSeq = request.modeSeq;
    __atomic_store_n(&gPublishedMode, (uint64_t(request.modeSeq) << 32) | request.mode, __ATOMIC_RELEASE);
    if (gKbdQueueLock && __atomic_load_n(&gKbdRunning, __ATOMIC_ACQUIRE)) {
        IOLockLock(gKbdQueueLock);
        gPendingMode = request.mode;
        gPendingModeSeq = request.modeSeq;
        IOLockWakeup(gKbdQueueLock, &gKbdQueue, true);
        IOLockUnlock(gKbdQueueLock);
    } else {
        touch_notify_mode(request.mode, request.modeSeq);
    }
    TB710FU_LOG("touch: mode %u seq=%u\n", request.mode, request.modeSeq);
}

void apply_gesture_output(const opd2515_touch::GestureOutput &go, uint64_t frameStart = 0)
{
    if (go.emitTrackpad) {
        trackpad_submit(go.buttons, go.relX, go.relY, go.scrollV, go.scrollH);
    }
    switch (go.keyAction) {
        case opd2515_touch::kGestKeyMissionControl:
            kbd_enqueue_tap(0x01u, 0x52u); /* Ctrl + Up */
            break;
        case opd2515_touch::kGestKeyAppExpose:
            kbd_enqueue_tap(0x01u, 0x51u); /* Ctrl + Down */
            break;
        case opd2515_touch::kGestKeySpaceLeft:
            kbd_enqueue_tap(0x01u, 0x50u); /* Ctrl + Left */
            break;
        case opd2515_touch::kGestKeySpaceRight:
            kbd_enqueue_tap(0x01u, 0x4fu); /* Ctrl + Right */
            break;
        case opd2515_touch::kGestKeyDockToggle:
            kbd_enqueue_tap(0x0cu, 0x07u); /* Cmd + Opt + D */
            break;
        case opd2515_touch::kGestKeyLookup:
            kbd_enqueue_tap(0x09u, 0x07u); /* Ctrl + Cmd + D */
            break;
        case opd2515_touch::kGestKeyZoomIn:
            kbd_enqueue_tap(0x08u, 0x2eu); /* Cmd + = */
            break;
        case opd2515_touch::kGestKeyZoomOut:
            kbd_enqueue_tap(0x08u, 0x2du); /* Cmd + - */
            break;
        case opd2515_touch::kGestKeyNavBack:
            kbd_enqueue_tap(0x08u, 0x2fu); /* Cmd + [ */
            break;
        case opd2515_touch::kGestKeyNavForward:
            kbd_enqueue_tap(0x08u, 0x30u); /* Cmd + ] */
            break;
        case opd2515_touch::kGestKeyNotifCenter:
        case opd2515_touch::kGestKeyShowDesktop:
        case opd2515_touch::kGestKeyLaunchpad:
        case opd2515_touch::kGestKeyToggleKeyboard:
        case opd2515_touch::kGestKeyControlCenter:
            kbd_enqueue_event(KbdAction::Gesture, (uint8_t)go.keyAction, 0u);
            break;
        case opd2515_touch::kGestKeySwitchAppNext:
            kbd_enqueue_tap(0x08u, 0x2bu); /* Cmd + Tab */
            break;
        case opd2515_touch::kGestKeySwitchAppPrev:
            kbd_enqueue_tap(0x0au, 0x2bu); /* Shift + Cmd + Tab */
            break;
        case opd2515_touch::kGestKeyScreenshot:
            kbd_enqueue_tap(0x0au, 0x21u); /* Shift + Cmd + 4 */
            break;
        case opd2515_touch::kGestKeyUndo:
            kbd_enqueue_tap(0x08u, 0x1du); /* Cmd + Z */
            break;
        case opd2515_touch::kGestKeyRedo:
            kbd_enqueue_tap(0x0au, 0x1du); /* Shift + Cmd + Z */
            break;
        case opd2515_touch::kGestKeyCopy:
            kbd_enqueue_tap(0x08u, 0x06u); /* Cmd + C */
            break;
        case opd2515_touch::kGestKeyPaste:
            kbd_enqueue_tap(0x08u, 0x19u); /* Cmd + V */
            break;
        case opd2515_touch::kGestKeySmartZoom: {
            if (gBuf && gBuf->gesture.cfg.enableTwoFingerRightClick) {
                kbd_enqueue_tap(0x00u, 0x29u); /* Esc */
            }
            const uint32_t z = __atomic_exchange_n(
                &gTouchSmartZoomed,
                __atomic_load_n(&gTouchSmartZoomed, __ATOMIC_RELAXED) ? 0u : 1u,
                __ATOMIC_ACQ_REL);
            if (z == 0u) {
                kbd_enqueue_tap(0x08u, 0x2eu);
                kbd_enqueue_tap(0x08u, 0x2eu);
            } else {
                kbd_enqueue_tap(0x08u, 0x27u);
            }
            break;
        }
        case opd2515_touch::kGestKeyToggleMode: {
            if (!gTouchCfgLock || !gBuf) break;
            IOLockLock(gTouchCfgLock);
            const uint32_t before = gTouchModeSeq;
            const bool toggled = gBuf->requested.toggle(before);
            if (toggled)
                __atomic_add_fetch(&gTouchCfgSeq, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(gTouchCfgLock);
            touch_apply_config();
            if (toggled && frameStart && gTouchModeSeq == before + 1u) {
                // Time the final frame on the worker. This excludes scanning, the
                // inter-tap interval, WindowServer and UI notification delivery.
                __atomic_store_n(&gTouchSwitchUs, uint32_t((now_ns() - frameStart) / 1000u), __ATOMIC_RELAXED);
                __atomic_add_fetch(&gTouchHotSwitches, 1u, __ATOMIC_RELAXED);
            }
            break;
        }
        default:
            break;
    }
}

// Only this worker submits to the virtual keyboard. Never merge releases with
// Pogo reports, even when the panel closes, times out or fails to submit.
bool virtualSubmit(const uint8_t *report, unsigned length)
{
    if (!gVirtualKeyboardReport || !gVirtualKeyboardDevice || !gBuf) return false;
    return submit_report(gVirtualKeyboardDevice, gBuf->virtualKeyboardVtable,
                         gVirtualKeyboardReport, report, length) == kIOReturnSuccess;
}

void kbd_inject_thread_entry(void *, wait_result_t)
{
    using namespace opd2515_kbd;
    tb710fu_vk::Delivery delivery = {};
    auto &state = delivery.state;
    auto publishState = [&]() {
        delivery.publish(virtualSubmit);
        __atomic_store_n(&gKbdActivePacked, delivery.accepted, __ATOMIC_RELEASE);
    };
    for (;;) {
        KbdInjectItem item = {};
        uint32_t mode = 0, modeSeq = 0;
        bool reset = false, stopping = false, have = false;
        IOLockLock(gKbdQueueLock);
        for (;;) {
            const uint64_t now = now_ns() / 1000000ull;
            stopping = __atomic_load_n(&gStop, __ATOMIC_ACQUIRE) != 0;
            const bool expired = kbdWatchdogCheckTimeout(state, now);
            if (expired || (gKbdRectDeadlineMs && now >= gKbdRectDeadlineMs)) kbd_clear_rects_locked();
            reset = expired || gKbdReset || stopping;
            gKbdReset = false;
            if (reset) break;
            if (gPendingMode) {
                mode = gPendingMode;
                modeSeq = gPendingModeSeq;
                gPendingMode = 0;
                break;
            }
            if ((have = delivery.next(gKbdQueue, item))) break;

            unsigned delay = delivery.blocked() ? 100u : 0u;
            if (state.hasActiveInput) {
                const unsigned ms = tb710fu_vk::waitMs(now, state.lastStateMs + kKbdWatchdogTimeoutMs);
                if (!delay || ms < delay) delay = ms;
            }
            if (gKbdRectDeadlineMs) {
                const unsigned ms = tb710fu_vk::waitMs(now, gKbdRectDeadlineMs);
                if (!delay || ms < delay) delay = ms;
            }
            if (!delay) {
                IOLockSleep(gKbdQueueLock, &gKbdQueue, THREAD_UNINT);
            } else {
                uint64_t deadline = 0;
                clock_interval_to_deadline(delay, kMillisecondScale, &deadline);
                IOLockSleepDeadline(gKbdQueueLock, &gKbdQueue, deadline, THREAD_UNINT);
                if ((delivery.blocked()) && !gKbdReset && !gStop) break;
            }
        }
        IOLockUnlock(gKbdQueueLock);
        if (reset) {
            kbdWatchdogOnClear(state);
            if (gVirtualKeyboardReport) publishState();
            if (delivery.releaseConsumer) delivery.clearConsumer(virtualSubmit);
            if (stopping) break;
            continue;
        }
        if (delivery.releaseConsumer) delivery.clearConsumer(virtualSubmit);
        if (delivery.releaseKeys) publishState();
        if (mode) touch_notify_mode(mode, modeSeq);
        if (!have) continue;
        // Sleep can clear a queue after a pop. Check again just before
        // dispatch. Do not hold this lock across IOHID or a tap delay.
        const bool chord = item.type == tb710fu_vk::AccessibilityChord::event;
        if ((chord || item.type == KbdAction::Tap) && !delivery.mayTap()) continue;
        if (chord && tb710fu_backlight_is_off()) continue;
        IOLockLock(gKbdQueueLock);
        const bool parked = gKbdSleeping || gKbdReset || (chord && gKbdQueue.count) ||
                            __atomic_load_n(&gStop, __ATOMIC_ACQUIRE);
        IOLockUnlock(gKbdQueueLock);
        if (parked) continue;
        if (item.type == KbdAction::Tap || chord) {
            note_hid_interaction();
            uint8_t keys[6] = {static_cast<uint8_t>(item.usage)};
            uint8_t down[9];
            tb710fu_vk::keyReport(item.mods, keys, down);
            if (virtualSubmit(down, sizeof down)) IOSleep(12);
            // A tap can only start from idle, so sleep during the pulse
            // can never restore a previous shortcut or a held screen key.
            kbdWatchdogOnClear(state);
            publishState();
            IOSleep(10);
        } else if (item.type == KbdAction::ConsumerTap) {
            note_hid_interaction();
            uint8_t down[3];
            tb710fu_vk::consumerReport(item.usage, down);
            if (virtualSubmit(down, sizeof down)) IOSleep(12);
            delivery.clearConsumer(virtualSubmit);
        } else if (item.type == KbdAction::SetKeys) {
            const bool changed = item.mods != state.activeMods || memcmp(item.keys, state.activeKeys, 6u);
            kbdWatchdogOnKeyState(state, item.mods, item.keys, now_ns() / 1000000ull);
            if (changed) { note_hid_interaction(); publishState(); }
        } else if (item.type == KbdAction::Clear) {
            kbdWatchdogOnClear(state);
            publishState();
        } else if (item.type == KbdAction::Gesture) {
            const uint32_t aseq = __atomic_add_fetch(&gTouchActionSeq, 1u, __ATOMIC_ACQ_REL);
            if (gTouchCtrlDevice) {
                gTouchCtrlDevice->setProperty("Opd2515GestureAction", (unsigned long long)item.mods, 32);
                gTouchCtrlDevice->setProperty("Opd2515GestureActionSeq", (unsigned long long)aseq, 32);
                gTouchCtrlDevice->messageClients(kIOMessageServicePropertyChange);
            }
        }
    }
    __atomic_store_n(&gKbdRunning, false, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void touch_dispatch_frame(const struct tb710fu_track_point *points, int clampedCount)
{
    if (!gBuf) return;
    const uint64_t start = now_ns();
    const auto frame = gBuf->routing.route(
        gBuf->gesture, gTouchActiveMode, uint32_t(start / 1000000ull),
        points, clampedCount > 0 ? unsigned(clampedCount) : 0u,
        opd2515_kbd::unpackDirectRect(__atomic_load_n(&gKbdDirectRectPacked, __ATOMIC_ACQUIRE)),
        opd2515_kbd::unpackDirectRect(__atomic_load_n(&gKbdDirectRect2Packed, __ATOMIC_ACQUIRE)));
    touch_submit(frame);
    if (tb_touch::needsPointer(gTouchActiveMode))
        gAbsolute.update(frame.cursor, pointer_submit);
    apply_gesture_output(frame.gesture, start);
}

enum class TouchRepair : uint32_t { AfterScanout = 1, MissingInfo, Handshake, Watchdog, Retry };

static bool touchCycleLit(uint32_t ticket)
{
    return !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) && !tb710fu_backlight_is_off() &&
           gTouchResume.ticket() == ticket;
}

// Only the touch worker issues SPI commands. The blocking WillSleep callback
// invalidates its ticket and drains the bus before DCS off. Check ownership
// inside the guard and release it before any HID or power-management call.
struct TouchBusGuard {
    TouchBusGuard() { if (gTouchFwLock) IOLockLock(gTouchFwLock); }
    ~TouchBusGuard() { if (gTouchFwLock) IOLockUnlock(gTouchFwLock); }
    TouchBusGuard(const TouchBusGuard &) = delete;
    TouchBusGuard &operator=(const TouchBusGuard &) = delete;
};

static bool readTouchPacket(uint32_t ticket, uint8_t *report, size_t length)
{
    TouchBusGuard guard;
    if (gTouchResume.ticket() != ticket) return false;
    if (tb710fu_nvt_read(&gChip, gChip.event_buf, report, length) == TB710FU_NVT_OK) return true;
    if (!gUseGpioSpi) (void)tb710fu_geni_recover(&gGeni);
    return false;
}

static void recordTouchStartup(int rc, uint8_t reset, const tb710fu_nvt_fw_info &info)
{
    if (rc == TB710FU_NVT_OK) {
        __atomic_store_n(&gTouchFwVer, (uint32_t)info.fw_ver, __ATOMIC_RELAXED);
        __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gTouchWake.ok, 1u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&gTouchWake.page, gChip.event_buf, __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchWake.reset, uint32_t(reset), __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchWake.rc, rc, __ATOMIC_RELEASE);
}

static int reloadTouchFirmware(TouchRepair cause, bool &released)
{
    const uint64_t start = now_ns();
    const bool hasFw = gTouchFw && gTouchFwBytes;
    __atomic_add_fetch(&gTouchWake.loads, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchWake.cause, uint32_t(cause), __ATOMIC_RELAXED);
    if (!gUseGpioSpi) (void)tb710fu_geni_recover(&gGeni);
    struct tb710fu_nvt_dl_diag diag{};
    struct tb710fu_nvt_fw_info info{};
    uint8_t reset = 0;
    int rc;
    if (hasFw) {
        rc = tb710fu_nvt_download_firmware(&gChip, gTouchFw, gTouchFwBytes, &diag);
        // Stage 8 selects the event page at INIT. Allow the baseline to
        // start before the first support command or touch report.
        released = rc == TB710FU_NVT_OK || diag.stage == 8u;
    } else {
        // Existing fallback for an explicit fault without an addon image.
        rc = tb710fu_nvt_bootloader_reset(&gChip);
        if (rc == TB710FU_NVT_OK) {
            rc = tb710fu_nvt_write_byte(&gChip, TB710FU_NVT_BOOT_RDY, 1u);
            IOSleep(35);
        }
        released = rc == TB710FU_NVT_OK;
    }
    if (rc == TB710FU_NVT_OK) rc = tb710fu_nvt_wait_rek(&gChip, &reset, &info, 51u);
    __atomic_store_n(&gTouchWake.stage, uint32_t(diag.stage), __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchWake.attempt, uint32_t(diag.attempt), __ATOMIC_RELAXED);
    __atomic_store_n(&gTouchWake.ms, uint32_t((now_ns() - start) / 1000000ull), __ATOMIC_RELAXED);
    recordTouchStartup(rc, reset, info);
    TB710FU_LOG("touch: %s fw reload rc=%d ok=%d has_fw=%u stage=%u buf=0x%06x rst=%02x\n",
                cause == TouchRepair::AfterScanout ? "scanout" : cause == TouchRepair::MissingInfo ? "resume" :
                cause == TouchRepair::Handshake ? "0x77" : cause == TouchRepair::Watchdog ? "watchdog" : "retry",
                rc, rc == TB710FU_NVT_OK, hasFw ? 1u : 0u, diag.stage, gChip.event_buf, reset);
    return rc;
}

void touch_loop(void)
{
    unsigned frames = 0u;
    unsigned errors = 0u;
    bool firstContactLogged = false;
    bool firstRawLogged = false;
    uint8_t reportBuf[TB710FU_NVT_POINT_REPORT_BYTES];
    uint64_t warmPollTicks = 0, lastContact = 0;
    uint64_t recoveryCooldownTicks = 0, lastRecoveryMach = 0;
    tb710fu_nvt_fault_run faults{};
    uint32_t handledStops = 0u;
    bool fwBlocked = false, fwReleased = false, retryWake = false;
    uint32_t dtwCycle = 0;
    bool dtwDown = false;
    uint64_t dtwDownNs = 0u;
    uint16_t dtwDownX = 0u, dtwDownY = 0u;
    bool dtwHaveFirst = false;
    uint64_t dtwFirstUpNs = 0u;
    uint16_t dtwFirstX = 0u, dtwFirstY = 0u;
    nanoseconds_to_absolutetime(250000000ull, &warmPollTicks);
    nanoseconds_to_absolutetime(2000000000ull, &recoveryCooldownTicks);

    auto &penCmd = gPenCommand;
    bool hadFingers = false;
    uint64_t penLastNs = 0, penDetectNs = 0;
    uint32_t darkTicket = 0;
    bool displayOff = false;
    auto pollSleep = [&](unsigned ms, const uint32_t *wakeGen = nullptr, bool justBlanked = false) {
        const uint64_t activeNs = gPenActive && !gPenReleasePending ? penLastNs : 0;
        if (activeNs || penCmd.pending)
            ms = tb710fu_nvt_pen_wait_ms(&penCmd, activeNs, now_ns(), ms);
        if (penDetectNs) ms = tb710fu_nvt_pen_acquire_ms(penDetectNs, now_ns(), ms);
        if (!ms) return;
        if (wakeGen) touch_wait_next_frame(ms, *wakeGen);
        else if (displayOff || justBlanked) touch_wait_dark(ms, darkTicket);
        else IOSleep(ms);
    };
    tb_touch::PenPalmGuard palm = {};
    auto endTouchSession = [&] {
        pen_leave();
        penLastNs = 0;
        palm = {};
        penDetectNs = 0;
        gPenMotion.pressed_ns = 0;
        hadFingers = false;
        lastContact = 0;
        faults = {};
        gAbsolute.release(false, pointer_submit);
        if (gTouchHistory.count != 0u) {
            touch_cancel_all();
        }
        if (gTrackpadButtons.held) trackpad_submit(0, 0, 0, 0, 0);
        if (gBuf) {
            opd2515_touch::resetGestureSession(gBuf->gesture);
            gBuf->routing.reset(false);
        }
    };
    auto recoverTouchController = [&](uint32_t ticket, TouchRepair cause) -> bool {
        if (!gTouchFwLock || !touchCycleLit(ticket)) return false;
        const bool pending = Tb710fuTouchResume::phase(ticket) == Tb710fuTouchResume::Pending;
        if (!pending) endTouchSession();
        TouchBusGuard guard;
        if (!touchCycleLit(ticket) || (pending && !gTouchResume.consume(ticket))) return false;
        penCmd = {};
        gPenPairActiveUntilNs = 0;
        publish_pen_command(-1, 0, TB710FU_NVT_ERR_FW, false);
        __atomic_store_n(&gPenProAck, -1, __ATOMIC_RELEASE);
        __atomic_store_n(&gPenLastCmdRc, TB710FU_NVT_ERR_FW, __ATOMIC_RELEASE);
        __atomic_store_n(&gPenCmdPending, 0u, __ATOMIC_RELEASE);
        const int rc = reloadTouchFirmware(cause, fwReleased);
        lastRecoveryMach = mach_absolute_time();
        fwBlocked = rc != TB710FU_NVT_OK;
        retryWake = fwBlocked && cause != TouchRepair::Retry;
        return true; // The transaction ran. Its result is separate from ownership.
    };
    while (!gStop) {
        const uint32_t touchTicket = gTouchResume.ticket();
        // A dark -> dark transition can skip the entire parked interval.
        // Do not join taps from opposite sides of a sleep or cancellation.
        if (dtwCycle != Tb710fuTouchResume::running(touchTicket)) {
            dtwCycle = Tb710fuTouchResume::running(touchTicket);
            dtwDown = dtwHaveFirst = false;
            faults = {};
            // A pre-sleep ACK deadline cannot govern a dark pending wake.
            if (penCmd.pending) {
                penCmd = {};
                publish_pen_command(-1, 0, TB710FU_NVT_ERR_STATE, false);
                __atomic_store_n(&gPenCmdPending, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
            }
        }
        if (Tb710fuTouchResume::parked(touchTicket)) {
            // Wait for a successful display resume, including a later key
            // retry. Register before rechecking to cover a racing completion.
            if (assert_wait_timeout(event_t(&gTouchResume), THREAD_UNINT, 500, NSEC_PER_MSEC) == THREAD_WAITING) {
                if (gTouchResume.ticket() != touchTicket) clear_wait(current_thread(), THREAD_AWAKENED);
                else (void)thread_block(THREAD_CONTINUE_NULL);
            }
            continue;
        }
        const bool touchPending = Tb710fuTouchResume::phase(touchTicket) == Tb710fuTouchResume::Pending;
        if (!touchPending && !fwBlocked) {
            if (pen_needs_service()) {
                TouchBusGuard guard;
                if (gTouchResume.ticket() != touchTicket) continue;
                service_pen_pairing();
            } else if (gTouchResume.ticket() != touchTicket) {
                continue;
            }
        }
        if (gTrackpadButtons.release) gTrackpadButtons.flush(trackpad_release);
        if (gAbsolute.pending) gAbsolute.release(gAbsolute.wait, pointer_submit);
        touch_apply_config();
        const uint32_t panelTicket = __atomic_load_n(&gDarkTouchEvent, __ATOMIC_ACQUIRE);
        if (panelTicket != darkTicket) {
            // Even a fast off/on/off or disable/enable invalidates tap one.
            dtwDown = dtwHaveFirst = false;
            darkTicket = panelTicket;
        }
        if (penDetectNs && !tb710fu_pen_get()) penDetectNs = 0;
        if (gPenReleasePending || (gPenActive && !tb710fu_pen_get())) {
            gPenMotion.pressed_ns = 0;
            pen_leave();
        } else if (gPenActive && now_ns() - penLastNs >= TB710FU_NVT_PEN_TAIL_NS) {
            __atomic_add_fetch(&gPenTailReleases, 1u, __ATOMIC_RELAXED);
            pen_leave();
        }
        if (tb710fu_backlight_is_off()) {
            __atomic_store_n(&gPenProUntilNs, 0ull, __ATOMIC_RELEASE);
            gPenMotion.pressed_ns = 0;
            pen_leave();
            penLastNs = 0;
            palm = {};
            penDetectNs = 0;
            faults = {};
            hadFingers = false;
            if (!displayOff && gBuf) {
                opd2515_touch::resetGestureSession(gBuf->gesture);
                gBuf->routing.reset(false);
                trackpad_submit(0, 0, 0, 0, 0);
            }
            displayOff = true;
            gAbsolute.release(false, pointer_submit);
            if (gTouchHistory.count != 0u) {
                touch_cancel_all();
            }
            lastContact = 0;
            if (fwBlocked || !touch_dark_gesture_valid(darkTicket)) {
                dtwDown = false;
                dtwHaveFirst = false;
                pollSleep(gPenReleasePending ? 20 : 500);
                continue;
            }
            struct tb710fu_nvt_point dtwPts[TB710FU_NVT_MAX_CONTACTS];
            if (gTouchResume.ticket() != touchTicket) continue;
            if (!readTouchPacket(touchTicket, reportBuf, sizeof(reportBuf))) {
                if (gTouchResume.ticket() != touchTicket) continue;
                dtwDown = false;
                dtwHaveFirst = false;
                pollSleep(40);
                continue;
            }
            // A cover or policy edge during the SPI read revokes this sample.
            if (!touch_dark_gesture_valid(darkTicket)) {
                dtwDown = dtwHaveFirst = false;
                continue;
            }
            // A DPR notification is neither a coordinate nor a lift. The
            // controller may have left the other contact slots unchanged.
            if (tb710fu_nvt_pen_notification(reportBuf, sizeof(reportBuf))) {
                pollSleep(10);
                continue;
            }
            const int dtwCount = tb710fu_nvt_decode_points(reportBuf, sizeof(reportBuf),
                                                           TB710FU_PANEL_WIDTH, TB710FU_PANEL_HEIGHT,
                                                           dtwPts, TB710FU_NVT_MAX_CONTACTS);
            const uint64_t tNow = now_ns();
            if (gTouchResume.ticket() != touchTicket) continue;
            if (dtwCount == 1) {
                if (!dtwDown) {
                    dtwDown = true;
                    dtwDownNs = tNow;
                    dtwDownX = dtwPts[0].x;
                    dtwDownY = dtwPts[0].y;
                } else if (dtwDownNs != 0u) {
                    const uint32_t dx = dtwPts[0].x > dtwDownX ? (dtwPts[0].x - dtwDownX) : (dtwDownX - dtwPts[0].x);
                    const uint32_t dy = dtwPts[0].y > dtwDownY ? (dtwPts[0].y - dtwDownY) : (dtwDownY - dtwPts[0].y);
                    if (dx > 160u || dy > 160u) {
                        dtwDownNs = 0u;
                    }
                }
            } else if (dtwCount > 1) {
                dtwDown = false;
                dtwDownNs = 0u;
                dtwHaveFirst = false;
            } else if (dtwCount == 0) {
                if (dtwDown) {
                    dtwDown = false;
                    if (dtwDownNs != 0u && tNow >= dtwDownNs && (tNow - dtwDownNs) <= 280000000ull) {
                        bool secondMatch = false;
                        if (dtwHaveFirst && tNow >= dtwFirstUpNs && (tNow - dtwFirstUpNs) <= 450000000ull) {
                            const uint32_t dx = dtwDownX > dtwFirstX ? (dtwDownX - dtwFirstX) : (dtwFirstX - dtwDownX);
                            const uint32_t dy = dtwDownY > dtwFirstY ? (dtwDownY - dtwFirstY) : (dtwFirstY - dtwDownY);
                            if (dx <= 240u && dy <= 240u) {
                                secondMatch = true;
                            }
                        }
                        if (secondMatch) {
                            dtwHaveFirst = false;
                            if (!touch_dark_gesture_valid(darkTicket)) continue;
                            gAbsolute.wait = true;
                            if (tb710fu_backlight_power(true)) {
                                const uint32_t wakes = __atomic_add_fetch(&gDtwWakes, 1u, __ATOMIC_RELAXED);
                                TB710FU_LOG("touch: double-tap wake at (%u,%u) wakes=%u\n",
                                            (unsigned)dtwDownX, (unsigned)dtwDownY, wakes);
                            }
                            // Still let the system recover if a physical LED write failed.
                            if (IOPMrootDomain *root = ::IOService::getPMRootDomain()) {
                                root->requestUserActive(gKeysDevice, "DoubleTap");
                            }
                        } else {
                            dtwHaveFirst = true;
                            dtwFirstUpNs = tNow;
                            dtwFirstX = dtwDownX;
                            dtwFirstY = dtwDownY;
                        }
                    } else {
                        dtwHaveFirst = false;
                    }
                } else if (dtwHaveFirst && tNow >= dtwFirstUpNs && (tNow - dtwFirstUpNs) > 450000000ull) {
                    dtwHaveFirst = false;
                }
            }
            pollSleep((dtwDown || dtwHaveFirst) ? 20 : 45);
            continue;
        }
        if (displayOff) __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
        displayOff = false;
        dtwDown = false;
        dtwHaveFirst = false;
        const uint32_t irqGenBefore = __atomic_load_n(&gTouchIrqWakeGen, __ATOMIC_ACQUIRE);
        // Leave the wake pending while the panel is dark, including double-tap polling.
        if (gTouchResume.ticket() != touchTicket) continue;
        if (touchPending) {
            // A short sleep may never run the dark branch of this loop.
            // Reset ownership before an old contact ID can be reused.
            endTouchSession();
            __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
            // Allow NT36532 TDDI clocks to settle after DCS 0x29 / INTF resume.
            // Static firmware metadata and a command ACK do not prove that
            // the digitizer is scanning after its timing source was stopped.
            IOSleep(35);
            if (!touchCycleLit(touchTicket)) continue;
            const uint32_t stops = tb710fu_gop_scanout_stops ? tb710fu_gop_scanout_stops() : 0u;
            const uint32_t altBuf = (gChip.event_buf == TB710FU_NVT_EVENT_BUF_E)
                                        ? TB710FU_NVT_EVENT_BUF
                                        : TB710FU_NVT_EVENT_BUF_E;
            const bool reinit = stops != handledStops && gTouchFw && gTouchFwBytes;
            bool alive, alternate = false, repair;
            auto prefix = TB710FU_NVT_UNREAD;
            {
                TouchBusGuard guard;
                if (!touchCycleLit(touchTicket)) continue;
                struct tb710fu_nvt_fw_info fwCheck{};
                alive = tb710fu_nvt_read_fw_info(&gChip, gChip.event_buf, &fwCheck) == TB710FU_NVT_OK;
                if (!alive && touchCycleLit(touchTicket))
                    alternate = tb710fu_nvt_read_fw_info(&gChip, altBuf, &fwCheck) == TB710FU_NVT_OK;
                if (!touchCycleLit(touchTicket)) continue;
                // Classify the pre-reset prefix without reporting coordinates.
                repair = gTouchFwLock && (reinit || fwBlocked || (!alive && !alternate));
                if (repair) {
                    uint8_t status[6] = {};
                    if (tb710fu_nvt_read(&gChip, alternate ? altBuf : gChip.event_buf,
                                          status, sizeof(status)) == TB710FU_NVT_OK)
                        prefix = tb710fu_nvt_prefix_kind(status, sizeof(status));
                }
            }
            if (repair) {
                const auto cause = reinit ? TouchRepair::AfterScanout :
                                   fwBlocked ? TouchRepair::Retry : TouchRepair::MissingInfo;
                if (recoverTouchController(touchTicket, cause)) {
                    handledStops = stops;
                    __atomic_store_n(&gTouchWake.stops, stops, __ATOMIC_RELAXED);
                    __atomic_store_n(&gTouchWake.info, alive ? 1u : alternate ? 2u : 0u, __ATOMIC_RELAXED);
                    __atomic_store_n(&gTouchWake.prefix, uint32_t(prefix), __ATOMIC_RELAXED);
                }
                continue;
            }
            if (!touchCycleLit(touchTicket) || !gTouchResume.consume(touchTicket)) continue;
            if (alternate) gChip.event_buf = altBuf;
        }
        const uint32_t runningTicket = Tb710fuTouchResume::running(touchTicket);
        if (!touchCycleLit(runningTicket)) continue;
        if (fwBlocked) {
            // Partial SRAM can still look like a down. Admit neither contacts
            // nor pen commands until the new firmware has actually started.
            const uint64_t now = mach_absolute_time();
            if (now >= lastRecoveryMach && now - lastRecoveryMach < recoveryCooldownTicks) {
                pollSleep(gPenReleasePending ? 20 : 100);
                continue;
            }
            if (fwReleased) {
                TouchBusGuard guard;
                if (touchCycleLit(runningTicket)) {
                    if (!gUseGpioSpi) (void)tb710fu_geni_recover(&gGeni);
                    struct tb710fu_nvt_fw_info info{};
                    uint8_t reset = 0;
                    if (tb710fu_nvt_wait_rek(&gChip, &reset, &info, 1u) == TB710FU_NVT_OK) {
                        recordTouchStartup(TB710FU_NVT_OK, reset, info);
                        fwBlocked = retryWake = false;
                    }
                }
            }
            // One delayed re-download. A late startup only needs the check
            // above. Further writes require a new display resume.
            if (retryWake) (void)recoverTouchController(runningTicket, TouchRepair::Retry);
            else if (fwBlocked) pollSleep(gPenReleasePending ? 20 : 500);
            continue;
        }
        struct tb710fu_nvt_point rawPoints[TB710FU_NVT_MAX_CONTACTS];
        struct tb710fu_track_point points[TB710FU_TRACK_SLOTS];
        int count;
        int i;

        if (!readTouchPacket(runningTicket, reportBuf, sizeof(reportBuf))) {
            if (!touchCycleLit(runningTicket)) continue;
            faults = {};
            errors++;
            __atomic_store_n(&gTouchErrors, errors, __ATOMIC_RELAXED);
            if (errors == 1u || (errors % 100u) == 0u)
                TB710FU_LOG("touch: point report read failed (%u)\n", errors);
            pollSleep(20);
            continue;
        }
        if (!touchCycleLit(runningTicket)) continue;
        if (!firstRawLogged) {
            bool allSame = true;
            for (unsigned k = 1u; k < 6u; ++k) {
                if (reportBuf[k] != reportBuf[0]) { allSame = false; break; }
            }
            if (!(allSame && (reportBuf[0] == 0x00u || reportBuf[0] == 0xFFu || reportBuf[0] == 0x77u))) {
                firstRawLogged = true;
                TB710FU_LOG("touch: first non-idle pkt: %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x\n",
                            reportBuf[0], reportBuf[1], reportBuf[2], reportBuf[3], reportBuf[4], reportBuf[5],
                            reportBuf[6], reportBuf[7], reportBuf[8], reportBuf[9], reportBuf[10], reportBuf[11]);
            }
        }
        const int modeEvent = tb710fu_nvt_pen_notification(reportBuf, sizeof(reportBuf)) ? reportBuf[2] : -1;
        if (modeEvent >= 0) {
            faults = {};
            if (!modeEvent) pen_leave();
            // DETECT / ENTER / LEAVE are notifications, never point reports.
            // Skip the entire report as the same-board NT36XXX driver does.
            if (modeEvent <= 2) {
                __atomic_store_n(&gPenModeEvent, modeEvent, __ATOMIC_RELAXED);
                __atomic_add_fetch(&gPenModeFrames, 1u, __ATOMIC_RELAXED);
            } else {
                __atomic_add_fetch(&gPenInvalid, 1u, __ATOMIC_RELAXED);
            }
            // An intervening metadata page must not restore the 16 ms idle
            // interval before the first tip sample. LEAVE cancels acquisition.
            penDetectNs = (modeEvent == 1 || modeEvent == 2) && tb710fu_pen_get()
                            ? now_ns() : 0;
            pollSleep((gPenActive || modeEvent <= 2) ? 2u : 8u);
            continue;
        }
        count = tb710fu_nvt_decode_points(reportBuf, sizeof(reportBuf),
                                          TB710FU_PANEL_WIDTH, TB710FU_PANEL_HEIGHT,
                                          rawPoints, TB710FU_NVT_MAX_CONTACTS);
        if (count == TB710FU_NVT_ERR_FRAME) {
            const auto kind = tb710fu_nvt_prefix_kind(reportBuf, sizeof(reportBuf));
            if (kind == TB710FU_NVT_WATCHDOG) {
                errors++;
                __atomic_store_n(&gTouchErrors, errors, __ATOMIC_RELAXED);
            }
            if (tb710fu_nvt_recovery_due(&faults, kind)) {
                const uint64_t now = mach_absolute_time();
                if (lastRecoveryMach == 0u || now < lastRecoveryMach ||
                    (now - lastRecoveryMach) >= recoveryCooldownTicks) {
                    if (recoverTouchController(runningTicket, kind == TB710FU_NVT_HANDSHAKE ?
                                               TouchRepair::Handshake : TouchRepair::Watchdog)) continue;
                }
            }
            pollSleep(kind == TB710FU_NVT_HANDSHAKE ? 10 : 16);
            continue;
        }
        faults = {};
        if (count < 0) continue;

        /* Do not wake on touch while the panel is off; only the Power button wakes. */
        if (tb710fu_backlight_is_off()) {
            pen_leave();
            penLastNs = 0;
            palm = {};
            __atomic_store_n(&gPenDirty, 1u, __ATOMIC_RELEASE);
            pollSleep(gPenReleasePending ? 20 : 100, nullptr, true);
            continue;
        }
        if (!gPenReleasePending && tb710fu_pen_get()) {
            struct tb710fu_nvt_pen pen{};
            const int state = tb710fu_nvt_decode_pen(reportBuf, sizeof(reportBuf), &pen);
            if (state == 1 && (pen.kind == TB710FU_NVT_PEN_CONTACT ||
                               pen.kind == TB710FU_NVT_PEN_HOVER)) {
                penDetectNs = 0;
                const uint64_t sampleNs = now_ns();
                // A rejected HID write does not make a physical palm a tap.
                const bool ready = palm.acquire(sampleNs, [](bool entering) {
                    if (entering && gBuf) {
                        opd2515_touch::resetGestureSession(gBuf->gesture);
                        gBuf->routing.reset(false);
                    }
                    if (entering || gAbsolute.held.id) gAbsolute.release(false, pointer_submit);
                    if (gTouchHistory.count) touch_cancel_all();
                    if (gTrackpadButtons.held) trackpad_submit(0, 0, 0, 0, 0);
                    return !gAbsolute.held.id && !gTouchHistory.count && !gTrackpadButtons.held;
                });
                __atomic_add_fetch(&gPenSamples, 1u, __ATOMIC_RELAXED);
                const bool first = tb710fu_nvt_pen_first(&gPenPositiveNs, sampleNs, pen.raw_pressure);
                if (pen.raw_pressure) {
                    gPenSpiRange.record(pen.raw_pressure);
                    const unsigned bin = tb710fu_nvt_pen_bin(pen.raw_pressure);
                    __atomic_add_fetch(&gPenRaw[bin], 1u, __ATOMIC_RELAXED);
                    if (first) __atomic_add_fetch(&gPenFirst[bin], 1u, __ATOMIC_RELAXED);
                }
                if (ready && pen_submit(1, pen.pressure > 0u, pen.btn1, pen.btn2,
                                        pen.x, pen.y, pen.pressure, pen.tilt_x, pen.tilt_y)) {
                    if (!gPenActive) __atomic_add_fetch(&gPenApproaches, 1u, __ATOMIC_RELEASE);
                    gPenActive = true;
                    penLastNs = sampleNs;
                    const uint32_t live = (uint32_t)gPenDelivery.last[1] | ((uint32_t)pen.battery << 8);
                    __atomic_store_n(&gPenLive, live, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&gPenLastSampleNs, sampleNs, __ATOMIC_RELEASE);
            } else if (state == 1 && pen.kind == TB710FU_NVT_PEN_OUT_OF_RANGE) {
                // Format 01 can carry a tip release without a new position.
                // Leave both the 40 ms proximity and palm deadlines untouched.
                gPenPositiveNs = 0;
                if (gPenActive) {
                    __atomic_add_fetch(&gPenSwitchOnly, 1u, __ATOMIC_RELAXED);
                    if (pen.btn1 || pen.btn2)
                        __atomic_add_fetch(&gPenSwitchHeld, 1u, __ATOMIC_RELAXED);
                    (void)tb710fu_hid_pen_switches(&gPenDelivery, pen.btn1, pen.btn2,
                                                   pen_write, nullptr);
                }
            } else if (pen.kind == TB710FU_NVT_PEN_ABSENT) {
                penDetectNs = 0;
                pen_leave();
            } else if (pen.format_id == 0xf0u || pen.format_id == 0xf1u) {
                __atomic_add_fetch(&gPenMetadata, 1u, __ATOMIC_RELAXED);
                // ZUXOS 470 reports F0[1..6] in controller byte order.
                // F1 is a distinct information page; never treat it as F0.
                if (pen.format_id == 0xf0u) {
                    const uint64_t request = __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE);
                    if (request && request == gPenPairActiveUntilNs && request > now_ns())
                        pen_tip_for_search(reportBuf + TB710FU_NVT_PEN_OFFSET,
                                           TB710FU_NVT_PEN_LEN, request);
                }
            } else if (pen.format_id != 0u || gPenActive) {
                __atomic_add_fetch(&gPenInvalid, 1u, __ATOMIC_RELAXED);
            }
        }
        if (count > 0) __atomic_add_fetch(&gTouchRawContacts, 1u, __ATOMIC_RELAXED);
        palm.update(palm.lastSampleNs ? now_ns() : 0, gPenActive);
        count = (int)palm.filter(rawPoints, (unsigned)count);
        if (count > 0) {
            gPenMotion.pressed_ns = 0;
            const uint64_t contactTime = mach_absolute_time();
            (void)record_touch_last_mach(contactTime);
            if (!hadFingers) tb710fu_interaction_started(contactTime);
            __atomic_add_fetch(&gTouchContacts, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gTouchLastX, (uint32_t)rawPoints[0].x, __ATOMIC_RELAXED);
            __atomic_store_n(&gTouchLastY, (uint32_t)rawPoints[0].y, __ATOMIC_RELAXED);
            if (!firstContactLogged) {
                firstContactLogged = true;
                TB710FU_LOG("touch: first contact count=%d id=%u x=%u y=%u\n",
                            count, (unsigned)rawPoints[0].id,
                            (unsigned)rawPoints[0].x, (unsigned)rawPoints[0].y);
            }
        }

        hadFingers = count > 0;
        const int clampedCount = count > (int)TB710FU_TRACK_SLOTS ? (int)TB710FU_TRACK_SLOTS : count;
        for (i = 0; i < clampedCount; ++i) {
            points[i].id = rawPoints[i].id;
            points[i].x = (int32_t)rawPoints[i].x;
            points[i].y = (int32_t)rawPoints[i].y;
            points[i].pressure = 1;
        }
        touch_dispatch_frame(points, clampedCount);
        if (gBuf && opd2515_touch::gestureNeedsTick(gBuf->gesture)) {
            apply_gesture_output(opd2515_touch::processGestureTick(
                gBuf->gesture, (uint32_t)(now_ns() / 1000000ull)));
        }

        frames++;
        __atomic_store_n(&gTouchFrames, frames, __ATOMIC_RELAXED);
        if (gOptions.frame_limit && frames >= (unsigned)gOptions.frame_limit) {
            TB710FU_LOG("touch: frame limit %u reached, stopping the loop\n", frames);
            break;
        }
        if (gOptions.verbose && (frames <= 3u || (frames % 250u) == 0u)) {
            TB710FU_LOG("touch: frame %u contacts=%d hdr=%02x %02x %02x %02x %02x %02x\n",
                        frames, count, reportBuf[0], reportBuf[1], reportBuf[2],
                        reportBuf[3], reportBuf[4], reportBuf[5]);
        }
        const uint64_t now = mach_absolute_time();
        unsigned waitMs;
        if (count > 0 || gPenActive || palm.pendingHandoff) {
            lastContact = now;
            waitMs = gPenActive || palm.pendingHandoff ? 2u : 5u;
        } else {
            // This frame still waits on the touch IRQ. A relight wakes only
            // the dark wait, so keep the lit bound even if SPI raced a blank.
            const bool ticking = gBuf && opd2515_touch::gestureNeedsTick(gBuf->gesture);
            const bool warm = lastContact && now - lastContact < warmPollTicks;
            waitMs = ticking || warm ? 8u : 16u;
        }
        if (penDetectNs && now_ns() - penDetectNs >= 16000000ull) penDetectNs = 0;
        pollSleep(waitMs, &irqGenBefore);
    }
    // There is no next frame after shutdown to retry a rejected up.
    for (unsigned i = 0; i < 3; ++i) {
        if (gAbsolute.held.id) gAbsolute.release(false, pointer_submit);
        if (gTrackpadButtons.held) trackpad_submit(0, 0, 0, 0, 0);
        if (gTouchHistory.count) touch_cancel_all();
        if (gPenActive) pen_leave();
    }
    if (penCmd.pending && !penCmd.haptics)
        publish_pen_command(penCmd.mode, penCmd.attempts, TB710FU_NVT_ERR_STATE, false);
    __atomic_store_n(&gPenProUntilNs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenProAck, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenHidReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenCmdPending, 0u, __ATOMIC_RELEASE);
    TB710FU_LOG("touch: loop ended\n");
    thread_terminate(current_thread());
}

void touch_start(void)
{
    gNvtBus.xfer = nvt_bus_xfer;
    gNvtBus.delay_ms = [](void *, unsigned ms) { IOSleep(ms); };
    gNvtBus.ctx = nullptr;
    if (tb710fu_nvt_chip_init(&gChip, &gNvtBus, gBuf->scratch, sizeof(gBuf->scratch), gBuf->rx, sizeof(gBuf->rx)) !=
        TB710FU_NVT_OK) {
        TB710FU_LOG("touch: chip context rejected\n");
        return;
    }
    unsigned activeMode = 0u;
    bool identified = (tb710fu_nvt_identify(&gChip, 0) == TB710FU_NVT_OK);
    if (!identified && !gUseGpioSpi) {
        TB710FU_LOG("touch: geni mode 0 id mismatch (%02x %02x %02x %02x %02x %02x), retrying mode 3\n",
                    gChip.id[0], gChip.id[1], gChip.id[2], gChip.id[3], gChip.id[4], gChip.id[5]);
        activeMode = TB710FU_SPI_MODE_CPOL | TB710FU_SPI_MODE_CPHA;
        (void)tb710fu_geni_setup(&gGeni, activeMode, TB710FU_TS_CS);
        identified = (tb710fu_nvt_identify(&gChip, 0) == TB710FU_NVT_OK);
    }
    if (!identified && !gUseGpioSpi) {
        TB710FU_LOG("touch: geni mode 3 id mismatch (%02x %02x %02x %02x %02x %02x), trying GPIO SPI mode 0\n",
                    gChip.id[0], gChip.id[1], gChip.id[2], gChip.id[3], gChip.id[4], gChip.id[5]);
        activeMode = 0u;
        touch_setup_pins_gpio();
        identified = (tb710fu_nvt_identify(&gChip, 0) == TB710FU_NVT_OK);
    }
    if (!identified) {
        TB710FU_LOG("touch: app-mode id mismatch (%02x %02x %02x %02x %02x %02x), trying bootloader-style identify\n",
                    gChip.id[0], gChip.id[1], gChip.id[2], gChip.id[3], gChip.id[4], gChip.id[5]);
        identified = (tb710fu_nvt_identify(&gChip, 1) == TB710FU_NVT_OK);
    }
    if (!identified) {
        TB710FU_LOG("touch: NT36532 did not answer at 0x%06x via %s (id %02x %02x %02x %02x %02x %02x)\n",
                    TB710FU_NVT_CHIP_VER_TRIM, gUseGpioSpi ? "gpio" : "geni",
                    gChip.id[0], gChip.id[1], gChip.id[2], gChip.id[3],
                    gChip.id[4], gChip.id[5]);
        return;
    }
    __atomic_store_n(&gTouchSpiMode, (gUseGpioSpi ? 10u : 0u) + (activeMode ? 3u : 0u), __ATOMIC_RELAXED);
    TB710FU_LOG("touch: NT36532 via %s mode=%u id %02x %02x %02x %02x %02x %02x buffer=0x%06x\n",
                gUseGpioSpi ? "gpio" : "geni", activeMode ? 3u : 0u,
                gChip.id[0], gChip.id[1], gChip.id[2], gChip.id[3],
                gChip.id[4], gChip.id[5], gChip.event_buf);
    {
        struct tb710fu_nvt_fw_info fwInfo{};
        const uint32_t altBuf = (gChip.event_buf == TB710FU_NVT_EVENT_BUF_E)
                                    ? TB710FU_NVT_EVENT_BUF
                                    : TB710FU_NVT_EVENT_BUF_E;
        bool running = (tb710fu_nvt_read_fw_info(&gChip, gChip.event_buf, &fwInfo) == TB710FU_NVT_OK);
        if (!running && tb710fu_nvt_read_fw_info(&gChip, altBuf, &fwInfo) == TB710FU_NVT_OK) {
            gChip.event_buf = altBuf;
            running = true;
        }
        if (!running && gTouchFw && gTouchFwBytes > 0u) {
            struct tb710fu_nvt_dl_diag diag{};
            const int dlRc = tb710fu_nvt_download_firmware(&gChip, gTouchFw, gTouchFwBytes, &diag);
            TB710FU_LOG("touch: fw download rc=%d attempt=%u stage=%u parts=%u casc2=%d buf=0x%06x "
                        "rst=%02x %02x crc_flags=0x%02x ilm=%08x/%08x dlm=%08x/%08x\n",
                        dlRc, diag.attempt, diag.stage, diag.partitions, diag.cascade_2nd_header,
                        diag.event_buf, diag.reset_state[0], diag.reset_state[1], diag.crc_flags,
                        diag.g_ilm_crc, diag.r_ilm_crc, diag.g_dlm_crc, diag.r_dlm_crc);
            if (dlRc == TB710FU_NVT_OK) {
                running = (tb710fu_nvt_read_fw_info(&gChip, gChip.event_buf, &fwInfo) == TB710FU_NVT_OK);
                if (!running && tb710fu_nvt_read_fw_info(&gChip, altBuf, &fwInfo) == TB710FU_NVT_OK) {
                    gChip.event_buf = altBuf;
                    running = true;
                }
            }
        } else if (!running) {
            TB710FU_LOG("touch: controller has no running firmware and addon image absent (rc=%d)\n",
                        gTouchFwAddonRc);
        }
        if (running) {
            __atomic_store_n(&gTouchFwVer, (uint32_t)fwInfo.fw_ver, __ATOMIC_RELAXED);
            TB710FU_LOG("touch: fw active buf=0x%06x ver=0x%02x/0x%02x grid=%ux%u abs=%ux%u pid=0x%04x proto=0x%02x type=0x%02x\n",
                        gChip.event_buf, fwInfo.fw_ver, fwInfo.fw_ver_bar,
                        fwInfo.x_num, fwInfo.y_num, fwInfo.abs_x_max, fwInfo.abs_y_max,
                        fwInfo.pid, fwInfo.proto, fwInfo.fw_type);
            apply_pen_mode();
        } else {
            uint8_t p1[8] = {}, p2[8] = {};
            const int r1 = tb710fu_nvt_read(&gChip, TB710FU_NVT_EVENT_BUF_E, p1, sizeof(p1));
            const int r2 = tb710fu_nvt_read(&gChip, TB710FU_NVT_EVENT_BUF, p2, sizeof(p2));
            TB710FU_LOG("touch: fw inactive peek 11c400(rc=%d)=%02x %02x %02x %02x 125800(rc=%d)=%02x %02x %02x %02x\n",
                        r1, p1[0], p1[1], p1[2], p1[3], r2, p2[0], p2[1], p2[2], p2[3]);
        }
    }

    if (!ensure_hid_family()) return;
    gHidResource = wait_for_hid_resource(5000u);
    if (!gHidResource) {
        TB710FU_LOG("touch: IOResources absent\n");
        return;
    }
    gTouchDevice = create_hid_device("TB710FU Touchscreen", 0x0Du, 0x04u, 0x17EFu, 0x0001u,
                                     gBuf->touchVtable, kHidTouch);
    if (!gTouchDevice) return;
    if (!start_hid_device(gTouchDevice, "TB710FU Touchscreen")) {
        gTouchDevice->release();
        gTouchDevice = nullptr;
        return;
    }
    gTouchReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_HID_TOUCH_BYTES,
                                                        kIODirectionNone);
    if (!gTouchReport) {
        TB710FU_LOG("touch: report buffer allocation failed\n");
        return;
    }

    gPenDevice = create_hid_device("TB710FU Stylus", 0x0Du, 0x02u, 0x17EFu, 0x0007u,
                                   gBuf->penVtable, kHidPen);
    if (gPenDevice) {
        if (start_hid_device(gPenDevice, "TB710FU Stylus")) {
            gPenReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_HID_PEN_BYTES, kIODirectionNone);
            gPenDelivery = {};
            gPenMotion = {};
            gPenActive = false;
            if (gPenReport) {
                __atomic_store_n(&gPenHidReady, 1u, __ATOMIC_RELEASE);
                TB710FU_LOG("touch: stylus HID device ready (%p)\n", (void *)gPenDevice);
            } else {
                TB710FU_LOG("touch: stylus HID report allocation failed\n");
            }
        } else {
            gPenDevice->release();
            gPenDevice = nullptr;
        }
    }

    // The original boot argument requested simultaneous native and pointer
    // events. Preserve that start mode while allowing normal runtime changes.
    int enablePointer = 0;
    PE_parse_boot_argn("tb710fu-touch-pointer", &enablePointer, sizeof(enablePointer));
    if (enablePointer && ensure_pointer()) {
        gTouchActiveMode = opd2515_touch::kModeBoth;
        __atomic_store_n(&gPublishedMode, (uint64_t(gTouchModeSeq) << 32) | gTouchActiveMode,
                         __ATOMIC_RELEASE);
    }

    if (!gTouchCfgLock) gTouchCfgLock = IOLockAlloc();
    if (!gTouchFwLock) gTouchFwLock = IOLockAlloc();
    gBuf->requested = {opd2515_touch::defaultGestureConfig(), gTouchActiveMode, gTouchModeSeq};
    gBuf->gesture.cfg = gBuf->requested.cfg;
    gTouchAppliedCfgSeq = __atomic_load_n(&gTouchCfgSeq, __ATOMIC_ACQUIRE);
    // Start the queue before publishing its control endpoint. A missing
    // worker must never acknowledge a keyboard update it cannot deliver.
    gKbdQueueLock = IOLockAlloc();
    if (gKbdQueueLock) {
        gVirtualKeyboardDevice = create_hid_device(kVirtualKeyboardProduct, 1u, 6u, 0x17EFu, 8u,
                                                   gBuf->virtualKeyboardVtable, kHidVirtualKeyboard);
        if (gVirtualKeyboardDevice) {
            if (start_hid_device(gVirtualKeyboardDevice, kVirtualKeyboardProduct)) {
                gVirtualKeyboardReport = IOBufferMemoryDescriptor::withCapacity(9u, kIODirectionNone);
            } else {
                gVirtualKeyboardDevice->release();
                gVirtualKeyboardDevice = nullptr;
            }
        }
    }
    if (gKbdQueueLock && kernel_thread_start(kbd_inject_thread_entry, nullptr, &gKbdInjectThread) == KERN_SUCCESS) {
        __atomic_store_n(&gKbdRunning, true, __ATOMIC_RELEASE);
        thread_deallocate(gKbdInjectThread);
        gKbdInjectThread = nullptr;
    } else {
        TB710FU_LOG("touch: keyboard queue unavailable\n");
    }

    gTrackpadDevice = create_hid_device("OPD2515 GT9966 VirtualTrackpad", 0x01u, 0x02u, 0x27C6u, 0x9968u,
                                        gBuf->trackpadVtable, kHidTrackpad);
    if (gTrackpadDevice) {
        if (start_hid_device(gTrackpadDevice, "OPD2515 GT9966 VirtualTrackpad")) {
            gTrackpadReport = IOBufferMemoryDescriptor::withCapacity(opd2515_touch::kTrackpadReportLen,
                                                                     kIODirectionNone);
            gTrackpadDevice->setProperty("Opd2515TouchMode", (unsigned long long)gTouchActiveMode, 32);
            gTrackpadDevice->setProperty("Opd2515TouchModeSeq", (unsigned long long)gTouchModeSeq, 32);
            TB710FU_LOG("touch: virtual trackpad HID ready (%p)\n", (void *)gTrackpadDevice);
        } else {
            gTrackpadDevice->release();
            gTrackpadDevice = nullptr;
        }
    }

    gTouchCtrlDevice = create_hid_device("OPD2515 Touch Control", 0xFF00u, 0x01u, 0x27C6u, 0x9969u,
                                         gBuf->touchCtrlVtable, kHidTouchCtrl);
    if (gTouchCtrlDevice) {
        if (start_hid_device(gTouchCtrlDevice, "OPD2515 Touch Control")) {
            gTouchCtrlDevice->setProperty("Opd2515TouchMode", (unsigned long long)gTouchActiveMode, 32);
            gTouchCtrlDevice->setProperty("Opd2515TouchModeSeq", (unsigned long long)gTouchModeSeq, 32);
            gTouchCtrlDevice->setProperty("Opd2515DisplayRotation", 0ULL, 32);
            gTouchCtrlDevice->setProperty("Opd2515GestureAction", 0ULL, 32);
            gTouchCtrlDevice->setProperty("Opd2515GestureActionSeq", 0ULL, 32);
            TB710FU_LOG("touch: control & kbd-inject HID ready (%p)\n", (void *)gTouchCtrlDevice);
        } else {
            gTouchCtrlDevice->release();
            gTouchCtrlDevice = nullptr;
        }
    }

    tb710fu_nvt_core_reset(&gBuf->core);
    tb710fu_tracker_init(&gTracker, (int32_t)TB710FU_HID_TOUCH_LOGICAL_X,
                         (int32_t)TB710FU_HID_TOUCH_LOGICAL_Y);
    memset(gLastTouch, 0, sizeof(gLastTouch));
    gTouchHistory = {};
    gTouchReportSent = false;
    /* One empty report so the system knows the digitizer is live before the
     * first finger arrives. */
    touch_cancel_all();

    if (kernel_thread_start(touch_thread_entry, nullptr, &gTouchThread) != KERN_SUCCESS) {
        TB710FU_LOG("touch: frame thread did not start\n");
        return;
    }
    /* Drop the creation reference; the running thread holds its own and ends
     * itself with thread_terminate(). */
    thread_deallocate(gTouchThread);
    gTouchThread = nullptr;
    __atomic_store_n(&gTouchReady, 1u, __ATOMIC_RELEASE);
    TB710FU_LOG("touch: point-report thread running (pointer=%u)\n",
                gPointerDevice ? 1u : 0u);
}

/* ---- key path ---- */

// TB710FU Ubuntu DT: PMK8550 PON 0x13 bit 7. PDC pin 1 / INTID 513
// is shared by the PMIC arbiter. Do not consume or clear other APIDs.
// Only the boot CPU runs in the wait. Use the bounded SPMI observer
// already mapped for keys. No sleeping, logging or HID calls in this path.
Tb710fuWakeFilter gWakeFilter;
Tb710fuWakeCycle gWakeCycle; // Owned by the serialized root-domain notifier.
Tb710fuEntryKey gEntryKey;
uint32_t gKeyResume;
uint32_t gWakeByPower;
uint32_t gWakeByCover;
bool gStandbyCoverClosed;
uint32_t gStandbyCoverOpenCnt;
uint32_t gStandbyRequests, gStandbyWill, gStandbyCancelled, gStandbyRestored, gStandbyPowered;
uint32_t gKeepChanges;

#include "Tb710fuPenSleepPort.h"

Tb710fuPenSleep gPenSleep;
Tb710fuPenSleepPort gPenPort;
thread_call_t gPenSleepWork;
// Only the identified Pro BLE pointer is eligible, and only during
// sleep entry. Keep the independent SPI pen and pressure path live.
int gPenSleepEnabled = 1;
uint32_t gPenSleepChanges;

void applyPenSleep(thread_call_param_t, thread_call_param_t)
{
    gPenSleep.apply(gPenPort);
}

void endPenSleep(Tb710fuPenSleep::End cause, uint64_t token = gPenSleep.token())
{
    if (gPenSleep.endIfCurrent(token, cause)) thread_call_enter(gPenSleepWork);
}

bool canParkPen()
{
    return __atomic_load_n(&gKeysReady, __ATOMIC_ACQUIRE) && gPenSleepWork &&
           !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) &&
           tb710fu_pen_sleep_get() && tb710fu_pen_get();
}

uint64_t beginPenSleep()
{
    if (!canParkPen()) return 0;
    const uint64_t start = now_ns();
    if (!gPenSleep.begin(start)) return 0;
    const uint64_t token = start + Tb710fuPenSleep::limitNs;
    // Handle a concurrent disable/stop that beat publication of the token.
    if (!canParkPen()) endPenSleep(__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) ? Tb710fuPenSleep::Stopped :
        (!tb710fu_pen_get() ? Tb710fuPenSleep::PenOff : Tb710fuPenSleep::Disabled), token);
    else thread_call_enter(gPenSleepWork);
    return token;
}

void prepareStandby()
{
    gWakeFilter = {};
    __atomic_store_n(&gWakeByPower, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWakeByCover, 0u, __ATOMIC_RELEASE);
    gStandbyCoverOpenCnt = 0u;
    gStandbyCoverClosed = (gCoverPin.va != 0u) &&
                          ((tb710fu_mmio_read32((const void *)gCoverPin.va, 4u) & 1u) == 0u);
    if (tb710fu_lpm_enter_masked) tb710fu_lpm_enter_masked();
}

int checkStandbyPower(uint32_t intid)
{
    if (intid == 513u) { // PMIC0 SPMI arbiter PDC wake SPI (PON power key + RTC alarm)
        if (tb710fu_lpm_pmic_should_wake) {
            const int why = tb710fu_lpm_pmic_should_wake();
            if (why == 1) {
                __atomic_store_n(&gWakeByPower, 1u, __ATOMIC_RELEASE);
                return 1;
            }
            if (why == 2 || why < 0) return 1; // RTC alarm or unreadable latch
        }
        uint8_t value = 0;
        const int rc = tb710fu_spmi_read8(&gSpmi, gKeys.pon_apid, TB710FU_PON_RT_STS, &value);
        if (rc == 0 && (value & TB710FU_PON_GEN3_KPDPWR) != 0u) {
            __atomic_store_n(&gWakeByPower, 1u, __ATOMIC_RELEASE);
            return 1;
        }
        return 0;
    }
    if (intid == 240u) { // TLMM summary IRQ (Hall cover open)
        if (gStandbyCoverClosed && gCoverPin.va != 0u &&
            (tb710fu_mmio_read32((const void *)gCoverPin.va, 4u) & 1u) != 0u) {
            __atomic_store_n(&gWakeByCover, 1u, __ATOMIC_RELEASE);
            return 1;
        }
        return 0;
    }
    if (intid != 27u) return 0; // ArmCpu virtual timer PPI
    if (gStandbyCoverClosed && gCoverPin.va != 0u) {
        if ((tb710fu_mmio_read32((const void *)gCoverPin.va, 4u) & 1u) != 0u) {
            if (++gStandbyCoverOpenCnt >= 2u) {
                __atomic_store_n(&gWakeByCover, 1u, __ATOMIC_RELEASE);
                return 1;
            }
        } else {
            gStandbyCoverOpenCnt = 0u;
        }
    }
    uint8_t value = 0;
    const int rc = tb710fu_spmi_read8(&gSpmi, gKeys.pon_apid, TB710FU_PON_RT_STS, &value);
    // Wake on first valid hardware-debounced PON press (avoids missing short taps at 5 Hz).
    if (rc != 0 || (value & TB710FU_PON_GEN3_KPDPWR) == 0u) return 0;
    __atomic_store_n(&gWakeByPower, 1u, __ATOMIC_RELEASE);
    return 1;
}

void restoreStandby()
{
    if (tb710fu_lpm_exit_masked && tb710fu_lpm_exit_masked() == 1) {
        __atomic_store_n(&gWakeByPower, 1u, __ATOMIC_RELEASE);
    }
    (void)gEntryKey.finish();
    gTouchResume.park(true);
    __atomic_add_fetch(&gStandbyRestored, 1u, __ATOMIC_RELEASE);
    // Consumed by the normal poller before it can submit another HID report.
    __atomic_store_n(&gKeyResume, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gTorchBoardRestored, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gPogoPadEpoch, 1u, __ATOMIC_RELEASE);
}

volatile int32_t gCdcKeepInSleep = 2; // 0=suspend, 1=keep, 2=auto (keep only when USB host enumerated)
struct {
    int32_t soc0, mv0, ma0, ext0;
    uint32_t pending;
    char text[128];
} gSleepDrain = {0, 0, 0, 0, 0, "none"};

void sleepDrainBegin()
{
    if (native_battery_stats) {
        gSleepDrain.soc0 = native_battery_stats[1];
        gSleepDrain.mv0 = native_battery_stats[2];
        gSleepDrain.ma0 = native_battery_stats[3];
        gSleepDrain.ext0 = (native_battery_stats[5] >> 1) & 1;
    }
    __atomic_store_n(&gSleepDrain.pending, 1u, __ATOMIC_RELEASE);
}

void sleepDrainEnd()
{
    if (!__atomic_exchange_n(&gSleepDrain.pending, 0u, __ATOMIC_ACQ_REL)) return;
    uint64_t hz = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const uint64_t ms = hz ? ((armcpu_sleep_stats.asleep_ticks * 1000ull) / hz) : 0ull;
    const int32_t soc1 = native_battery_stats ? native_battery_stats[1] : -1;
    const int32_t mv1 = native_battery_stats ? native_battery_stats[2] : 0;
    const int32_t ma1 = native_battery_stats ? native_battery_stats[3] : 0;
    const int32_t ext1 = native_battery_stats ? ((native_battery_stats[5] >> 1) & 1) : -1;
    snprintf(gSleepDrain.text, sizeof(gSleepDrain.text),
             "ms=%llu cdc=%d soc=%d->%d mv=%d->%d ma=%d->%d ext=%d->%d",
             (unsigned long long)ms, __atomic_load_n(&gCdcKeepInSleep, __ATOMIC_RELAXED),
             gSleepDrain.soc0, soc1, gSleepDrain.mv0, mv1, gSleepDrain.ma0, ma1,
             gSleepDrain.ext0, ext1);
    TB710FU_LOG("drain: %s\n", gSleepDrain.text);
}

static void reportStandbyResume(bool power, bool cover)
{
    sleepDrainEnd();
    const auto &st = armcpu_sleep_stats;
    uint64_t hz = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const uint64_t asleepMs = hz ? ((st.asleep_ticks * 1000ull) / hz) : 0ull;
    TB710FU_LOG("resume entries=%u reason=%u intid=%u power=%u cover=%u ticks=%u asleep_ms=%llu spurious=%u masked=%u cpu_off_failures=%u\n",
                st.entries, st.last_reason, st.last_intid, power ? 1u : 0u, cover ? 1u : 0u,
                st.ticks, (unsigned long long)asleepMs, st.spurious, st.masked, st.cpu_off_failures);
}

const armcpu_sleep_board gStandbyBoard = {
    prepareStandby, checkStandbyPower, restoreStandby, nullptr, 0, nullptr, 0
};

static bool standbyCoverClosed()
{
    if (gCoverPin.va) return (tb710fu_mmio_read32((const void *)gCoverPin.va, 4u) & 1u) == 0u;
    return __atomic_load_n(&gCoverClosed, __ATOMIC_ACQUIRE) == 1;
}

static void resumeTouchAfterPanel(uint32_t ticket)
{
    if (!gTouchResume.ready(ticket)) return;
    if (Tb710fuTouchResume::phase(ticket) == Tb710fuTouchResume::Entering)
        __atomic_add_fetch(&gTouchCancelResume, 1u, __ATOMIC_RELAXED);
    thread_wakeup(event_t(&gTouchResume));
}

// Both WillNotSleep and an early HasPoweredOn can end an aborted sleep.
// Always resume DSI first. Only the original owner or an explicit power
// press may light the panel when there was no board wake.
static bool finishStandbyDisplay(bool restored)
{
    const bool ready = !tb710fu_gop_sleep_resume || tb710fu_gop_sleep_resume();
    const bool pressed = gEntryKey.finish();
    if (ready && gWakeCycle.pending && !restored && !standbyCoverClosed()) {
        if (pressed) (void)tb710fu_backlight_power(true);
        else if (gWakeCycle.ownsOff) (void)tb710fu_backlight_unpark(gWakeCycle.offGeneration);
    }
    gWakeCycle.finish();
    return ready;
}

IOReturn standbyNotice(void *, void *, natural_t message, ::IOService *, void *, vm_size_t)
{
    if (message == kIOMessageSystemWillPowerOn || message == kIOMessageSystemHasPoweredOn)
        endPenSleep(Tb710fuPenSleep::Waking);
    auto *root = ::IOService::getPMRootDomain();
    const auto restores = __atomic_load_n(&gStandbyRestored, __ATOMIC_ACQUIRE);
    const bool restored = gWakeCycle.restored(restores);
    const bool power = restored && __atomic_load_n(&gWakeByPower, __ATOMIC_ACQUIRE);
    const bool cover = restored && __atomic_load_n(&gWakeByCover, __ATOMIC_ACQUIRE);
    if (message == kIOMessageSystemWillSleep) {
        // A rapid second sleep can precede the key worker's first poll.
        // Retire its previous promotion but still release the one-shot timer.
        if (__atomic_exchange_n(&gKeyResume, 0u, __ATOMIC_ACQ_REL) && tb710fu_lpm_after_wake)
            tb710fu_lpm_after_wake();
        gWakeCycle.begin(restores);
        gEntryKey.begin();
        if (tb710fu_lpm_before_sleep) tb710fu_lpm_before_sleep();
        __atomic_add_fetch(&gStandbyWill, 1u, __ATOMIC_RELEASE);
        kbd_set_sleeping(true);
        torchPark(false);
        beginPenSleep();
        // Quiesce in the blocking PM callback, before masked standby entry.
        __atomic_add_fetch(&gPogoPadEpoch, 1u, __ATOMIC_RELEASE);
        pogo_idle_wake();
        tb710fu_pen_pairing_set(0);
        tb710fu_pen_dock_suspend(1);
        gTouchResume.park(false);
        // Drain in-flight SPI, including a download. Never wait in the
        // masked board restore callback.
        if (gTouchFwLock) {
            IOLockLock(gTouchFwLock);
            IOLockUnlock(gTouchFwLock);
        }
        (void)record_touch_last_mach(mach_absolute_time(), true);
        if (tb710fu_backlight_park(&gWakeCycle.offGeneration)) gWakeCycle.ownsOff = true;
        sleepDrainBegin();
        if (tb710fu_gop_sleep_suspend) tb710fu_gop_sleep_suspend();
        {
            const int cdcMode = __atomic_load_n(&gCdcKeepInSleep, __ATOMIC_ACQUIRE);
            const bool keepCdc = (cdcMode == 1) ||
                                 (cdcMode == 2 && tb710fu_cdc_usb_session &&
                                  tb710fu_cdc_usb_session() != 0u);
            if (tb710fu_cdc_sleep_suspend && !keepCdc)
                tb710fu_cdc_sleep_suspend();
        }
        if (tb710fu_a750_sleep_prepare) tb710fu_a750_sleep_prepare();
        if (tb710fu_audio_sleep_suspend) tb710fu_audio_sleep_suspend();
        if (tb710fu_cpu_sleep_prepare) tb710fu_cpu_sleep_prepare();
        TB710FU_LOG("standby: system will sleep (entries=%u cover=%d)\n",
                    armcpu_sleep_stats.entries,
                    (int)__atomic_load_n(&gCoverClosed, __ATOMIC_RELAXED));
    } else if (message == kIOMessageSystemWillNotSleep) {
        __atomic_store_n(&gSleepDrain.pending, 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gStandbyCancelled, 1u, __ATOMIC_RELAXED);
        endPenSleep(Tb710fuPenSleep::Cancelled);
        kbd_set_sleeping(false);
        torchResume();
        __atomic_add_fetch(&gPogoPadEpoch, 1u, __ATOMIC_RELEASE);
        pogo_idle_wake();
        tb710fu_pen_dock_suspend(0);
        if (tb710fu_cdc_sleep_resume) tb710fu_cdc_sleep_resume();
        const uint32_t touchTicket = gTouchResume.ticket();
        if (finishStandbyDisplay(restored)) resumeTouchAfterPanel(touchTicket);
        if (tb710fu_a750_sleep_resume) tb710fu_a750_sleep_resume();
        if (tb710fu_audio_sleep_resume) tb710fu_audio_sleep_resume();
        if (tb710fu_cpu_sleep_resume) tb710fu_cpu_sleep_resume();
    } else if (message == kIOMessageSystemWillPowerOn && restored && root) {
        const char *why = cover ? "TB710FU hall cover"
                                : (power ? "TB710FU power key" : "TB710FU standby wake");
        root->claimSystemWakeEvent(root, 1u, why);
    } else if (message == kIOMessageSystemHasPoweredOn) {
        __atomic_add_fetch(&gStandbyPowered, 1u, __ATOMIC_RELAXED);
        kbd_set_sleeping(false);
        torchResume();
        tb710fu_pen_dock_suspend(0);
        if (tb710fu_cdc_sleep_resume) tb710fu_cdc_sleep_resume();
        const uint32_t touchTicket = gTouchResume.ticket();
        const bool ready = finishStandbyDisplay(restored);
        __atomic_store_n(&gPogoLedResyncPending, 1u, __ATOMIC_RELEASE);
        pogo_idle_wake();
        if (tb710fu_a750_sleep_resume) tb710fu_a750_sleep_resume();
        if (tb710fu_audio_sleep_resume) tb710fu_audio_sleep_resume();
        if (tb710fu_cpu_sleep_resume) tb710fu_cpu_sleep_resume();
        // A cancelled transition can send both power-on messages without
        // ever entering ArmCpu. Its reason and elapsed ticks are stale.
        if (!restored) {
            __atomic_store_n(&gSleepDrain.pending, 0u, __ATOMIC_RELEASE);
        } else {
            reportStandbyResume(power, cover);
            if ((power || cover || armcpu_sleep_stats.last_reason == ArmcpuWakeSource) && !standbyCoverClosed() && root) {
                if (ready) (void)tb710fu_backlight_power(true);
                root->requestUserActive(gKeysDevice, cover ? "HallCover" : "PowerButton");
            }
        }
        if (ready) resumeTouchAfterPanel(touchTicket);
    }
    return kIOReturnSuccess;
}

int32_t gStandbyFail = 0;

void registerStandby()
{
    unsigned enable = 1;
    (void)PE_parse_boot_argn("platform-sleep", &enable, sizeof(enable));
    if (enable == 0) {
        __atomic_store_n(&gStandbyFail, 1, __ATOMIC_RELEASE);
        TB710FU_LOG("standby disabled by boot-arg platform-sleep=0\n");
        return;
    }
    if (!gKeys.have_pon) {
        __atomic_store_n(&gStandbyFail, 2, __ATOMIC_RELEASE);
        TB710FU_LOG("standby unavailable (no PON), retaining sleep-disabled\n");
        return;
    }
    uint8_t sample = 0;
    const int spmiRc = tb710fu_spmi_read8(&gSpmi, gKeys.pon_apid, TB710FU_PON_RT_STS, &sample);
    if (spmiRc != 0) {
        __atomic_store_n(&gStandbyFail, 3, __ATOMIC_RELEASE);
        TB710FU_LOG("standby unavailable (spmi rc=%d), retaining sleep-disabled\n", spmiRc);
        return;
    }
    ::IOPMrootDomain *root = ::IOService::getPMRootDomain();
    for (unsigned wait = 0; !root && wait < 20u; ++wait) {
        IOSleep(100);
        root = ::IOService::getPMRootDomain();
    }
    if (!root) {
        __atomic_store_n(&gStandbyFail, 4, __ATOMIC_RELEASE);
        TB710FU_LOG("standby unavailable (no PMRootDomain), retaining sleep-disabled\n");
        return;
    }
    const int armRc = armcpu_sleep_register(&gStandbyBoard);
    if (armRc != 0) {
        __atomic_store_n(&gStandbyFail, 5, __ATOMIC_RELEASE);
        TB710FU_LOG("standby unavailable (armcpu rc=%d), retaining sleep-disabled\n", armRc);
        return;
    }
    if (!registerSleepWakeInterest(standbyNotice, nullptr, nullptr)) {
        __atomic_store_n(&gStandbyFail, 6, __ATOMIC_RELEASE);
        TB710FU_LOG("standby unavailable (interest failed), retaining sleep-disabled\n");
        return;
    }
    // Allocate once, before the key poller is marked ready. No registry scans,
    // HID arbitration or thread-call allocation in the PM callback.
    auto *client = new IOService;
    if (client && client->init()) {
        client->setName("TB710FU Pen Sleep");
        gPenPort.client = client;
        gPenSleepWork = thread_call_allocate_with_options(applyPenSleep, nullptr,
            THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    }
    if (!gPenSleepWork && client) {
        client->release();
        gPenPort.client = nullptr;
    }
    __atomic_store_n(&gStandbyFail, 0, __ATOMIC_RELEASE);
    if (tb710fu_lpm_init_boot) tb710fu_lpm_init_boot();
    __atomic_store_n(&tb710fu_wake_ready, 1u, __ATOMIC_RELEASE);
    TB710FU_LOG("standby ready: PON + Hall cover (platform-sleep=1)\n");
}

void keys_loop(void);

void keys_thread_entry(void *, wait_result_t)
{
    keys_loop();
}

void keys_submit(unsigned keys)
{
    uint8_t report[TB710FU_HID_KEY_BYTES];

    if (!gKeysReport || !gKeysVtableReady || !gKeysDevice) return;
    if (tb710fu_hid_key_report(keys, report, sizeof(report)) == 0u) return;
    if (gKeysReportSent && memcmp(report, gLastKeys, sizeof(gLastKeys)) == 0) return;
    if (submit_report(gKeysDevice, gBuf->keysVtable, gKeysReport, report, sizeof(report)) !=
        kIOReturnSuccess) {
        TB710FU_LOG("keys: report rejected\n");
        return;
    }
    memcpy(gLastKeys, report, sizeof(gLastKeys));
    gKeysReportSent = true;
}

static unsigned keys_poll_wait_ms(bool active, uint64_t now, uint64_t power, uint64_t sleep,
                                  uint64_t promote, uint64_t torch)
{
    if (active) return TB710FU_KEY_POLL_MS;
    constexpr unsigned idleMs = 2u * TB710FU_KEY_POLL_MS;
    const uint64_t deadlines[] = {power, sleep, promote, torch};
    for (uint64_t deadline : deadlines) {
        if (deadline && (deadline <= now || deadline - now <= idleMs * 1000000ull))
            return TB710FU_KEY_POLL_MS;
    }
    return idleMs;
}

void keys_loop(void)
{
    uint8_t prevStable = 0u;
    int32_t coverRaw = -1;
    uint32_t coverCount = 0u;
    tb710fu_vk::VolumeMapping volume = {};
    tb710fu_vk::AccessibilityChord shortcut = {};
    uint32_t shortcutEnabled = 1;
    PE_parse_boot_argn("tb710fu-accessibility-keys", &shortcutEnabled, sizeof(shortcutEnabled));
    uint64_t pwrDownNs = 0u;
    uint64_t pwrSleepDeadlineNs = 0u;
    uint64_t sysSleepDeadlineNs = 0u;
    uint64_t wakePromoteRetryNs = 0u;
    const char *wakePromoteReason = nullptr;
    bool pwrSwallowed = false;
    bool releasingWake = false;
    uint32_t lastSleepNotice = __atomic_load_n(&gStandbyWill, __ATOMIC_ACQUIRE);
    uint64_t holdUntilNs = 0;

    static uint64_t nextRtcAnchorNs = 0u;

    while (!gStop) {
        uint8_t pressed = 0u;
        const uint64_t now = now_ns();

        if (now >= nextRtcAnchorNs) {
            nextRtcAnchorNs = now + 1000000000ull;
            rtc_update_anchor();
        }

        // A cancelled transition never sets gKeyResume. Retire the old
        // short-press fallback before it can blank a newly restored panel.
        const uint32_t notice = __atomic_load_n(&gStandbyWill, __ATOMIC_ACQUIRE);
        if (lastSleepNotice != notice) {
            lastSleepNotice = notice;
            pwrSleepDeadlineNs = sysSleepDeadlineNs = pwrDownNs = holdUntilNs = 0;
            wakePromoteRetryNs = 0;
            wakePromoteReason = nullptr;
            if (prevStable & TB710FU_KEY_SAMPLE_POWER) pwrSwallowed = true;
        }
        if (__atomic_exchange_n(&gKeyResume, 0u, __ATOMIC_ACQ_REL)) {
            endPenSleep(Tb710fuPenSleep::Waking); // Dark wake can lack HasPoweredOn.
            const bool power = __atomic_load_n(&gWakeByPower, __ATOMIC_ACQUIRE) != 0u;
            const bool cover = __atomic_load_n(&gWakeByCover, __ATOMIC_ACQUIRE) != 0u;
            const auto &st = armcpu_sleep_stats;
            const uint32_t touchTicket = gTouchResume.ticket();
            const bool ready = !tb710fu_gop_sleep_resume || tb710fu_gop_sleep_resume();
            if ((power || cover || st.last_reason == ArmcpuWakeSource ||
                 st.last_reason == ArmcpuWakeTimer || st.last_reason == ArmcpuWakePowerdown) &&
                !standbyCoverClosed()) {
                const char *reason = cover ? "HallCover" : (power ? "PowerButton" : "DeepWake");
                TB710FU_LOG("standby: resume wake (%s, reason=%u) -> UserActive panel_ready=%u\n",
                            reason, st.last_reason, ready ? 1u : 0u);
                if (auto *root = ::IOService::getPMRootDomain()) {
                    root->requestUserActive(gKeysDevice, reason);
                }
                if (ready) (void)tb710fu_backlight_power(true);
                if (cover) __atomic_add_fetch(&gCoverOpens, 1u, __ATOMIC_RELAXED);
                else __atomic_add_fetch(&gKeyWakes, 1u, __ATOMIC_RELAXED);
                wakePromoteReason = ready ? reason : nullptr;
                wakePromoteRetryNs = ready ? now + 200000000ull : 0u;
            }
            if (ready && Tb710fuTouchResume::phase(touchTicket) == Tb710fuTouchResume::Restored)
                resumeTouchAfterPanel(touchTicket);
            kbd_set_sleeping(false);
            tb710fu_pen_dock_suspend(0);
            if (tb710fu_cdc_sleep_resume) tb710fu_cdc_sleep_resume();
            if (tb710fu_a750_sleep_resume) tb710fu_a750_sleep_resume();
            if (tb710fu_audio_sleep_resume) tb710fu_audio_sleep_resume();
            if (tb710fu_cpu_sleep_resume) tb710fu_cpu_sleep_resume();
            if (tb710fu_lpm_after_wake) tb710fu_lpm_after_wake();
            sleepDrainEnd();
            pwrSleepDeadlineNs = sysSleepDeadlineNs = pwrDownNs = holdUntilNs = 0;
            prevStable = 0;
            coverRaw = -1;
            coverCount = 0;
            volume = {};
            shortcut = {};
            pwrSwallowed = false;
            // Only wait for button release when woken by the power button itself;
            // otherwise the user's next short press after a timer/cover wake gets swallowed!
            releasingWake = power;
            tb710fu_key_filter_reset(&gKeyFilter);
            keys_submit(0);
        }
        // Existing key poller is the deadline fallback. Do not add a timer
        // to normal screen-off idle or call IOKit from masked board restore.
        if (gPenSleep.timeout(now)) thread_call_enter(gPenSleepWork);
        if (wakePromoteRetryNs != 0u && now >= wakePromoteRetryNs) {
            wakePromoteRetryNs = 0u;
            const char *reason = wakePromoteReason ? wakePromoteReason : "PowerButton";
            wakePromoteReason = nullptr;
            if (!standbyCoverClosed()) {
                if (auto *root = ::IOService::getPMRootDomain()) {
                    root->requestUserActive(gKeysDevice, reason);
                }
                (void)tb710fu_backlight_power(true);
            }
        }
        if (pwrSleepDeadlineNs != 0u && now >= pwrSleepDeadlineNs) {
            pwrSleepDeadlineNs = 0u;
            if (!tb710fu_backlight_is_off()) {
                const bool noSleep = __atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) != 0;
                TB710FU_LOG("keys: power short-press -> backlight OFF (no_sleep=%u)\n", noSleep ? 1u : 0u);
                if (tb710fu_backlight_power(false)) {
                    __atomic_add_fetch(&gKeySleeps, 1u, __ATOMIC_RELAXED);
                    if (!noSleep && __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE)) {
                        sysSleepDeadlineNs = now + 1500000000ull;
                    }
                }
            }
        }
        if (sysSleepDeadlineNs != 0u && now >= sysSleepDeadlineNs) {
            sysSleepDeadlineNs = 0u;
            if (tb710fu_backlight_is_off() &&
                !__atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE)) {
                if (auto *root = ::IOService::getPMRootDomain()) {
                    TB710FU_LOG("standby: requesting IOPMrootDomain sleep (kIOPMSleepNow)\n");
                    __atomic_add_fetch(&gStandbyRequests, 1u, __ATOMIC_RELAXED);
                    const uint64_t requestToken = beginPenSleep();
                    if (root->receivePowerNotification(kIOPMSleepNow) != kIOReturnSuccess)
                        endPenSleep(Tb710fuPenSleep::Refused, requestToken);
                }
            }
        }

        const bool keysSampled = tb710fu_keys_sample(&gSpmi, &gKeys, &pressed) == 0;
        // An invalid volume GPIO must cancel a chord without masking PON.
        const bool chordSample = keysSampled && !(pressed & TB710FU_KEY_VOLUP_UNAVAILABLE);
        if (!chordSample) shortcut.cancel();
        if (keysSampled) {
            const uint8_t physical = pressed;
            if (releasingWake) {
                releasingWake = (pressed & TB710FU_KEY_SAMPLE_POWER) != 0;
                pressed &= (uint8_t)~TB710FU_KEY_SAMPLE_POWER;
            }
            /* Two identical 10 ms samples cover the 15 ms debounce the board
             * DTS declares. Repeat is left to macOS: the HID event driver
             * generates it while a Consumer usage stays set. */
            (void)tb710fu_key_filter_step(&gKeyFilter, pressed, 0u, 0u);
            const uint8_t cur = gKeyFilter.stable;
            const uint8_t rising = (uint8_t)(cur & ~prevStable);
            const uint8_t falling = (uint8_t)(prevStable & ~cur);

            if (rising & TB710FU_KEY_SAMPLE_VOLUME_UP) {
                __atomic_add_fetch(&gKeyVolUpPresses, 1u, __ATOMIC_RELAXED);
                TB710FU_LOG("keys: vol_up down\n");
            }
            if (rising & TB710FU_KEY_SAMPLE_VOLUME_DOWN) {
                __atomic_add_fetch(&gKeyVolDownPresses, 1u, __ATOMIC_RELAXED);
                TB710FU_LOG("keys: vol_down down\n");
            }
            if (rising & TB710FU_KEY_SAMPLE_POWER) {
                __atomic_add_fetch(&gKeyPowerPresses, 1u, __ATOMIC_RELAXED);
                pwrSleepDeadlineNs = 0u;
                sysSleepDeadlineNs = 0u;
                wakePromoteRetryNs = 0u;
                wakePromoteReason = nullptr;
                bool ready = true;
                const bool closed = standbyCoverClosed();
                const bool entering = !closed && gEntryKey.press();
                const uint32_t touchTicket = gTouchResume.ticket();
                const bool retry = !closed && !entering && tb710fu_gop_retry_on_power &&
                                   tb710fu_gop_retry_on_power(&ready);
                if (entering || retry || tb710fu_backlight_is_off()) {
                    pwrSwallowed = true;
                    pwrDownNs = holdUntilNs = 0;
                    if (ready && !closed && (!retry || !standbyCoverClosed())) {
                        if (!entering) (void)tb710fu_backlight_power(true);
                        if (auto *root = ::IOService::getPMRootDomain()) {
                            root->requestUserActive(gKeysDevice, "PowerButton");
                        }
                        __atomic_add_fetch(&gKeyWakes, 1u, __ATOMIC_RELAXED);
                    }
                    if (retry && ready) resumeTouchAfterPanel(touchTicket);
                } else {
                    pwrSwallowed = false;
                    pwrDownNs = now;
                    // macOS debounces Consumer Power for 350 ms. Keep short
                    // taps visible to loginwindow only when resume is armed and
                    // keep-awake (no_sleep) is not active.
                    if (__atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE) &&
                        !__atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE))
                        holdUntilNs = now + 420000000ull;
                    TB710FU_LOG("keys: power down (awake)\n");
                }
            }
            if (falling & TB710FU_KEY_SAMPLE_POWER) {
                const uint64_t heldMs = pwrDownNs ? ((now - pwrDownNs) / 1000000ull) : 0ull;
                TB710FU_LOG("keys: power up held=%llums swallowed=%u bl_off=%u\n",
                            (unsigned long long)heldMs, pwrSwallowed ? 1u : 0u,
                            tb710fu_backlight_is_off() ? 1u : 0u);
                if (!pwrSwallowed && heldMs > 0ull && heldMs < 1500ull && !tb710fu_backlight_is_off()) {
                    /* When no_sleep is enabled, extinguish backlight immediately without
                     * forwarding CONSUMER_POWER to loginwindow (keeps Wi-Fi/SSH/CDC online).
                     * Otherwise give macOS 600 ms to act on CONSUMER_POWER via Display PM. */
                    const bool noSleep = __atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) != 0;
                    pwrSleepDeadlineNs = now + (noSleep ? 50000000ull : 600000000ull);
                }
                pwrSwallowed = false;
                pwrDownNs = 0u;
            }

            uint8_t hidSample = cur;
            if (now < holdUntilNs && !pwrSwallowed) hidSample |= TB710FU_KEY_SAMPLE_POWER;
            if (pwrSwallowed ||
                (__atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) != 0 &&
                 pwrDownNs != 0u && (now - pwrDownNs) < 1500000000ull)) {
                hidSample = (uint8_t)(hidSample & ~TB710FU_KEY_SAMPLE_POWER);
            }
            hidSample = volume.map(hidSample, __atomic_load_n(&gSwapVolume, __ATOMIC_ACQUIRE));
            const bool chord = shortcutEnabled && chordSample &&
                shortcut.update(cur, physical, !tb710fu_backlight_is_off(), now);
            keys_submit(tb710fu_keys_hid_bits(shortcut.filter(hidSample)));
            if (chord) (void)kbd_enqueue_item(tb710fu_vk::AccessibilityChord::tap());
            prevStable = cur;
        }

        const uint64_t pollTime = now_ns();
        pogo_idle_poll(pollTime);
        tb710fu_pen_dock_poll(pollTime / 1000000ull);

        /* Flip-cover Hall sensor (TLMM GPIO66: active-low + pull-up, 60 ms debounce) */
        if (gCoverPin.va != 0) {
            const int32_t rawClosed = ((rd32(gCoverPin, 0x0004u) & 1u) == 0u) ? 1 : 0;
            if (rawClosed == coverRaw) {
                if (coverCount < TB710FU_COVER_DEBOUNCE_TICKS) ++coverCount;
            } else {
                coverRaw = rawClosed;
                coverCount = 1u;
            }
            if (coverCount >= TB710FU_COVER_DEBOUNCE_TICKS) {
                const int32_t prevClosed = __atomic_load_n(&gCoverClosed, __ATOMIC_RELAXED);
                if (prevClosed != rawClosed) {
                    __atomic_store_n(&gCoverClosed, rawClosed, __ATOMIC_RELEASE);
                    if (tb710fu_backlight_is_off()) tb710fu_touch_panel_changed();
                    if (prevClosed >= 0) {
                        if (rawClosed) {
                            pwrSleepDeadlineNs = 0u;
                            wakePromoteRetryNs = 0u;
                            wakePromoteReason = nullptr;
                            // Serialize even an apparently redundant OFF with
                            // the early blank's in-flight restore.
                            const bool wasLit = !tb710fu_backlight_is_off();
                            if (tb710fu_backlight_power(false) && wasLit) {
                                TB710FU_LOG("cover: closed (GPIO66=0) -> backlight OFF\n");
                                __atomic_add_fetch(&gCoverCloses, 1u, __ATOMIC_RELAXED);
                            }
                            if (!__atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) &&
                                __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE)) {
                                sysSleepDeadlineNs = now + 1500000000ull;
                            }
                        } else {
                            pwrSleepDeadlineNs = 0u;
                            sysSleepDeadlineNs = 0u;
                            if (tb710fu_backlight_is_off()) {
                                TB710FU_LOG("cover: open (GPIO66=1) -> wake + backlight ON\n");
                                (void)tb710fu_backlight_power(true);
                                if (auto *root = ::IOService::getPMRootDomain()) {
                                    root->requestUserActive(gKeysDevice, "HallCover");
                                }
                                __atomic_add_fetch(&gCoverOpens, 1u, __ATOMIC_RELAXED);
                            }
                        }
                    }
                }
            }
        }

        {
            const uint64_t dl = __atomic_load_n(&gTorchDeadlineNs, __ATOMIC_ACQUIRE);
            if (dl && now >= dl) torchExpire(keysSampled);
        }

        // A distant timeout (including the 60 s torch limit) needs no extra
        // polls. Keep both edges of a key, its HID hold and Hall debounce at
        // 10 ms. Re-read time after I/O only if a pending deadline needs it.
        const bool active = !keysSampled || pressed || prevStable || releasingWake ||
                            (now < holdUntilNs && !pwrSwallowed) ||
                            (coverCount > 0 && coverCount < TB710FU_COVER_DEBOUNCE_TICKS);
        const uint64_t torch = __atomic_load_n(&gTorchDeadlineNs, __ATOMIC_ACQUIRE);
        const bool pending = pwrSleepDeadlineNs || sysSleepDeadlineNs || wakePromoteRetryNs || torch;
        IOSleep(keys_poll_wait_ms(active, !active && pending ? now_ns() : now,
                                  pwrSleepDeadlineNs, sysSleepDeadlineNs, wakePromoteRetryNs, torch));
    }
    __atomic_store_n(&gKeysReady, 0u, __ATOMIC_RELEASE);
    pogo_idle_wake();
    torchPark(true);
    tb710fu_pen_dock_off();
    TB710FU_LOG("keys: loop ended\n");
    thread_terminate(current_thread());
}

/* PMK8550 RTC through the SPMI observer reader: 32-bit LE seconds at
 * register 0x48 (PPID SID=0/PID=0x061, see Opd2515AuxProto.h). XNU's
 * clock_wakeup_calendar_legacy() needs this UTC time at wake because the
 * SoC generic counter stops during platform sleep. */
bool rtc_read_counter(uint32_t *out)
{
    const int apid = __atomic_load_n(&gRtcApid, __ATOMIC_ACQUIRE);
    if (!out || apid < 0 || !gSpmi.core) {
        snprintf(gRtcStatus, sizeof(gRtcStatus), "rtc: apid=%d unavailable", apid);
        return false;
    }
    uint32_t first = 0u;
    uint32_t lastLe = 0u, lastBe = 0u;
    int lastRc = 0;
    bool haveFirst = false;
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        uint8_t b[4] = {0u, 0u, 0u, 0u};
        int rc = 0;
        for (unsigned i = 0u; i < 4u; ++i) {
            rc = tb710fu_spmi_read8(&gSpmi, apid, (uint8_t)(0x48u + i), &b[i]);
            if (rc != 0) break;
        }
        lastRc = rc;
        if (rc == 0) {
            lastLe = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                     ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
            lastBe = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                     ((uint32_t)b[2] << 8) | ((uint32_t)b[3]);
            if (haveFirst && (lastLe == first || lastLe == first + 1u)) {
                *out = lastLe;
                return true;
            }
            // A carry between byte reads can tear the first value. Look
            // for two consecutive good samples without scheduling a timer.
            first = lastLe;
            haveFirst = true;
        } else if (attempt + 1u < 4u) {
            IOSleep(1); // Allow a failed observer transaction to settle.
        }
    }
    snprintf(gRtcStatus, sizeof(gRtcStatus),
             "rtc: apid=%d owner=%u ctrl=0x%02x raw=%u be=%u rc=%d attempts=%u result=read_fail",
             apid, (unsigned)gRtcOwner, (unsigned)gRtcCtrl, (unsigned)lastLe, (unsigned)lastBe,
             lastRc, 4u);
    return false;
}

void rtc_update_anchor(void)
{
    uint32_t raw = 0u;
    if (!rtc_read_counter(&raw)) return;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0u;
    clock_get_calendar_microtime(&sec, &usec);
    if (sec < 1704067200 || sec > 2524608000) {
        snprintf(gRtcStatus, sizeof(gRtcStatus),
                 "rtc: apid=%d raw=%u wall=%llu result=waiting_clock",
                 __atomic_load_n(&gRtcApid, __ATOMIC_ACQUIRE), (unsigned)raw,
                 (unsigned long long)sec);
        return;
    }
    const uint32_t seq = __atomic_load_n(&gRtcAnchorSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gRtcAnchorSeq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    __atomic_store_n(&gRtcAnchorRaw, raw, __ATOMIC_RELAXED);
    __atomic_store_n(&gRtcAnchorSec, (uint64_t)sec, __ATOMIC_RELAXED);
    __atomic_store_n(&gRtcAnchorUsec, (uint64_t)usec, __ATOMIC_RELAXED);
    __atomic_store_n(&gRtcAnchorSeq, seq + 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRtcAnchorValid, 1, __ATOMIC_RELEASE);
    snprintf(gRtcStatus, sizeof(gRtcStatus),
             "rtc: apid=%d owner=%u ctrl=0x%02x raw=%u anchor_raw=%u anchor_wall=%llu result=anchor_ok",
             __atomic_load_n(&gRtcApid, __ATOMIC_ACQUIRE), (unsigned)gRtcOwner,
             (unsigned)gRtcCtrl, (unsigned)raw, (unsigned)raw, (unsigned long long)sec);
}

int rtcStatusControl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return SYSCTL_OUT(req, gRtcStatus, (int)strlen(gRtcStatus) + 1);
}

void registerRtcStatusSysctl(void)
{
    auto &oid = gRtcStatusOid;
    if (oid.oid_name != nullptr) return;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_rtc_status";
    oid.oid_handler = rtcStatusControl;
    oid.oid_fmt = "A";
    oid.oid_descr = "TB710FU PMK8550 RTC read status for XNU wake clock";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

void keys_start(void)
{
    {
        IOLock *ledLock = pogo_led_lock();
        if (ledLock) {
            IOLockLock(ledLock);
            tb710fu_pogo_led_init(&gPogoLed);
            gPogoLedLocalToggleNs = 0u;
            pogo_led_publish_want_locked();
            __atomic_store_n(&gPogoLedResyncPending, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(ledLock);
        }
    }
    if (!map_region(TB710FU_SPMI_CORE_BASE, TB710FU_SPMI_CORE_BYTES, gSpmiCore) ||
        !map_region(TB710FU_SPMI_OBS_BASE, TB710FU_SPMI_OBS_BYTES, gSpmiObs) ||
        !map_region(TB710FU_SPMI_CNFG_BASE, TB710FU_SPMI_CNFG_BYTES, gSpmiCnfg)) {
        TB710FU_LOG("keys: SPMI windows did not map\n");
        return;
    }
    gSpmi.core = &gSpmiCore;
    gSpmi.obs = &gSpmiObs;
    gSpmi.cnfg = &gSpmiCnfg;
    gSpmi.ee = TB710FU_SPMI_EE;
    gSpmi.read32 = spmi_read;
    gSpmi.write32 = spmi_write;
    gSpmi.barrier = spmi_barrier;
    gSpmi.ctx = nullptr;

    {
        int result = tb710fu_keys_open(&gSpmi, &gKeys);

        if (result != 0) {
            TB710FU_LOG("keys: arbiter unusable (%d)\n", result);
            return;
        }
    }
    TB710FU_LOG("keys: PON apid=%d PM8550-GPIO6 apid=%d\n", gKeys.pon_apid, gKeys.gpio_apid);

    /* PMK8550 RTC: publish its 1 Hz wall time to XNU's PEGetUTCTimeOfDay. */
    {
        int rApid = -1;
        const uint32_t rtcPpid = (TB710FU_PMIC_SID_PMK8550 << 8) | 0x061u;
        if (tb710fu_spmi_find_apid(&gSpmi, rtcPpid, &rApid) == 0 && rApid >= 0) {
            __atomic_store_n(&gRtcApid, rApid, __ATOMIC_RELEASE);
            gRtcOwner = (uint8_t)(rd32(gSpmiCnfg, TB710FU_SPMI_CNFG_OWNER + 4u * (uint32_t)rApid) & 7u);
            if (tb710fu_spmi_read8(&gSpmi, rApid, 0x46u, &gRtcCtrl) != 0) gRtcCtrl = 0u;
            uint32_t rsec = 0u;
            const bool ok = rtc_read_counter(&rsec);
            TB710FU_LOG("rtc: PMK8550 apid=%d ctrl=0x%02x read=%s raw=%u\n", rApid,
                        (unsigned)gRtcCtrl, ok ? "ok" : "fail", (unsigned)rsec);
        } else {
            snprintf(gRtcStatus, sizeof(gRtcStatus), "rtc: PMK8550 APID 0x%03x not found", rtcPpid);
            TB710FU_LOG("rtc: PMK8550 RTC APID not found\n");
        }
        registerRtcStatusSysctl();
    }

    /* Flip-cover Hall sensor: TLMM GPIO66 (ACTIVE_LOW | PULL_UP) */
    if (map_region(TB710FU_TLMM_BASE + (uint64_t)TB710FU_GPIO_COVER_HALL * TB710FU_TLMM_GPIO_STRIDE,
                   TB710FU_TLMM_GPIO_STRIDE, gCoverPin)) {
        wr32(gCoverPin, 0x0000u, 3u); /* func=0 (GPIO), OE=0 (input), pull-up=3 */
        const int32_t initClosed = ((rd32(gCoverPin, 0x0004u) & 1u) == 0u) ? 1 : 0;
        __atomic_store_n(&gCoverClosed, initClosed, __ATOMIC_RELEASE);
        TB710FU_LOG("cover: GPIO66 mapped (initial=%s)\n", initClosed ? "closed" : "open");
    }

    /* Rear Flash/Torch LED: PM8550 MVFLASH 4-ch (SID=1, PID=0xEE, channels 1 & 4) */
    {
        int fApid = -1;
        if (tb710fu_spmi_find_apid(&gSpmi, TB710FU_PM8550_FLASH_PPID, &fApid) == 0 && fApid >= 0) {
            const uint32_t owner = rd32(gSpmiCnfg, TB710FU_SPMI_CNFG_OWNER + 4u * (uint32_t)fApid) & 7u;
            uint8_t fType = 0u, fSub = 0u;
            if (owner == TB710FU_SPMI_EE &&
                tb710fu_spmi_read8(&gSpmi, fApid, 0x04u, &fType) == 0 &&
                tb710fu_spmi_read8(&gSpmi, fApid, 0x05u, &fSub) == 0 &&
                fType == 0x18u && fSub == 0x07u) {
                if (map_region(TB710FU_SPMI_CHNLS_BASE + (uint64_t)fApid * TB710FU_SPMI_CHNLS_STRIDE,
                               TB710FU_SPMI_CHNLS_STRIDE, gFlashCh)) {
                    gFlashApid = fApid;
                    __atomic_store_n(&gTorchLock, IOLockAlloc(), __ATOMIC_RELEASE);
                    TB710FU_LOG("torch: PM8550 MVFLASH 4ch apid=%d ready\n", gFlashApid);
                }
            } else {
                TB710FU_LOG("torch: PM8550 0x1ee skipped (apid=%d owner=%u type=0x%02x sub=0x%02x)\n",
                            fApid, owner, fType, fSub);
            }
        }
    }

    if (!ensure_hid_family()) return;
    if (!gHidResource) gHidResource = wait_for_hid_resource(5000u);
    if (!gHidResource) {
        TB710FU_LOG("keys: IOResources absent\n");
        return;
    }
    gKeysDevice = create_hid_device("TB710FU Keys", 0x01u, 0x06u, 0x17EFu, 0x0002u, gBuf->keysVtable,
                                    kHidKeys);
    if (!gKeysDevice) return;
    if (!start_hid_device(gKeysDevice, "TB710FU Keys")) {
        gKeysDevice->release();
        gKeysDevice = nullptr;
        return;
    }
    gKeysReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_HID_KEY_BYTES, kIODirectionNone);
    if (!gKeysReport) {
        TB710FU_LOG("keys: report buffer allocation failed\n");
        return;
    }
    tb710fu_key_filter_reset(&gKeyFilter);
    memset(gLastKeys, 0, sizeof(gLastKeys));
    gKeysReportSent = false;

    registerStandby();
    if (kernel_thread_start(keys_thread_entry, nullptr, &gKeysThread) != KERN_SUCCESS) {
        TB710FU_LOG("keys: poll thread did not start\n");
        return;
    }
    thread_deallocate(gKeysThread);
    gKeysThread = nullptr;
    __atomic_store_n(&gKeysReady, 1u, __ATOMIC_RELEASE);
    TB710FU_LOG("keys: poll thread running\n");

    gKeyboardDevice = create_hid_device("TB710FU Keyboard", 0x01u, 0x06u, 0x17EFu, 0x0004u,
                                        gBuf->keyboardVtable, kHidKeyboard);
    if (gKeyboardDevice) {
        if (start_hid_device(gKeyboardDevice, "TB710FU Keyboard")) {
            gKeyboardReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_HID_KEYBOARD_BYTES, kIODirectionNone);
            TB710FU_LOG("keyboard: Pogo HID keyboard ready (%p)\n", (void *)gKeyboardDevice);
        } else {
            gKeyboardDevice->release();
            gKeyboardDevice = nullptr;
        }
    }

    load_native_trackpad_kext();
    gPogoTrackpadDevice = create_hid_device("Apple Internal Keyboard / Trackpad", 0x01u, 0x02u, 0x0u, 0x0u,
                                            gBuf->pogoTrackpadVtable, kHidPogoTrackpad);
    if (gPogoTrackpadDevice) {
        gPogoTrackpadDevice->setProperty("Tb710fuNativeKextLoad",
                                         (unsigned)gPogoNativeKextLoadResult, 32);
        gPogoTrackpadDevice->setProperty("Tb710fuMultitouchKextLoad",
                                         (unsigned)gPogoMultitouchKextLoadResult, 32);
        gPogoTrackpadDevice->setProperty("Tb710fuTrackpadPersonality",
                                         gPogoTrackpadPersonalityInstalled ? 1u : 0u, 32);
        if (start_hid_device(gPogoTrackpadDevice, "Magic Trackpad 2")) {
            gPogoTrackpadReport = IOBufferMemoryDescriptor::withCapacity(TB710FU_MT2_REPORT_MAX, kIODirectionNone);
            pogo_tp_diag_publish();
            TB710FU_LOG("pogo: native Magic Trackpad 2 HID ready (%p)\n", (void *)gPogoTrackpadDevice);
        } else {
            gPogoTrackpadDevice->release();
            gPogoTrackpadDevice = nullptr;
        }
    }

    if (pogo_init(&gPogoState)) {
        if (gPogoState.railsVoted && __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE))
            tb710fu_pen_dock_init();
        auto pogoEntry = [](void *, wait_result_t) {
            bool wasAttached = false;
            bool firstAttachDone = false;
            bool connected = false;
            uint32_t attachRxFrames = 0u;
            uint32_t retryCount = 0u;
            uint64_t lastKickNs = 0u;
            uint64_t nextLedAttemptNs = 0u;
            uint64_t lastTouchEmitWallNs = 0u;
            bool capsWasDown = false;
            uint32_t padEpoch = __atomic_load_n(&gPogoPadEpoch, __ATOMIC_ACQUIRE);
            struct tb710fu_pogo_tp_state pogoTrackpad;

            tb710fu_pogo_tp_init(&pogoTrackpad);

            auto emitKb = [&]() {
                Report rep = {};
                bool capsDown = false;
                for (unsigned i = 0u; i < 6u; ++i) {
                    if (gPogoState.keys.kb_keys[i] == 0x39u) capsDown = true;
                }
                (void)tb710fu_pogo_key_build_report(&gPogoState.keys, rep, sizeof(rep));
                /* Mirror the physical Caps key-down edge so the indicator also
                 * tracks input-source switching, while 0x39 still reaches macOS. */
                if (capsDown && !capsWasDown) pogo_led_note_local_toggle();
                capsWasDown = capsDown;
                if (memcmp(rep, gPogoState.lastKbReport, sizeof(rep)) != 0) {
                    const Report up = {};
                    // A failed release remains pending under the shared lock.
                    if (keyboard_submit(KeySource::Pogo, rep) || !memcmp(rep, up, sizeof(rep)))
                        memcpy(gPogoState.lastKbReport, rep, sizeof(rep));
                }
            };

            auto flushTrackpad = [&](uint64_t at_ns) {
                struct tb710fu_pogo_tp_report reports[TB710FU_POGO_TP_MAX_REPORTS];
                const unsigned produced = tb710fu_pogo_tp_cancel(&pogoTrackpad, at_ns, reports);
                for (unsigned r = 0u; r < produced; ++r) pogo_trackpad_submit(&reports[r]);
                tb710fu_pogo_tp_init(&pogoTrackpad);
            };

            auto resetNativeButtons = [&]() {
                gPogoState.btnRaw = gPogoState.btnRawCount = gPogoState.btnCommitted = 0u;
                gPogoState.physClickIsRight = false;
            };

            auto updateButtons = [&](uint8_t rawButtons, unsigned activeCount) -> uint8_t {
                if (rawButtons == gPogoState.btnRaw) {
                    if (gPogoState.btnRawCount < 2u) ++gPogoState.btnRawCount;
                } else {
                    gPogoState.btnRaw = rawButtons;
                    gPogoState.btnRawCount = 1u;
                }
                if (gPogoState.btnRawCount >= 2u && gPogoState.btnCommitted != gPogoState.btnRaw) {
                    const uint8_t prevB = gPogoState.btnCommitted;
                    gPogoState.btnCommitted = gPogoState.btnRaw;
                    if (prevB == 0u && gPogoState.btnCommitted == 1u && activeCount >= 2u)
                        gPogoState.physClickIsRight = true;
                    else if (gPogoState.btnCommitted == 0u)
                        gPogoState.physClickIsRight = false;
                }
                {
                    uint8_t outButtons = gPogoState.btnCommitted;
                    if (outButtons == 1u && gPogoState.physClickIsRight) outButtons = 2u;
                    return outButtons;
                }
            };

            auto resetInput = [&]() {
                gPogoState.parseState = 0u;
                gPogoState.rxRawLen = 0u;
                tb710fu_pogo_key_release_all(&gPogoState.keys);
                emitKb();
                // Cancel also handles a held physical button without contacts.
                flushTrackpad(now_ns());
                resetNativeButtons();
                lastTouchEmitWallNs = 0u;
            };

            auto resetSession = [&]() {
                connected = false;
                resetInput();
                /* The mirrored Caps state survives detach/attach. Only the
                 * link generation is invalidated, so the next connected
                 * session re-applies the current desired value. */
                pogo_led_note_link_lost();
                nextLedAttemptNs = 0u;
            };

            uint64_t nextReleaseNs = 0u;
            while (!gStop) {
                if (__atomic_load_n(&gKeyboardState.releasePending, __ATOMIC_ACQUIRE) &&
                    now_ns() >= nextReleaseNs) {
                    const Report up = {};
                    keyboard_submit(KeySource::Retry, up);
                    nextReleaseNs = now_ns() + 25000000ull;
                }
                const uint32_t epoch = __atomic_load_n(&gPogoPadEpoch, __ATOMIC_ACQUIRE);
                if (epoch != padEpoch) {
                    resetInput();
                    padEpoch = epoch;
                }
                if (!__atomic_load_n(&gPogoEnabled, __ATOMIC_ACQUIRE) || !gPogoState.mapped) {
                    IOSleep(100);
                    continue;
                }
                bool nowAttached = (rd32(gPogoState.plugPin, 0x0004u) & 1u) == 0u;
                if (!nowAttached && wasAttached) {
                    IOSleep(30);
                    nowAttached = (rd32(gPogoState.plugPin, 0x0004u) & 1u) == 0u;
                }
                gPogoState.attached = nowAttached;
                const uint64_t now = now_ns();
                if (__atomic_load_n(&gPogoLedResyncPending, __ATOMIC_ACQUIRE) &&
                    __atomic_exchange_n(&gPogoLedResyncPending, 0u, __ATOMIC_ACQ_REL) &&
                    connected) {
                    pogo_led_note_link_refresh();
                    nextLedAttemptNs = 0u;
                }
                if (nowAttached && !wasAttached) {
                    wasAttached = true;
                    resetSession();
                    attachRxFrames = gPogoState.rxFrames;
                    retryCount = 0u;
                    lastKickNs = now;
                    if (firstAttachDone) {
                        (void)pogo_vote_vrm_rails(&gPogoState);
                        IOSleep(40);
                    }
                    firstAttachDone = true;
                    TB710FU_LOG("pogo: keyboard attached (GPIO81=0 uart=%u rails=%u)\n",
                                gPogoState.uartReady ? 1u : 0u, gPogoState.railsVoted ? 1u : 0u);
                    if (gPogoState.uartReady) {
                        if ((rd32(gPogoState.se7, TB710FU_GENI_STATUS) & TB710FU_GENI_S_STATUS_ACTIVE) == 0u) {
                            pogo_se_arm_rx(&gPogoState);
                        }
                        pogo_led_note_link_refresh();
                        nextLedAttemptNs = 0u;
                        (void)pogo_send_enable_seq(&gPogoState, true);
                    }
                } else if (!nowAttached && wasAttached) {
                    wasAttached = false;
                    resetSession();
                    TB710FU_LOG("pogo: keyboard detached (GPIO81=1)\n");
                }
                if (!nowAttached || !gPogoState.uartReady) {
                    if (!gPogoState.uartReady) IOSleep(50);
                    else pogo_idle_wait(padEpoch, now);
                    continue;
                }

                /* 256B: pogo_uart_read_bytes drains all RX FIFO words and drops
                 * anything past cap; 64B silently lost tail bytes on bursts. */
                uint8_t chunk[256];
                const size_t n = pogo_uart_read_bytes(&gPogoState, chunk, sizeof(chunk));
                for (size_t i = 0u; i < n; ++i) {
                    const uint8_t b = chunk[i];
                    if (gPogoState.parseState == 0u) {
                        if (b == TB710FU_POGO_PPP_FLAG1) {
                            gPogoState.parseState = 1u;
                            gPogoState.rxRawLen = 0u;
                            gPogoState.rxRaw[gPogoState.rxRawLen++] = b;
                        }
                    } else if (gPogoState.parseState == 1u) {
                        if (b == TB710FU_POGO_PPP_FLAG2) {
                            gPogoState.parseState = 2u;
                            gPogoState.rxRaw[gPogoState.rxRawLen++] = b;
                        } else if (b != TB710FU_POGO_PPP_FLAG1) {
                            gPogoState.parseState = 0u;
                            gPogoState.rxRawLen = 0u;
                        }
                    } else {
                        if (b == TB710FU_POGO_PPP_FLAG1) {
                            if (gPogoState.rxRawLen < 4u) {
                                gPogoState.parseState = 1u;
                                gPogoState.rxRawLen = 1u;
                                gPogoState.rxRaw[0] = TB710FU_POGO_PPP_FLAG1;
                            } else {
                                if (gPogoState.rxRawLen < sizeof(gPogoState.rxRaw)) {
                                    gPogoState.rxRaw[gPogoState.rxRawLen++] = b;
                                }
                                uint8_t pay[128];
                                const int plen = pogo_ppp_decode_frame(gPogoState.rxRaw, gPogoState.rxRawLen, pay, sizeof(pay));
                                gPogoState.parseState = 0u;
                                gPogoState.rxRawLen = 0u;
                                if (plen <= 0) {
                                    ++gPogoState.rxErrors;
                                    continue;
                                }
                                const uint8_t evt = pay[0];
                                if (evt == TB710FU_POGO_EVT_HOST_CMD_ECHO) {
                                    ++gPogoState.echoFrames;
                                    continue;
                                }
                                ++gPogoState.rxFrames;
                                if (evt == TB710FU_POGO_EVT_KEYPRESS && plen >= 9) {
                                    tb710fu_pogo_key_on_keypress(&gPogoState.keys, pay, (size_t)plen);
                                    emitKb();
                                } else if (evt == TB710FU_POGO_EVT_MMKEY && plen >= 6) {
                                    const unsigned keyFlags =
                                        tb710fu_pogo_key_on_mmkey(&gPogoState.keys, pay, (size_t)plen);
                                    if (keyFlags & TB710FU_POGO_KEY_FLAG_FN_TOGGLED) {
                                        TB710FU_LOG("pogo: fnMode=%u\n", gPogoState.keys.fn_mode ? 1u : 0u);
                                    }
                                    if (keyFlags & TB710FU_POGO_KEY_FLAG_TP_TOGGLED) {
                                        gPogoState.tpDisabled = !gPogoState.tpDisabled;
                                        flushTrackpad(now);
                                        resetNativeButtons();
                                        TB710FU_LOG("pogo: touchpad disabled=%u\n", gPogoState.tpDisabled ? 1u : 0u);
                                    }
                                    emitKb();
                                } else if (evt == TB710FU_POGO_EVT_SYNC_UPLINK) {
                                    if (!connected) {
                                        connected = true;
                                        TB710FU_LOG("pogo: uplink sync (0x16) -> connected\n");
                                        pogo_led_note_link_refresh();
                                        nextLedAttemptNs = 0u;
                                        (void)pogo_send_enable_seq(&gPogoState, false);
                                    }
                                } else if (evt == TB710FU_POGO_EVT_TOUCH && plen >= 3 && !gPogoState.tpDisabled) {
                                    const uint8_t rawButtons = pay[2] & 0x03u;
                                    const unsigned fingers = (pay[1] > 1u) ? ((unsigned)(pay[1] - 1u) / 5u) : 0u;
                                    if (fingers <= 4u && (size_t)plen >= 3u + 5u * fingers) {
                                        struct tb710fu_pogo_tp_contact rawContacts[TB710FU_POGO_TP_FINGERS_MAX];
                                        unsigned rawCount = 0u;
                                        unsigned activeCount = 0u;
                                        uint16_t seenRawIds = 0u;
                                        bool saneTouch = true;
                                        for (unsigned f = 0u; f < fingers; ++f) {
                                            const size_t off = 3u + 5u * f;
                                            const uint8_t rawId = (uint8_t)((pay[off] >> 4) & 0x0Fu);
                                            const uint16_t rawX = (uint16_t)(pay[off + 1u] | (pay[off + 2u] << 8));
                                            const uint16_t rawY = (uint16_t)(pay[off + 3u] | (pay[off + 4u] << 8));
                                            /* Reject byte-loss/desync frames that slip past the 8-bit
                                             * additive checksum: duplicate raw IDs or impossible
                                             * active coordinates. Tip=0 coords are frozen downstream. */
                                            if ((seenRawIds & (uint16_t)(1u << rawId)) != 0u ||
                                                ((pay[off] & 0x01u) != 0u &&
                                                 (rawX > (uint16_t)(TB710FU_POGO_TP_X_MAX + 32u) ||
                                                  rawY > (uint16_t)(TB710FU_POGO_TP_Y_MAX + 32u)))) {
                                                saneTouch = false;
                                                break;
                                            }
                                            seenRawIds |= (uint16_t)(1u << rawId);
                                            if (rawCount < TB710FU_POGO_TP_FINGERS_MAX) {
                                                rawContacts[rawCount].id = rawId;
                                                rawContacts[rawCount].tip = (uint8_t)(pay[off] & 0x01u);
                                                rawContacts[rawCount].x = rawX;
                                                rawContacts[rawCount].y = rawY;
                                                ++rawCount;
                                            }
                                            if ((pay[off] & 0x01u) != 0u) {
                                                ++activeCount;
                                            }
                                        }
                                        if (!saneTouch) {
                                            ++gPogoState.rxErrors;
                                            continue;
                                        }
                                        const uint8_t outButtons = updateButtons(rawButtons, activeCount);
                                        const uint64_t frameNowNs = now_ns();
                                        const bool pureMove =
                                            tb710fu_pogo_tp_is_pure_move(&pogoTrackpad, rawContacts,
                                                                         rawCount, outButtons != 0u ? 1u : 0u) != 0;
                                        /* Direct, zero-queue emission with real per-frame time. Only
                                         * skip intermediate pure-movement frames bunched <5 ms apart
                                         * (keeping position/time pairing exact without adding latency
                                         * or queueing press/lift transitions). */
                                        if (pureMove && lastTouchEmitWallNs != 0u &&
                                            (frameNowNs - lastTouchEmitWallNs) < 5000000ull) {
                                            continue;
                                        }
                                        /* Native-only: absolute Pogo contacts always go to the
                                         * MTCompactV7 trackpad; legacy relative mouse, wheel and
                                         * gesture simulation paths are retired. */
                                        {
                                            struct tb710fu_pogo_tp_report reports[TB710FU_POGO_TP_MAX_REPORTS];
                                            const unsigned produced = tb710fu_pogo_tp_feed(
                                                &pogoTrackpad, frameNowNs, rawContacts, rawCount,
                                                outButtons != 0u ? 1u : 0u, reports);
                                            for (unsigned r = 0u; r < produced; ++r) {
                                                pogo_trackpad_submit(&reports[r]);
                                            }
                                        }
                                        lastTouchEmitWallNs = frameNowNs;
                                    }
                                }
                            }
                        } else if (gPogoState.rxRawLen < 96u) {
                            gPogoState.rxRaw[gPogoState.rxRawLen++] = b;
                        } else {
                            ++gPogoState.rxErrors;
                            gPogoState.parseState = 0u;
                            gPogoState.rxRawLen = 0u;
                        }
                    }
                }
                /* Apply the host's latest LED Output.  A successful UART write
                 * means the command left the kernel, not that firmware ACKed
                 * it; a failed write stays pending and is retried on a bounded
                 * cadence. A link refresh cancels the old retry delay. */
                if (connected && now >= nextLedAttemptNs) {
                    uint8_t wantLed = 0u;
                    if (pogo_led_wants_send(&wantLed)) {
                        uint8_t ledCmd[5] = { 0x6Au, 0x03u, 0x27u, 0x01u, 0x00u };
                        ledCmd[4] = wantLed;
                        const int sent = pogo_send_cmd(&gPogoState, ledCmd, sizeof(ledCmd)) ? 1 : 0;
                        pogo_led_note_send(wantLed, sent);
                        nextLedAttemptNs = sent ? 0u : now + 250000000ull;
                    }
                }
                if (gPogoState.rxFrames == attachRxFrames && retryCount < 6u &&
                    now >= lastKickNs && (now - lastKickNs) >= 1500000000ull) {
                    ++retryCount;
                    lastKickNs = now;
                    pogo_led_note_link_refresh();
                    nextLedAttemptNs = 0u;
                    (void)pogo_send_enable_seq(&gPogoState, true);
                }
                IOSleep(1);
            }
            resetInput();
            thread_terminate(current_thread());
        };
        if (kernel_thread_start(pogoEntry, nullptr, &gPogoThread) == KERN_SUCCESS) {
            thread_deallocate(gPogoThread);
            gPogoThread = nullptr;
        }
    }
}

} /* namespace */

extern "C" int tb710fu_rtc_get_utctime(uint64_t *sec, uint32_t *usec)
{
    uint32_t raw = 0u;
    if (!sec || !usec || !rtc_read_counter(&raw)) return 0;
    if (__atomic_load_n(&gRtcAnchorValid, __ATOMIC_ACQUIRE) == 0) {
        snprintf(gRtcStatus, sizeof(gRtcStatus),
                 "rtc: raw=%u result=no_anchor", (unsigned)raw);
        return 0;
    }
    uint32_t anchorRaw = 0u;
    uint64_t anchorSec = 0u;
    uint32_t anchorUsec = 0u;
    bool consistent = false;
    for (unsigned attempt = 0u; attempt < 8u; ++attempt) {
        const uint32_t s1 = __atomic_load_n(&gRtcAnchorSeq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        anchorRaw = __atomic_load_n(&gRtcAnchorRaw, __ATOMIC_RELAXED);
        anchorSec = __atomic_load_n(&gRtcAnchorSec, __ATOMIC_RELAXED);
        anchorUsec = (uint32_t)__atomic_load_n(&gRtcAnchorUsec, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&gRtcAnchorSeq, __ATOMIC_RELAXED);
        if (s1 == s2) {
            consistent = true;
            break;
        }
    }
    if (!consistent) return 0;
    const uint32_t delta = raw - anchorRaw;
    if (delta > 30u * 86400u) {
        snprintf(gRtcStatus, sizeof(gRtcStatus),
                 "rtc: raw=%u anchor_raw=%u delta=%u result=delta_range",
                 (unsigned)raw, (unsigned)anchorRaw, (unsigned)delta);
        return 0;
    }
    const uint64_t wall = anchorSec + (uint64_t)delta;
    if (wall < 1704067200ull || wall > 2524608000ull) {
        snprintf(gRtcStatus, sizeof(gRtcStatus),
                 "rtc: raw=%u anchor_raw=%u delta=%u wall=%llu result=wall_range",
                 (unsigned)raw, (unsigned)anchorRaw, (unsigned)delta, (unsigned long long)wall);
        return 0;
    }
    snprintf(gRtcStatus, sizeof(gRtcStatus),
             "rtc: raw=%u anchor_raw=%u anchor_wall=%llu delta=%u utc=%llu result=ok",
             (unsigned)raw, (unsigned)anchorRaw, (unsigned long long)anchorSec,
             (unsigned)delta, (unsigned long long)wall);
    *sec = wall;
    *usec = anchorUsec;
    return 1;
}

extern "C" uint32_t tb710fu_qup1_vote_update(uint32_t mask, uint32_t value)
{
    IOLock *lock = __atomic_load_n(&gQupVoteLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return UINT32_MAX;
        IOLock *expected = nullptr;
        if (__atomic_compare_exchange_n(&gQupVoteLock, &expected, fresh, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
            lock = expected;
        }
    }
    IOLockLock(lock);
    if (!gQupVote.va && !map_region(TB710FU_GCC_QUP1_VOTE_BASE, 0x1000u, gQupVote)) {
        IOLockUnlock(lock);
        return UINT32_MAX;
    }
    const uint32_t prev = rd32(gQupVote, TB710FU_GCC_QUP1_VOTE_OFF);
    if (mask != 0u && prev != UINT32_MAX) {
        const uint32_t next = (prev & ~mask) | (value & mask);
        if (next != prev) {
            wr32(gQupVote, TB710FU_GCC_QUP1_VOTE_OFF, next);
        }
    }
    IOLockUnlock(lock);
    return prev;
}

extern "C" void tb710fu_input_type(const char *text)
{
    if (!gKeyboardDevice || !gKeyboardVtableReady || !gKeyboardReport || !gBuf) {
        printf("TB710FU Keyboard: unavailable\n");
        return;
    }
    auto sendKey = [](uint8_t mod, uint8_t code) {
        const Report rep = {mod, 0u, code};
        const Report up = {};
        if (!keyboard_submit(KeySource::Console, rep)) return false;
        IOSleep(30);
        if (!keyboard_submit(KeySource::Console, up)) return false;
        IOSleep(30);
        return true;
    };
    unsigned sent = 0u;
    if (text) {
        for (const char *p = text; *p != '\0'; ++p) {
            const char c = *p;
            uint8_t mod = 0u;
            uint8_t code = 0u;
            if (c >= 'a' && c <= 'z') {
                code = (uint8_t)(0x04u + (c - 'a'));
            } else if (c >= 'A' && c <= 'Z') {
                mod = 0x02u;
                code = (uint8_t)(0x04u + (c - 'A'));
            } else if (c >= '1' && c <= '9') {
                code = (uint8_t)(0x1Eu + (c - '1'));
            } else if (c == '0') {
                code = 0x27u;
            } else if (c == ' ') {
                code = 0x2Cu;
            } else if (c == '-') {
                code = 0x2Du;
            } else if (c == '_') {
                mod = 0x02u; code = 0x2Du;
            } else if (c == '.') {
                code = 0x37u;
            } else if (c == '/') {
                code = 0x38u;
            } else if (c == '=') {
                code = 0x2Eu;
            } else if (c == '+') {
                mod = 0x02u; code = 0x2Eu;
            } else if (c == ';') {
                code = 0x33u;
            } else if (c == ':') {
                mod = 0x02u; code = 0x33u;
            } else if (c == '\'') {
                code = 0x34u;
            } else if (c == '"') {
                mod = 0x02u; code = 0x34u;
            } else if (c == '~') {
                mod = 0x02u; code = 0x35u;
            } else if (c == '|') {
                mod = 0x02u; code = 0x31u;
            } else if (c == '@') {
                mod = 0x02u; code = 0x1Fu;
            } else if (c == '!') {
                mod = 0x02u; code = 0x1Eu;
            }
            if (code) {
                if (!sendKey(mod, code)) {
                    printf("TB710FU Keyboard: interrupted after %u chars\n", sent);
                    return;
                }
                ++sent;
            }
        }
    }
    if (!sendKey(0u, 0x28u)) return; /* Return / Enter */
    printf("TB710FU Keyboard: typed %u chars + Enter\n", sent);
}

static int flash_spmi_write8(uint8_t reg, uint8_t value)
{
    if (gFlashCh.va == 0) return -1;
    wr32(gFlashCh, 0x10u, (uint32_t)value); /* WDATA0 */
    wr32(gFlashCh, TB710FU_SPMI_CMD, ((uint32_t)reg << 4)); /* OP_EXT_WRITEL = 0 */
    for (unsigned poll = 0u; poll < TB710FU_SPMI_POLLS; ++poll) {
        const uint32_t status = rd32(gFlashCh, TB710FU_SPMI_STATUS);
        if ((status & TB710FU_SPMI_STATUS_DONE) != 0u) {
            return (status & TB710FU_SPMI_STATUS_ERRORS) != 0u ? -2 : 0;
        }
    }
    return -3;
}

extern "C" int tb710fu_cover_is_closed(void)
{
    return (int)__atomic_load_n(&gCoverClosed, __ATOMIC_ACQUIRE);
}

extern "C" uint64_t tb710fu_pen_sleep_token(void)
{
    return gPenSleep.token();
}

extern "C" void tb710fu_pen_sleep_relit(uint64_t token)
{
    if (!tb710fu_backlight_is_off()) endPenSleep(Tb710fuPenSleep::Relit, token);
}

extern "C" int tb710fu_double_tap_wake_get(void)
{
    return __atomic_load_n(&gDtwEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" void tb710fu_touch_panel_changed(void)
{
    __atomic_fetch_add(&gDarkTouchEvent, 1u, __ATOMIC_RELEASE);
    thread_wakeup(event_t(&gDarkTouchEvent));
}

extern "C" void tb710fu_double_tap_wake_set(int enabled)
{
    const int32_t value = enabled ? 1 : 0;
    if (__atomic_exchange_n(&gDtwEnabled, value, __ATOMIC_ACQ_REL) != value &&
        tb710fu_backlight_is_off()) tb710fu_touch_panel_changed();
}

extern "C" int tb710fu_no_sleep_get(void)
{
    return __atomic_load_n(&gNoSleepEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" void tb710fu_no_sleep_set(int enabled)
{
    const int value = enabled ? 1 : 0;
    if (__atomic_exchange_n(&gNoSleepEnabled, value, __ATOMIC_ACQ_REL) != value)
        __atomic_add_fetch(&gKeepChanges, 1u, __ATOMIC_RELEASE);
}

extern "C" size_t tb710fu_standby_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    uint32_t edges = 0, failures = 0;
    uint64_t awake = 0, dark = 0;
    const int off = tb710fu_backlight_snapshot(&edges, &awake, &dark, &failures);
    if (off < 0) return 0;
    const int n = snprintf(dst, capacity,
        "v=1 off=%d edges=%u awake_ms=%llu dark_ms=%llu failures=%u keep=%d keep_changes=%u "
        "ready=%u setup_err=%d requests=%u will=%u cancel=%u entries=%u restores=%u powered=%u phase=%u reason=%u",
        off, edges, (unsigned long long)awake, (unsigned long long)dark, failures,
        tb710fu_no_sleep_get(), __atomic_load_n(&gKeepChanges, __ATOMIC_ACQUIRE),
        __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_ACQUIRE),
        (int)__atomic_load_n(&gStandbyFail, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gStandbyRequests, __ATOMIC_RELAXED),
        __atomic_load_n(&gStandbyWill, __ATOMIC_RELAXED),
        __atomic_load_n(&gStandbyCancelled, __ATOMIC_RELAXED),
        armcpu_sleep_stats.entries, __atomic_load_n(&gStandbyRestored, __ATOMIC_RELAXED),
        __atomic_load_n(&gStandbyPowered, __ATOMIC_RELAXED),
        armcpu_sleep_stats.phase, armcpu_sleep_stats.last_reason);
    return n > 0 && (size_t)n < capacity ? (size_t)n : 0;
}

extern "C" bool tb710fu_touch_has_fw(void)
{
    return __atomic_load_n(&gTouchReady, __ATOMIC_ACQUIRE) && gTouchFwLock &&
           gTouchFw != nullptr && gTouchFwBytes > 0u;
}

extern "C" int tb710fu_cdc_keep_in_sleep_get(void)
{
    return __atomic_load_n(&gCdcKeepInSleep, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_cdc_keep_in_sleep_set(int enabled)
{
    if (enabled < 0) enabled = 0;
    if (enabled > 2) enabled = 2;
    __atomic_store_n(&gCdcKeepInSleep, enabled, __ATOMIC_RELEASE);
}

extern "C" size_t tb710fu_sleep_drain_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0u;
    int n = snprintf(dst, capacity, "%s", gSleepDrain.text);
    return n > 0 ? ((size_t)n < capacity ? (size_t)n : capacity - 1u) : 0u;
}

extern "C" uint32_t tb710fu_pen_activity(void)
{
    // Detection notifications alone repeat even with no writing. A new
    // in-range sequence must have a real coordinate packet.
    const uint32_t seq = __atomic_load_n(&gPenApproaches, __ATOMIC_ACQUIRE);
    return (seq << 2) | tb710fu_pen_dock_state();
}

extern "C" int tb710fu_pen_get(void)
{
    return __atomic_load_n(&gPenEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" int tb710fu_pen_sleep_get(void)
{
    return __atomic_load_n(&gPenSleepEnabled, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_pen_sleep_set(int enabled)
{
    const int val = enabled == 1;
    if (__atomic_exchange_n(&gPenSleepEnabled, val, __ATOMIC_ACQ_REL) != val)
        __atomic_add_fetch(&gPenSleepChanges, 1u, __ATOMIC_RELEASE);
    if (enabled != 1) endPenSleep(Tb710fuPenSleep::Disabled);
}

extern "C" bool tb710fu_pen_sleep_tickle(IOService *device, const char *reason)
{
    return gPenSleep.owner() && device &&
           gPenSleep.displayTickle(device->getRegistryEntryID(), reason, now_ns());
}

extern "C" size_t tb710fu_pen_sleep_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    auto &s = gPenSleep;
    const int n = snprintf(dst, capacity,
        "v=1 enabled=%d ready=%d pending=%d active=%d starts=%u attempts=%u missing=%u "
        "rejected=%u busy=%u acquired=%u released=%u expired=%u tickles=%u last=%u latency_us=%u "
        "changes=%u pen=%d",
        tb710fu_pen_sleep_get(), __atomic_load_n(&gKeysReady, __ATOMIC_ACQUIRE) && gPenSleepWork,
        s.token() != 0, s.owner() != 0, s.read(s.starts), s.read(s.attempts), s.read(s.missing),
        s.read(s.rejected), s.read(s.busy), s.read(s.acquired), s.read(s.released),
        s.read(s.expired), s.read(s.tickles), s.read(s.last), s.read(s.latencyUs),
        __atomic_load_n(&gPenSleepChanges, __ATOMIC_ACQUIRE), tb710fu_pen_get());
    return n > 0 && (size_t)n < capacity ? (size_t)n : 0;
}

// Separate from the fixed v1 field record. End counts describe windows,
// including failed matches. Filtered counts only accepted fallback tickles,
// never raw pen activity. Hold time uses awake time at actual open and close.
extern "C" size_t tb710fu_pen_sleep_detail(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    using S = Tb710fuPenSleep;
    auto &s = gPenSleep;
    const int n = snprintf(dst, capacity,
        "v=1 starts=%u coalesced=%u acquired=%u released=%u filtered=%u last_held_us=%llu "
        "timeout=%u cancelled=%u refused=%u waking=%u relit=%u disabled=%u pen_off=%u stopped=%u",
        s.read(s.starts), s.read(s.coalesced), s.read(s.acquired), s.read(s.released), s.read(s.tickles),
        (unsigned long long)__atomic_load_n(&s.lastHeldUs, __ATOMIC_ACQUIRE), s.read(s.expired),
        s.read(s.ended[S::Cancelled]), s.read(s.ended[S::Refused]), s.read(s.ended[S::Waking]),
        s.read(s.ended[S::Relit]), s.read(s.ended[S::Disabled]), s.read(s.ended[S::PenOff]),
        s.read(s.ended[S::Stopped]));
    return n > 0 && (size_t)n < capacity ? (size_t)n : 0;
}

extern "C" void tb710fu_pen_set(int enabled)
{
    const int val = enabled ? 1 : 0;
    const int prev = __atomic_exchange_n(&gPenEnabled, val, __ATOMIC_ACQ_REL);
    if (prev != val || (!__atomic_load_n(&gPenCmdPending, __ATOMIC_ACQUIRE) &&
                        __atomic_load_n(&gPenLastCmdRc, __ATOMIC_ACQUIRE) != TB710FU_NVT_OK))
        apply_pen_mode();
    if (!val) {
        endPenSleep(Tb710fuPenSleep::PenOff);
        __atomic_store_n(&gPenProUntilNs, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&gPenProManual, 0, __ATOMIC_RELEASE);
        tb710fu_pen_pairing_set(0);
        tb710fu_pen_dock_off();
    }
}

extern "C" int tb710fu_pen_quiet_get(void)
{
    return __atomic_load_n(&gPenQuiet, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_pen_quiet_set(int quiet)
{
    __atomic_store_n(&gPenQuiet, quiet == 1, __ATOMIC_RELEASE);
}

extern "C" int tb710fu_pen_ink_get(void)
{
    return __atomic_load_n(&gPenInk, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_pen_ink_set(int ink)
{
    __atomic_store_n(&gPenInk, ink == 1, __ATOMIC_RELEASE);
}

extern "C" int tb710fu_pen_profile_get(void)
{
    return __atomic_load_n(&gPenProManual, __ATOMIC_ACQUIRE);
}

extern "C" void tb710fu_pen_profile_set(int manual)
{
    __atomic_store_n(&gPenProManual, manual == 1 && tb710fu_pen_get() ? 1 : 0, __ATOMIC_RELEASE);
}

extern "C" int tb710fu_pen_pro_get(void)
{
    return __atomic_load_n(&gPenProUntilNs, __ATOMIC_ACQUIRE) > now_ns() &&
           tb710fu_pen_get() && !tb710fu_backlight_is_off();
}

extern "C" void tb710fu_pen_pro_set(int connected)
{
    const uint64_t until = connected && tb710fu_pen_get() && !tb710fu_backlight_is_off()
                         ? now_ns() + 65000000000ull : 0;
    __atomic_store_n(&gPenProUntilNs, until, __ATOMIC_RELEASE);
}

extern "C" int tb710fu_pen_pairing_get(void)
{
    return __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE) > now_ns() &&
           tb710fu_pen_get() && !tb710fu_backlight_is_off();
}

extern "C" void tb710fu_pen_pairing_set(int searching)
{
    const uint64_t until = searching && tb710fu_pen_get() && !tb710fu_backlight_is_off()
                         ? now_ns() + 30000000000ull : 0;
    __atomic_store_n(&gPenPairUntilNs, until, __ATOMIC_RELEASE);
    if (!until) pen_tip_for_search(nullptr, 0, 0);
}

extern "C" uint64_t tb710fu_pen_search_tip(void)
{
    const uint64_t request = __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE);
    if (!request || request != __atomic_load_n(&gPenTipUntilNs, __ATOMIC_ACQUIRE) ||
        !tb710fu_pen_pairing_get()) return 0;
    const uint64_t peer = __atomic_load_n(&gPenTipPeer, __ATOMIC_ACQUIRE);
    return request == __atomic_load_n(&gPenPairUntilNs, __ATOMIC_ACQUIRE) &&
           request == __atomic_load_n(&gPenTipUntilNs, __ATOMIC_ACQUIRE) ? peer : 0;
}

extern "C" size_t tb710fu_touch_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    const uint64_t mode = __atomic_load_n(&gPublishedMode, __ATOMIC_ACQUIRE);
    const int n = snprintf(dst, capacity,
        "mode=%u seq=%u frames=%u contacts=%u delivered=%u direct_peak=%u key_peak=%u "
        "cancelled=%u hid_failures=%u pad_failures=%u pad_releases=%u toggles=%u last_toggle_us=%u "
        "pointer_reports=%u pointer_failures=%u fw_addon=%u cancel_resume=%u "
        "raw_contacts=%u fw_stops=%u fw_info=%u fw_prefix=%u fw_loads=%u fw_ok=%u "
        "fw_cause=%u fw_rc=%d fw_reset=%u fw_page=%u fw_stage=%u fw_attempt=%u fw_ms=%u",
        uint32_t(mode), uint32_t(mode >> 32),
        __atomic_load_n(&gTouchFrames, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchContacts, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchActiveReports, __ATOMIC_RELAXED),
        __atomic_load_n(&gDirectPeak, __ATOMIC_RELAXED),
        __atomic_load_n(&gKeyPeak, __ATOMIC_RELAXED),
        __atomic_load_n(&gCancelled, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchReportFailures, __ATOMIC_RELAXED),
        __atomic_load_n(&gTrackpadFailures, __ATOMIC_RELAXED),
        __atomic_load_n(&gTrackpadReleases, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchHotSwitches, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchSwitchUs, __ATOMIC_RELAXED),
        __atomic_load_n(&gPointerReports, __ATOMIC_RELAXED),
        __atomic_load_n(&gPointerFailures, __ATOMIC_RELAXED),
        (gTouchFw && gTouchFwBytes > 0u) ? 1u : 0u,
        __atomic_load_n(&gTouchCancelResume, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchRawContacts, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.stops, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.info, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.prefix, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.loads, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.ok, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.cause, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.rc, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gTouchWake.reset, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.page, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.stage, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.attempt, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchWake.ms, __ATOMIC_RELAXED));
    return n <= 0 ? 0 : size_t(n) < capacity ? size_t(n) : capacity - 1;
}

extern "C" size_t tb710fu_pen_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    const int enabled = tb710fu_pen_get();
    const bool queued = __atomic_load_n(&gPenDirty, __ATOMIC_ACQUIRE);
    const uint64_t command = __atomic_load_n(&gPenCommandStatus, __ATOMIC_ACQUIRE);
    const unsigned pending = queued || (command & 0x100u);
    const int rc = pending ? -1 : int32_t(command >> 32);
    const int mode = queued ? enabled : int8_t(command);
    const unsigned attempts = queued ? 0u : unsigned((command >> 16) & 0xffffu);
    const int ack = rc == -1 ? -1 : (rc == TB710FU_NVT_OK ? 1 : 0);
    const uint64_t last = __atomic_load_n(&gPenLastSampleNs, __ATOMIC_ACQUIRE);
    const uint32_t live = __atomic_load_n(&gPenLive, __ATOMIC_ACQUIRE);
    const uint64_t now = now_ns();
    const long long ageMs = last && now >= last ? (long long)((now - last) / 1000000ull) : -1;
    const auto dock = tb710fu_pen_dock_read(now / 1000000ull);
    const int pro = tb710fu_pen_pro_get();
    const int manual = tb710fu_pen_profile_get();
    char battery[8] = "unknown";
    const unsigned level = (live >> 8) & 0xffu;
    const bool known = enabled && (live & 0x10u) && level && level <= 100u &&
                       last && now >= last && now - last < TB710FU_NVT_PEN_TAIL_NS;
    if (known) snprintf(battery, sizeof(battery), "%u", level);
    const int length = snprintf(dst, capacity,
        "enabled=%d ack=%d rc=%d pending=%u attempts=%u command=%d touch_ready=%u fw=%u hid_ready=%u "
        "samples=%u frames=%u in_range=%u tip=%u buttons=%u battery=%s battery_source=%s "
        "charging=%s age_ms=%lld mode_event=%d mode_frames=%u metadata=%u tip_peer=%u invalid=%u "
        "tails=%u hid_errors=%u touch_errors=%u tip_down=%u tip_up=%u light_down=%u "
        "hall_mask=%d hall_age_ms=%d dock=%u dock_phase=%s dock_reason=%s cps_level=%d cps_age_ms=%d dock_peer=%u "
        "raw_64=%u raw_128=%u raw_256=%u raw_512=%u raw_8191=%u raw_over=%u "
        "first_64=%u first_128=%u first_256=%u first_512=%u first_8191=%u first_over=%u "
        "peak_64=%u peak_128=%u peak_256=%u peak_512=%u peak_8191=%u peak_over=%u "
        "zero_active=%u zero_buttons=%u pro_link=%d pro_ack=%d tip_published=%d "
        "pro_manual=%d spi_peak=%u hid_peak=%u ink=%d quiet=%d",
        enabled, ack, rc, pending,
        attempts, mode,
        __atomic_load_n(&gTouchReady, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gTouchFwVer, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenHidReady, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gPenSamples, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFrames, __ATOMIC_RELAXED),
        (live >> 4) & 1u, live & 1u, (live >> 1) & 3u, battery, known ? "nvt" : "unknown",
        dock.charging, ageMs, __atomic_load_n(&gPenModeEvent, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenModeFrames, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenMetadata, __ATOMIC_RELAXED),
        unsigned(tb710fu_pen_search_tip() != 0),
        __atomic_load_n(&gPenInvalid, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenTailReleases, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenHidErrors, __ATOMIC_RELAXED),
        __atomic_load_n(&gTouchErrors, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenTipDown, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenTipUp, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenLightDown, __ATOMIC_RELAXED), dock.hall, dock.hall_age_ms,
        dock.activity, dock.phase, dock.reason, dock.percent, dock.age_ms, dock.peer_state,
        __atomic_load_n(&gPenRaw[0], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenRaw[1], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenRaw[2], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenRaw[3], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenRaw[4], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenRaw[5], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[0], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[1], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[2], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[3], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[4], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenFirst[5], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[0], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[1], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[2], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[3], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[4], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenNativePeaks[5], __ATOMIC_RELAXED),
        __atomic_load_n(&gPenSwitchOnly, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenSwitchHeld, __ATOMIC_RELAXED), pro,
        (pro || (manual && enabled && !tb710fu_backlight_is_off()))
            ? __atomic_load_n(&gPenProAck, __ATOMIC_ACQUIRE) : -1,
        __atomic_load_n(&gPenPublishedTip, __ATOMIC_ACQUIRE), manual,
        __atomic_load_n(&gPenSpiRange.peak, __ATOMIC_RELAXED),
        __atomic_load_n(&gPenHidRange.peak, __ATOMIC_RELAXED),
        tb710fu_pen_ink_get(), tb710fu_pen_quiet_get());
    if (length < 0) { dst[0] = '\0'; return 0; }
    return (size_t)length < capacity ? (size_t)length : capacity - 1u;
}

extern "C" int tb710fu_pogo_get(void)
{
    return __atomic_load_n(&gPogoEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" void tb710fu_pogo_set(int enabled)
{
    __atomic_store_n(&gPogoEnabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
    if (!enabled) __atomic_add_fetch(&gPogoPadEpoch, 1u, __ATOMIC_RELEASE);
    pogo_idle_wake();
}

extern "C" int tb710fu_pogo_attached_get(void)
{
    if (!gPogoState.mapped) return -1;
    return (rd32(gPogoState.plugPin, 0x0004u) & 1u) == 0u ? 1 : 0;
}

extern "C" size_t tb710fu_torch_status(char *dst, size_t capacity)
{
    if (!dst || !capacity) return 0;
    IOLock *lock = __atomic_load_n(&gTorchLock, __ATOMIC_ACQUIRE);
    tb710fu_torch::Gate gate = {};
    int ma = -1;
    if (lock) {
        IOLockLock(lock);
        gate = gTorchGate;
        ma = tb710fu_torch_get_ma();
        IOLockUnlock(lock);
    }
    const bool worker = __atomic_load_n(&gKeysReady, __ATOMIC_ACQUIRE) &&
                        !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE);
    const int target = tb710fu_torch::targetMa(gate, ma);
    const int n = snprintf(dst, capacity,
        "mapped=%d worker_ready=%d suspended=%d stopped=%d retry_off=%d known=%d request_ma=%d target_ma=%d",
        lock && gFlashApid >= 0 && gFlashCh.va, worker, gate.suspended, gate.terminal,
        gate.retryOff, target >= 0, ma, target);
    if (n < 0) { dst[0] = '\0'; return 0; }
    return (size_t)n < capacity ? (size_t)n : capacity - 1u;
}

extern "C" int tb710fu_torch_get_ma(void)
{
    return (int)__atomic_load_n(&gTorchMa, __ATOMIC_ACQUIRE);
}

namespace {
int torchApplyLocked(int ma)
{
    const uint64_t deadline = __atomic_load_n(&gTorchDeadlineNs, __ATOMIC_RELAXED);
    const auto result = tb710fu_torch::apply(ma, [](uint8_t reg, uint8_t *value) {
        return tb710fu_spmi_read8(&gSpmi, gFlashApid, reg, value);
    }, flash_spmi_write8);
    if (result != tb710fu_torch::RetryOff) {
        if (result != tb710fu_torch::Applied) ma = 0;
        __atomic_store_n(&gTorchMa, ma, __ATOMIC_RELEASE);
    }
    const auto next = gTorchGate.after(result, ma, now_ns(), deadline, TB710FU_TORCH_AUTO_OFF_NS);
    __atomic_store_n(&gTorchDeadlineNs, next, __ATOMIC_RELEASE);
    return result == tb710fu_torch::Applied ? 0 : EIO;
}

void torchExpire(bool sampled)
{
    IOLock *lock = __atomic_load_n(&gTorchLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    const bool resumedBus = sampled && __atomic_load_n(&gTorchBoardRestored, __ATOMIC_ACQUIRE);
    if (gTorchGate.expired(now_ns(), __atomic_load_n(&gTorchDeadlineNs, __ATOMIC_RELAXED), resumedBus))
        (void)torchApplyLocked(0);
    IOLockUnlock(lock);
}

void torchPark(bool terminal)
{
    IOLock *lock = __atomic_load_n(&gTorchLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    __atomic_store_n(&gTorchBoardRestored, false, __ATOMIC_RELEASE);
    gTorchGate.park(terminal);
    // Include unconfirmed enables even when the last confirmed current was zero.
    if (__atomic_load_n(&gTorchDeadlineNs, __ATOMIC_RELAXED)) {
        unsigned attempts = 0;
        while (attempts++ < 3u && torchApplyLocked(0) != 0) {}
        if (gTorchGate.retryOff) TB710FU_LOG("torch: PMIC shutdown unconfirmed after retries\n");
    }
    IOLockUnlock(lock);
}

void torchResume()
{
    IOLock *lock = __atomic_load_n(&gTorchLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    gTorchGate.resume();
    if (!gTorchGate.terminal && gTorchGate.retryOff) (void)torchApplyLocked(0);
    IOLockUnlock(lock);
}
} // namespace

extern "C" int tb710fu_torch_set_ma(int ma)
{
    IOLock *lock = __atomic_load_n(&gTorchLock, __ATOMIC_ACQUIRE);
    if (!lock || gFlashApid < 0 || !gFlashCh.va) return ENODEV;
    if (ma < 0) ma = 0;
    if (ma > TB710FU_TORCH_MAX_MA) ma = TB710FU_TORCH_MAX_MA;
    IOLockLock(lock);
    const bool worker = __atomic_load_n(&gKeysReady, __ATOMIC_ACQUIRE) && !__atomic_load_n(&gStop, __ATOMIC_ACQUIRE);
    const uint64_t deadline = __atomic_load_n(&gTorchDeadlineNs, __ATOMIC_RELAXED);
    int result;
    if (ma && !gTorchGate.permit(worker, now_ns(), deadline)) {
        result = worker ? EBUSY : ENODEV;
    } else if (!ma && (gTorchGate.suspended || gTorchGate.terminal)) {
        result = deadline ? EBUSY : 0;
    } else {
        result = torchApplyLocked(ma);
    }
    IOLockUnlock(lock);
    return result;
}

extern "C" void tb710fu_input_report(void)
{
    struct tb710fu_pogo_led_status led = {};
    {
        IOLock *lock = pogo_led_lock();
        if (lock) {
            IOLockLock(lock);
            tb710fu_pogo_led_snapshot(&gPogoLed, &led);
            IOLockUnlock(lock);
        }
    }
    printf("TB710FU PogoRx: rx_frames=%u rx_errors=%u uart=%u attached=%u\n",
           gPogoState.rxFrames, gPogoState.rxErrors,
           gPogoState.uartReady ? 1u : 0u, tb710fu_pogo_attached_get());
    printf("TB710FU Input: touch_ready=%u route=direct mode=%u fw=0x%02x buf=0x%06x frames=%u errors=%u contacts=%u last=%u,%u ptr=%u "
           "irq=%u(%u) keys_ready=%u pwr=%u wakes=%u sleeps=%u vol_up=%u vol_down=%u bl_off=%u touch_hid=%u touch_hid_fail=%u "
           "cover=%d(%u/%u) torch=%dmA dtw=%d(%u) pen=%d(rc=%d,f=%u) pogo=%d(att=%d,uart=%u,rx=%u/%u) "
           "led=%u/%u ep=%u/%u ok=%u fail=%u sys=%u rst=%u\n",
           __atomic_load_n(&gTouchReady, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchSpiMode, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchFwVer, __ATOMIC_RELAXED),
           gChip.event_buf,
           __atomic_load_n(&gTouchFrames, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchErrors, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchContacts, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchLastX, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchLastY, __ATOMIC_RELAXED),
           __atomic_load_n(&gPointerReports, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchIrqAttached, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchIrqCount, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeysReady, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeyPowerPresses, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeyWakes, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeySleeps, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeyVolUpPresses, __ATOMIC_RELAXED),
           __atomic_load_n(&gKeyVolDownPresses, __ATOMIC_RELAXED),
           tb710fu_backlight_is_off() ? 1u : 0u,
           __atomic_load_n(&gTouchActiveReports, __ATOMIC_RELAXED),
           __atomic_load_n(&gTouchReportFailures, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gCoverClosed, __ATOMIC_RELAXED),
           __atomic_load_n(&gCoverCloses, __ATOMIC_RELAXED),
           __atomic_load_n(&gCoverOpens, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gTorchMa, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gDtwEnabled, __ATOMIC_RELAXED),
           __atomic_load_n(&gDtwWakes, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gPenEnabled, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gPenLastCmdRc, __ATOMIC_RELAXED),
           __atomic_load_n(&gPenFrames, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gPogoEnabled, __ATOMIC_RELAXED),
           tb710fu_pogo_attached_get(),
           gPogoState.uartReady ? 1u : 0u,
           gPogoState.rxFrames,
           gPogoState.rxErrors,
           led.desired_caps, led.applied_caps, led.applied_epoch, led.link_epoch,
           led.send_successes, led.send_failures, led.system_updates, led.resends);
    printf("TB710FU Standby: ready=%u fail=%d entries=%u phase=%u reason=%u intid=%u ticks=%u sp=%u masked=%u cf=%u\n",
           __atomic_load_n(&tb710fu_wake_ready, __ATOMIC_RELAXED),
           (int)__atomic_load_n(&gStandbyFail, __ATOMIC_RELAXED),
           armcpu_sleep_stats.entries,
           armcpu_sleep_stats.phase,
           armcpu_sleep_stats.last_reason,
           armcpu_sleep_stats.last_intid,
           armcpu_sleep_stats.ticks,
           armcpu_sleep_stats.spurious,
           armcpu_sleep_stats.masked,
           armcpu_sleep_stats.cpu_off_failures);
}

extern "C" int tb710fu_pogo_led_status_snapshot(struct tb710fu_pogo_led_status *out)
{
    IOLock *lock;
    if (!out) return EINVAL;
    lock = pogo_led_lock();
    if (!lock) return ENOMEM;
    IOLockLock(lock);
    tb710fu_pogo_led_snapshot(&gPogoLed, out);
    IOLockUnlock(lock);
    return 0;
}

/* ---- entry point used by the boot-time service list ---- */

/* Everything below the argument parse is deferred to a worker thread.
 *
 * It must be: tb710fu_input_start() is called on the boot path, before the root
 * volume is mounted. OSMetaClass::preModLoad/postModLoad, the IOHIDDevice C2
 * construction and IOResources waits all take IOKit locks that are not
 * available that early, so doing them inline stalled the boot at the Apple
 * progress bar with the root volume never mounted (pl97b, keys=1).
 * Tb710fuEthernet.cpp has always worked this way for the same reason:
 * tb710fu_ethernet_probe() only spawns ethernetWorker(). */
void input_worker(void *, wait_result_t)
{
    /* Brief settle so IOKit root/resources initialize before probing QUP1/SPMI/I2C. */
    IOSleep(500);
    registerTouchHzSysctl();

    tb710fu_backlight_init();

    if (gOptions.touch_stage != (int)TB710FU_TOUCH_OFF) {
        if (!touch_prepare()) {
            TB710FU_LOG("touch: stopped at stage %d (snapshot)\n", gOptions.touch_stage);
        } else if (gOptions.touch_stage == (int)TB710FU_TOUCH_SNAPSHOT) {
            TB710FU_LOG("touch: snapshot stage complete (no writes performed)\n");
        } else if (!touch_engine()) {
            TB710FU_LOG("touch: stopped at stage %d (engine)\n", gOptions.touch_stage);
        } else if (gOptions.touch_stage == (int)TB710FU_TOUCH_ENGINE) {
            TB710FU_LOG("touch: engine stage complete (no controller traffic)\n");
        } else {
            touch_start();
        }
    }

    if (gOptions.keys_stage == (int)TB710FU_KEYS_ON) keys_start();

    /* Native HID bridges for ADSP sensors (ALS + 3D Accelerometer) when tb710fu-als=1. */
    unsigned alsEnabled = 0;
    if (PE_parse_boot_argn("tb710fu-als", &alsEnabled, sizeof(alsEnabled)) && alsEnabled) {
        if (!gHidResource) gHidResource = wait_for_hid_resource(10000u);
        if (!gSensorHidLock) gSensorHidLock = IOLockAlloc();
        if (gHidResource && gBuf) {
            gAlsDevice = create_hid_device("TB710FU Ambient Light Sensor",
                                           0x20u /* Sensor */, 0x41u /* Ambient Light */,
                                           0x05acu /* AppleHIDALSService VendorID */, 0x8262u,
                                           gBuf->alsVtable, kHidAls);
            gAlsReport = IOBufferMemoryDescriptor::withCapacity(4u, kIODirectionNone);
            if (gAlsDevice && gAlsReport && start_hid_device(gAlsDevice, "TB710FU Ambient Light Sensor")) {
                __atomic_store_n(&gAlsReady, 1u, __ATOMIC_RELEASE);
            }
            gAccelDevice = create_hid_device("TB710FU Accelerometer",
                                             0x20u /* Sensor */, 0x73u /* Accelerometer 3D */,
                                             0x17efu, 0x0006u,
                                             gBuf->accelVtable, kHidAccel);
            gAccelReport = IOBufferMemoryDescriptor::withCapacity(6u, kIODirectionNone);
            if (gAccelDevice && gAccelReport && start_hid_device(gAccelDevice, "TB710FU Accelerometer")) {
                __atomic_store_n(&gAccelReady, 1u, __ATOMIC_RELEASE);
            }
        }
    }

    TB710FU_LOG("input: worker done\n");
    thread_terminate(current_thread());
}

extern "C" bool tb710fu_hid_als_ready(void)
{
    return __atomic_load_n(&gAlsReady, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" void tb710fu_hid_als_report(uint32_t milli_lux)
{
    if (milli_lux > 100000000u) milli_lux = 100000000u;
    __atomic_store_n(&gAlsLastMlux, milli_lux, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&gAlsReady, __ATOMIC_ACQUIRE) || !gAlsDevice || !gAlsReport || !gBuf)
        return;
    uint8_t pkt[4] = {
        (uint8_t)(milli_lux & 0xffu),
        (uint8_t)((milli_lux >> 8) & 0xffu),
        (uint8_t)((milli_lux >> 16) & 0xffu),
        (uint8_t)((milli_lux >> 24) & 0xffu),
    };
    if (gSensorHidLock) IOLockLock(gSensorHidLock);
    (void)submit_report(gAlsDevice, gBuf->alsVtable, gAlsReport, pkt, sizeof(pkt));
    if (gSensorHidLock) IOLockUnlock(gSensorHidLock);
}

extern "C" bool tb710fu_hid_accel_ready(void)
{
    return __atomic_load_n(&gAccelReady, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" void tb710fu_hid_accel_report(int16_t gx_mg, int16_t gy_mg, int16_t gz_mg)
{
    if (!__atomic_load_n(&gAccelReady, __ATOMIC_ACQUIRE) || !gAccelDevice || !gAccelReport || !gBuf)
        return;
    const uint16_t ux = (uint16_t)gx_mg;
    const uint16_t uy = (uint16_t)gy_mg;
    const uint16_t uz = (uint16_t)gz_mg;
    uint8_t pkt[6] = {
        (uint8_t)(ux & 0xffu), (uint8_t)(ux >> 8),
        (uint8_t)(uy & 0xffu), (uint8_t)(uy >> 8),
        (uint8_t)(uz & 0xffu), (uint8_t)(uz >> 8),
    };
    if (gSensorHidLock) IOLockLock(gSensorHidLock);
    (void)submit_report(gAccelDevice, gBuf->accelVtable, gAccelReport, pkt, sizeof(pkt));
    if (gSensorHidLock) IOLockUnlock(gSensorHidLock);
}

extern "C" int tb710fu_input_start(void)
{
    const char *boot;
    const char *error = nullptr;
    thread_t thread = nullptr;
    int blEnabled = 1;

    tb710fu_input_options_default(&gOptions);
    gStop = 0;
    PE_parse_boot_argn("tb710fu-backlight", &blEnabled, sizeof(blEnabled));
    boot = PE_boot_args();
    if (boot && boot[0]) {
        tb710fu_input_bootargs(boot, &gOptions, &error);
        if (error) TB710FU_LOG("boot args: %s\n", error);
    } else {
        /* No textual boot args exposed: read the two levels directly so the
         * subsystem still needs an explicit switch. */
        int touch = 0;
        int keys = 0;
        int value = 0;

        if (PE_parse_boot_argn("tb710fu-touch", &touch, sizeof(touch)) && touch >= 0 &&
            touch <= (int)TB710FU_TOUCH_FULL)
            gOptions.touch_stage = touch;
        if (PE_parse_boot_argn("tb710fu-keys", &keys, sizeof(keys)) && keys >= 0 &&
            keys <= (int)TB710FU_KEYS_ON)
            gOptions.keys_stage = keys;
        if (PE_parse_boot_argn("tb710fu-touch-fuse", &value, sizeof(value)) &&
            (value == 0 || value == 1))
            gOptions.fuse_probe = value;
        if (PE_parse_boot_argn("tb710fu-touch-irq", &value, sizeof(value)) &&
            (value == 0 || value == 1))
            gOptions.use_irq = value;
        if (PE_parse_boot_argn("tb710fu-input-verbose", &value, sizeof(value)) &&
            (value == 0 || value == 1))
            gOptions.verbose = value;
        if (PE_parse_boot_argn("tb710fu-input-frames", &value, sizeof(value)) && value >= 0)
            gOptions.frame_limit = value > 100000 ? 100000 : value;
    }

    TB710FU_LOG("options touch=%d keys=%d backlight=%d fuse=%d irq=%d verbose=%d frames=%d\n",
                gOptions.touch_stage, gOptions.keys_stage, blEnabled, gOptions.fuse_probe,
                gOptions.use_irq, gOptions.verbose, gOptions.frame_limit);

    if (gOptions.touch_stage == (int)TB710FU_TOUCH_OFF &&
        gOptions.keys_stage == (int)TB710FU_KEYS_OFF &&
        blEnabled == 0) {
        TB710FU_LOG("disabled (boot with tb710fu-touch=1..3 / tb710fu-keys=1 / tb710fu-backlight=1)\n");
        return 0;
    }

    /* Extract novatek_nt36532_fw.bin synchronously from NGPUADD2 BEFORE launchd
     * exec releases the RAM addon (same window as A750 and ADSP firmware prep). */
    if (gOptions.touch_stage == (int)TB710FU_TOUCH_FULL && !gTouchFw &&
        tb710fu_fw_open_addon_path && tb710fu_fw_read && tb710fu_fw_close) {
        void *handle = nullptr;
        uint64_t sz = 0u;
        gTouchFwAddonRc = tb710fu_fw_open_addon_path(
            "EFI/UniXNU/firmware/Touch/novatek_nt36532_fw.bin", &handle, &sz);
        if (gTouchFwAddonRc == 0 && handle &&
            sz >= TB710FU_NVT_FW_MIN_BYTES && sz <= TB710FU_NVT_FW_MAX_BYTES) {
            uint8_t *buf = (uint8_t *)IOMallocData((vm_size_t)sz);
            if (buf && tb710fu_fw_read(handle, 0u, buf, (size_t)sz) == 0) {
                struct tb710fu_nvt_firmware parsed{};
                if (tb710fu_nvt_firmware_parse(buf, (size_t)sz, &parsed) == TB710FU_NVT_OK &&
                    parsed.dlm_crc_valid && tb710fu_nvt_validate_download(buf, (size_t)sz) == TB710FU_NVT_OK) {
                    gTouchFw = buf;
                    gTouchFwBytes = (size_t)sz;
                    TB710FU_LOG("firmware: staged %zu bytes from addon (ilm=0x%x+%u dlm=0x%x+%u)\n",
                                gTouchFwBytes, parsed.ilm_address, parsed.ilm_bytes,
                                parsed.dlm_address, parsed.dlm_bytes);
                } else {
                    TB710FU_LOG("firmware: addon image rejected (%llu bytes)\n",
                                (unsigned long long)sz);
                    IOFreeData(buf, (vm_size_t)sz);
                    gTouchFwAddonRc = -42;
                }
            } else if (buf) {
                IOFreeData(buf, (vm_size_t)sz);
                gTouchFwAddonRc = -5;
            }
        }
        if (handle) tb710fu_fw_close(handle);
    }

    if (!gBuf) {
        gBuf = (InputBuffers *)IOMallocData(sizeof(InputBuffers));
        if (!gBuf) {
            TB710FU_LOG("input: failed to allocate InputBuffers (%zu bytes)\n", sizeof(InputBuffers));
            return -1;
        }
        memset(gBuf, 0, sizeof(InputBuffers));
    }

    if (kernel_thread_start(input_worker, nullptr, &thread) != KERN_SUCCESS) {
        TB710FU_LOG("input: worker spawn failed\n");
        return -1;
    }
    /* Drop the creation reference; the worker ends itself with
     * thread_terminate(), exactly as the Ethernet probe does. */
    thread_deallocate(thread);
    TB710FU_LOG("input: worker started\n");
    return 0;
}

/* Quiesce both workers. Terminal: the loops call thread_terminate() on exit,
 * so a stopped subsystem cannot be restarted in the same boot. */
extern "C" void tb710fu_input_stop(void)
{
    __atomic_store_n(&tb710fu_wake_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStop, 1, __ATOMIC_RELEASE);
    pogo_idle_wake();
    endPenSleep(Tb710fuPenSleep::Stopped);
    forget_pen_service();
    torchPark(true);
    tb710fu_pen_dock_suspend(1);
    if (gKbdQueueLock) {
        IOLockLock(gKbdQueueLock);
        IOLockWakeup(gKbdQueueLock, &gKbdQueue, false);
        IOLockUnlock(gKbdQueueLock);
    }
    TB710FU_LOG("stop requested\n");
}

/* Firmware image check. The blob is optional and never uploaded: when the
 * merge packs novatek/novatek_nt36532_fw.bin into an addon entry this
 * validates and fingerprints it. Without it the driver runs on the firmware
 * the controller already has, which is the safe default. */
extern "C" int tb710fu_input_firmware_check(const void *image, unsigned bytes)
{
    struct tb710fu_nvt_firmware firmware;
    int result = tb710fu_nvt_firmware_parse((const uint8_t *)image, bytes, &firmware);

    if (result != TB710FU_NVT_OK) {
        TB710FU_LOG("firmware: image rejected (%u bytes)\n", bytes);
        return -1;
    }
    TB710FU_LOG("firmware: ilm=0x%06x+%u sram=0x%06x dlm=0x%06x+%u sram=0x%06x crc=%s bytes=%u\n",
                firmware.ilm_address, firmware.ilm_bytes, firmware.ilm_sram,
                firmware.dlm_address, firmware.dlm_bytes, firmware.dlm_sram,
                firmware.dlm_crc_valid ? "ok" : "MISMATCH", firmware.image_bytes);
    return 0;
}
