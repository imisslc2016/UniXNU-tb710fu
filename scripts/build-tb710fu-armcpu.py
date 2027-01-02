#!/usr/bin/env python3
"""Build the pinned ArmCpu sleep driver with TB710FU LPI and PON support.

The upstream driver already serializes boot CPU SPI-IPI setup. Preserve its
resume path and the existing board-specific PCIe LPI dispatch.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# GICv3 LPI dispatch, emitted next to the generated ArmCpu.cpp.
# Origin: fakerUZI/tb710fu-macos patches/armcpu/ArmGicLpi.h (same board).
ARM_GIC_LPI_HEADER = '''#pragma once
#include <stdint.h>

// GICv3 LPI (Locality-specific Peripheral Interrupt) dispatch.
//
// Origin: fakerUZI/tb710fu-macos patches/armcpu/ArmGicLpi.h (same board).
// Reason: a PCIe MSI on SM8650 is delivered as an LPI (INTID >= 8192). The
// pinned ArmCpu::interrupt() treats every INTID >= 1020 as "special" and
// returns from the drain, so an LPI is acknowledged and immediately completed
// without ever reaching a device handler. WCN7850 has no other way to signal a
// completed DMA, so Wi-Fi stalls before the first received frame.
//
// The built-in ITS owner installs one image-lifetime handler before enabling
// LPIs. It resolves only events allocated to its devices. Called in primary IRQ
// context.
using ArmGicLpiHandler = void (*)(uint32_t);
extern "C" bool armcpu_install_lpi_handler(ArmGicLpiHandler handler);

enum class ArmGicIrqClass { legacy, special, extendedOrReserved, lpi };

static constexpr ArmGicIrqClass armGicIrqClass(uint32_t id)
{
    if (id < 1020) return ArmGicIrqClass::legacy;
    if (id < 1024) return ArmGicIrqClass::special;
    if (id < 8192) return ArmGicIrqClass::extendedOrReserved;
    return ArmGicIrqClass::lpi;
}

// Only distributor SPIs have a bit in the suspend keep mask. LPIs can
// reach the storm detector, but the distributor cannot mask them here.
static constexpr bool armGicSleepSpi(uint32_t id, unsigned words)
{
    return id >= 32u && id < 1020u && id / 32u < words;
}

class ArmGicLpiDomain {
    ArmGicLpiHandler handler = nullptr;
public:
    bool install(ArmGicLpiHandler candidate)
    {
        if (!candidate) return false;
        ArmGicLpiHandler expected = nullptr;
        return __atomic_compare_exchange_n(&handler, &expected, candidate, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) || expected == candidate;
    }
    void dispatch(uint32_t intid) const
    {
        const auto deliver = __atomic_load_n(&handler, __ATOMIC_ACQUIRE);
        if (deliver) deliver(intid);
    }
};
'''

ARMCPU_WAKE_SPI = '''static volatile uint32_t gSleepForceWakeSpi = 0;
extern "C" uint32_t armcpu_sleep_force_wake_spi (int set, uint32_t intid)
{
  if (set) { __atomic_store_n (&gSleepForceWakeSpi, (intid >= 32u && intid < 1020u) ? intid : 0u, __ATOMIC_RELEASE); }
  return __atomic_load_n (&gSleepForceWakeSpi, __ATOMIC_ACQUIRE);
}
extern "C" void armcpu_sleep_drop_wake_spi (uint32_t intid)
{
  // Quarantine only this SPI, even if another CPU just selected a different wake source.
  __atomic_compare_exchange_n (&gSleepForceWakeSpi, &intid, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
'''

# TB710FU suspends the PON/Hall poll only for a real power-down. Firmware
# can return inline with an error, or even SUCCESS but no deliverable IRQ.
# Keep ordinary interrupt processing (including the LPI storm guard) intact.
SLEEP_INLINE_RECOVERY = '''    const bool special = intid >= 1020 && intid < 8192;
    if (tickSuspended && tickAt == ARMCPU_SLEEP_NEVER) {
      const uint64_t now = counter ();
      if (!special) {
        emptyInlines = 0;
      } else {
        // Eight empty returns within one missing poll interval indicate no progress.
        if (emptyInlines == 0 || now - firstEmpty >= tickTicks) {
          firstEmpty = now;
          emptyInlines = 0;
        }
        if (++emptyInlines >= 8) { deepState = 0; }
      }
      if (deepState == 0) {
        // Stay in WFI for this cycle. Keep the original resume callback paired.
        tickAt = now + tickTicks;
        sleepArmTimer (armcpu_sleep_next (wakeAt, tickAt));
      }
    }
    if (special) { continue; }'''


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def transform_armcpu(text):
    patches = (
        # Static kernel linking does not resolve weak_import symbols. XNU (0028)
        # provides arm64_platform_idle_enter_hook / arm64_platform_idle_resume_hook
        # and Tb710fuBacklightPm.cpp provides native_legacy_panel_off; keep only
        # the remaining UniXNU-sheng symbols weak.
        ('extern "C" boolean_t (*arm64_platform_idle_enter_hook) (cpu_id_t cpu_id, boolean_t no_local_timer,\n'
         '                                                        boolean_t (*migrate_local_timers) (void)) __attribute__((weak_import));\n'
         'extern "C" void (*arm64_platform_idle_resume_hook) (cpu_id_t cpu_id) __attribute__((weak_import));\n'
         'extern "C" volatile uint32_t native_legacy_panel_off __attribute__((weak_import));\n'
         'extern "C" volatile uint32_t native_external_display_active __attribute__((weak_import));\n'
         'extern "C" volatile uint32_t sheng_system_sleeping __attribute__((weak_import));\n'
         'extern "C" bool sheng_sched_has_active_gpu_render (void) __attribute__((weak_import));',
         'extern "C" __attribute__((weak)) boolean_t (*arm64_platform_idle_enter_hook) (cpu_id_t cpu_id, boolean_t no_local_timer,\n'
         '                                                                              boolean_t (*migrate_local_timers) (void));\n'
         'extern "C" __attribute__((weak)) void (*arm64_platform_idle_resume_hook) (cpu_id_t cpu_id);\n'
         'extern "C" __attribute__((weak)) volatile uint32_t native_legacy_panel_off;\n'
         'extern "C" __attribute__((weak)) volatile uint32_t native_external_display_active = 0;\n'
         'extern "C" __attribute__((weak)) volatile uint32_t sheng_system_sleeping = 0;\n'
         'extern "C" bool sheng_sched_has_active_gpu_render (void);\n'
         'extern "C" bool tb710fu_dp_dpu_is_active (void);\n'
         'extern "C" bool tb710fu_balanced_idle_guard (void);'),
        # Enable PSCI CPU_SUSPEND adaptive idle core power-down by default
        # (mode 2: panel-off + bright-screen adaptive idle suppressed during active GPU render;
        # pass armcpu-psci-idle=0 to disable) without consuming boot-args bytes.
        ('    unsigned psciIdle = 0;\n'
         '    PE_parse_boot_argn ("armcpu-psci-idle", &psciIdle, sizeof (psciIdle));',
         '    unsigned psciIdle = 2;\n'
         '    PE_parse_boot_argn ("armcpu-psci-idle", &psciIdle, sizeof (psciIdle));'),
        # SM8650Q-AB shares one physical APC1 rail across d1 (A720-low, MPIDR Aff1 5/6)
        # and d2 (Cortex-X4 Prime, Aff1 7). Routing peripheral SPIs to d1 wakes cpu3/4
        # continuously and clamps X4 to 3052 MHz (cc=3) instead of 3302.4 MHz (cc=1).
        # Keep auto SPI routing on independent APC2 A720-high cores (Aff1 3/4, cpu1/2).
        ('  // Auto mode: collect online non-boot P-cores; when >= 2 exist, drop the highest-numbered P-core (Prime core, e.g. X3).\n'
         '  uint32_t targets[ARMCPU_SMP_SLOTS];\n'
         '  unsigned count = 0;\n'
         '  for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; c++) {\n'
         '    if (c == gBootLogicalId || (online & (1U << c)) == 0) { continue; }\n'
         '    if (gCoreClusterType[c] == static_cast<uint8_t> (CLUSTER_TYPE_P)) {\n'
         '      targets[count++] = c;\n'
         '    }\n'
         '  }\n'
         '  if (count >= 2) { --count; }',
         '  // Auto mode: collect online non-boot P-cores, excluding Prime and SM8650 APC1 peer\n'
         '  // cores (Aff1 5/6, d1 A720-low) when independent APC2 P-cores exist, so idle d1 cores\n'
         '  // can stay PSCI power-collapsed and unlock Cortex-X4 3302.4 MHz cc=1 boost.\n'
         '  uint32_t targets[ARMCPU_SMP_SLOTS];\n'
         '  unsigned count = 0;\n'
         '  for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; c++) {\n'
         '    if (c == gBootLogicalId || (online & (1U << c)) == 0) { continue; }\n'
         '    if (gCoreClusterType[c] == static_cast<uint8_t> (CLUSTER_TYPE_P)) {\n'
         '      const uint32_t aff1 = static_cast<uint32_t> ((gCoreAffinity[c] >> 8) & 0xffU);\n'
         '      if (aff1 == 5U || aff1 == 6U) { continue; }\n'
         '      targets[count++] = c;\n'
         '    }\n'
         '  }\n'
         '  if (count >= 2) { --count; }\n'
         '  if (count == 0) {\n'
         '    for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; c++) {\n'
         '      if (c == gBootLogicalId || (online & (1U << c)) == 0) { continue; }\n'
         '      if (gCoreClusterType[c] == static_cast<uint8_t> (CLUSTER_TYPE_P)) {\n'
         '        targets[count++] = c;\n'
         '      }\n'
         '    }\n'
         '    if (count >= 2) { --count; }\n'
         '  }'),
        # The automatic-mode comparison can restore the pinned bright streak
        # gate on non-APC1 secondaries. Keep the APC1 exception by Aff1,
        # other PSCI modes, and the v3 safety checks intact. The board DP
        # path publishes its own atomic scanout bit, independent of the
        # generic external-display flag. Panel-off requires both outputs off.
        ('  const bool panelOff = (&native_legacy_panel_off != nullptr &&\n'
         '                         __atomic_load_n (&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0) && !extDisplayOn;\n'
         '  const bool activeGpu = (&sheng_sched_has_active_gpu_render != nullptr && sheng_sched_has_active_gpu_render ());\n'
         '  const uint32_t parkedMask = __atomic_load_n (&gPsciParkedMask, __ATOMIC_ACQUIRE);\n'
         '  const bool debugSync = debuggerRendezvous ();\n'
         '\n'
         '  if (!armcpu_psci_should_enter_v3 (&pc, mode, id, self->secondary ? 1 : 0, ready ? 1 : 0, sleeping ? 1 : 0,\n'
         '                                    panelOff ? 1 : 0, activeGpu ? 1 : 0, parkedMask, debugSync ? 1 : 0)) {',
         '  const uint32_t aff1 = static_cast<uint32_t> ((gCoreAffinity[id] >> 8) & 0xffU);\n'
         '  const bool apc1Peer = (aff1 == 5U || aff1 == 6U);\n'
         '  const bool panelOff = (&native_legacy_panel_off != nullptr &&\n'
         '                         __atomic_load_n (&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0) &&\n'
         '                        !extDisplayOn && !tb710fu_dp_dpu_is_active ();\n'
         '  const bool rawGpu = (&sheng_sched_has_active_gpu_render != nullptr && sheng_sched_has_active_gpu_render ());\n'
         '  const bool activeGpu = !apc1Peer && rawGpu;\n'
         '  const bool effectivePanelOff = panelOff || (mode == ARMCPU_PSCI_MODE_ADAPTIVE &&\n'
         '                                              (apc1Peer || (!rawGpu && !tb710fu_balanced_idle_guard ())));\n'
         '  const uint32_t parkedMask = __atomic_load_n (&gPsciParkedMask, __ATOMIC_ACQUIRE);\n'
         '  const bool debugSync = debuggerRendezvous ();\n'
         '\n'
         '  if (!armcpu_psci_should_enter_v3 (&pc, mode, id, self->secondary ? 1 : 0, ready ? 1 : 0, sleeping ? 1 : 0,\n'
         '                                    effectivePanelOff ? 1 : 0, activeGpu ? 1 : 0, parkedMask, debugSync ? 1 : 0)) {'),
        # Enable platform sleep by default (pass platform-sleep=0 to disable)
        # without adding bytes to the 1024-byte boot-args budget.
        ('    unsigned sleep = 0;\n'
         '    PE_parse_boot_argn ("platform-sleep", &sleep, sizeof (sleep));',
         '    unsigned sleep = 1;\n'
         '    PE_parse_boot_argn ("platform-sleep", &sleep, sizeof (sleep));'),
        # Do not force a 30-second auto-wake deadline when platform-sleep-wake-after
        # is omitted: TB710FU wakes on PON power key or Hall cover via the virtual timer tick.
        ('    gSleepWakeAfterS = wakeAfter;',
         '    gSleepWakeAfterS = wakeAfter && wakeAfter <= 86400 ? wakeAfter : 0;'),
        # GICv3 LPIs (INTID >= 8192, e.g. WCN7850 PCIe MSIs) also require EOIR1
        # after reading IAR1 so active priority drops and does not block timer/wake IRQs.
        ('  if (id < 1020) { __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory"); }',
         '  if (id < 1020 || id >= 8192) { __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory"); }'),
        # Export runtime deep-sleep controls (wake-after timer, PSCI OSI mode, forced wake SPI,
        # and read-only GICD SPI status) alongside ArmCpu's existing armcpu_sleep_psci_control.
        ('extern "C" int armcpu_sleep_psci_control (int set, uint32_t value)\n'
         '{\n'
         '  if (!gSleepEnabled) { return -1; }\n'
         '  if (!set) { return static_cast<int> (__atomic_load_n (&gSleepPsciState, __ATOMIC_ACQUIRE)); }\n'
         '  if (value != 0 && gSleepDeep == nullptr) {\n'
         '    struct ArmcpuSleepDeepContext *context =\n'
         '      static_cast<struct ArmcpuSleepDeepContext *> (IOMallocZero (sizeof (struct ArmcpuSleepDeepContext)));\n'
         '    if (context == nullptr) { return -12; }\n'
         '    gSleepDeep = context;\n'
         '  }\n'
         '  if (gSleepResetEntry == 0) {\n'
         '    gSleepResetEntry = static_cast<uint64_t> (ml_static_vtop (reinterpret_cast<vm_offset_t> (LowResetVectorBase)));\n'
         '  }\n'
         '  __atomic_store_n (&gSleepPsciState, value, __ATOMIC_RELEASE);\n'
         '  armcpu_sleep_deep[ArmcpuDeepState] = value;\n'
         '  return 0;\n'
         '}',
         'extern "C" uint32_t armcpu_sleep_wake_after (int set, uint32_t seconds)\n'
         '{\n'
         '  if (set) { __atomic_store_n (&gSleepWakeAfterS, seconds <= 86400u ? seconds : 0u, __ATOMIC_RELEASE); }\n'
         '  return __atomic_load_n (&gSleepWakeAfterS, __ATOMIC_ACQUIRE);\n'
         '}\n'
         'extern "C" int32_t armcpu_sleep_set_osi (uint32_t mode)\n'
         '{\n'
         '  if (!gSleepEnabled) { return -1; }\n'
         '  return static_cast<int32_t> (psciCall (gSleepHvc, 0x8400000fULL, mode, 0, 0));\n'
         '}\n'
         + ARMCPU_WAKE_SPI +
         'extern "C" uint32_t armcpu_gic_spi_status (uint32_t intid)\n'
         '{\n'
         '  if (gDist == 0 || intid < 32u || intid >= 1020u) { return 0u; }\n'
         '  const uint32_t w = intid / 32u, bit = 1u << (intid % 32u);\n'
         '  const uint32_t en = (read32 (gDist, 0x100u + 4u * w) & bit) != 0u ? 2u : 0u;\n'
         '  const uint32_t pend = (read32 (gDist, 0x200u + 4u * w) & bit) != 0u ? 1u : 0u;\n'
         '  return en | pend;\n'
         '}\n'
         'extern "C" int armcpu_sleep_psci_control (int set, uint32_t value)\n'
         '{\n'
         '  if (!gSleepEnabled) { return -1; }\n'
         '  if (!set) { return static_cast<int> (__atomic_load_n (&gSleepPsciState, __ATOMIC_ACQUIRE)); }\n'
         '  if (value != 0 && gSleepDeep == nullptr) {\n'
         '    struct ArmcpuSleepDeepContext *context =\n'
         '      static_cast<struct ArmcpuSleepDeepContext *> (IOMallocZero (sizeof (struct ArmcpuSleepDeepContext)));\n'
         '    if (context == nullptr) { return -12; }\n'
         '    gSleepDeep = context;\n'
         '  }\n'
         '  if (gSleepResetEntry == 0) {\n'
         '    gSleepResetEntry = static_cast<uint64_t> (ml_static_vtop (reinterpret_cast<vm_offset_t> (LowResetVectorBase)));\n'
         '  }\n'
         '  __atomic_store_n (&gSleepPsciState, value, __ATOMIC_RELEASE);\n'
         '  armcpu_sleep_deep[ArmcpuDeepState] = value;\n'
         '  return 0;\n'
         '}'),
        ('static bool sleepIsWakeSource (const struct armcpu_sleep_board *board, uint32_t intid)\n'
         '{\n'
         '  for (uint32_t i = 0; board != nullptr && i < board->wake_spi_count; i++) {\n'
         '    if (board->wake_spis[i] == intid) { return true; }\n'
         '  }\n'
         '  return false;\n'
         '}',
         'static bool sleepIsWakeSource (const struct armcpu_sleep_board *board, uint32_t intid)\n'
         '{\n'
         '  const uint32_t forced = __atomic_load_n (&gSleepForceWakeSpi, __ATOMIC_ACQUIRE);\n'
         '  if (forced != 0u && intid == forced) { return true; }\n'
         '  for (uint32_t i = 0; board != nullptr && i < board->wake_spi_count; i++) {\n'
         '    if (board->wake_spis[i] == intid) { return true; }\n'
         '  }\n'
         '  return false;\n'
         '}'),
        # Start with the shallow 5 Hz PON/Hall poll. Only the registered
        # tick-suspend callback can confirm a working always-on wake path.
        # A CNTV deadline alone cannot wake a core whose local timer stops.
        ('  if (!armcpu_sleep_armed (keep) && wakeAt == ARMCPU_SLEEP_NEVER) {\n'
         '    st.unarmed = st.unarmed + 1;\n'
         '    st.last_reason = ArmcpuWakeNone;\n'
         '    st.phase = 5;\n'
         '    return;\n'
         '  }\n'
         '  const uint64_t tickTicks = board != nullptr && board->tick != nullptr && board->tick_s != 0 ? uint64_t (board->tick_s) * gCounterHz : 0;',
         '  const bool poll = board != nullptr && board->should_wake != nullptr;\n'
         '  const uint32_t forcedSpi = poll ? __atomic_load_n (&gSleepForceWakeSpi, __ATOMIC_ACQUIRE) : 0u;\n'
         '  if (armGicSleepSpi (forcedSpi, words)) {\n'
         '    keep[forcedSpi / 32u] |= 1U << (forcedSpi % 32u);\n'
         '    write64 (gDist, 0x6000 + 8 * forcedSpi, gBootAffinity);\n'
         '  }\n'
         '  const uint64_t tickTicks = poll ? (gCounterHz / 5u) : 0;\n'
         '  if (!armcpu_sleep_armed (keep) && wakeAt == ARMCPU_SLEEP_NEVER && tickTicks == 0) {\n'
         '    st.unarmed = st.unarmed + 1;\n'
         '    st.last_reason = ArmcpuWakeNone;\n'
         '    st.phase = 5;\n'
         '    return;\n'
         '  }'),
        ('  bool tickSuspended = false;\n'
         '  uint32_t deepState = 0;\n'
         '  if (gSleepPsciState != 0) {\n'
         '    int (*suspendTick) (void) = __atomic_load_n (&gSleepTickSuspend, __ATOMIC_ACQUIRE);\n'
         '    if (tickTicks != 0 && suspendTick != nullptr && suspendTick () == 0) {\n'
         '      tickSuspended = true;\n'
         '      tickAt = ARMCPU_SLEEP_NEVER;\n'
         '    }',
         '  bool tickSuspended = false;\n'
         '  bool entryWakeCheck = false;\n'
         '  uint32_t deepState = 0;\n'
         '  if (gSleepPsciState != 0 && tickTicks != 0) {\n'
         '    int (*suspendTick) (void) = __atomic_load_n (&gSleepTickSuspend, __ATOMIC_ACQUIRE);\n'
         '    if (gSleepDeep != nullptr && gSleepResetEntry != 0 && armGicSleepSpi (forcedSpi, words) &&\n'
         '        suspendTick != nullptr) {\n'
         '      const int tickRc = suspendTick ();\n'
         '      if (tickRc == 0) {\n'
         '        tickSuspended = true;\n'
         '        tickAt = ARMCPU_SLEEP_NEVER;\n'
         '      } else if (tickRc == 1) {\n'
         '        entryWakeCheck = true;\n'
         '      }\n'
         '    }'),
        ('        board->tick ();',
         '        if (board->should_wake (kVirtualTimerPpi)) { reason = ArmcpuWakeSource; }'),
        ('      if (event == ArmcpuTimerWake) {',
         '      if (reason == ArmcpuWakeSource) { break; }\n'
         '      if (event == ArmcpuTimerWake) {'),
        ('  struct armcpu_sleep_storm storm = {};\n'
         '  uint32_t intid = ARMCPU_SLEEP_SPURIOUS;\n'
         '  enum armcpu_wake_reason reason = ArmcpuWakeNone;\n'
         '  for (;;) {',
         '  struct armcpu_sleep_storm storm = {};\n'
         '  uint64_t firstEmpty = 0;\n'
         '  unsigned emptyInlines = 0;\n'
         '  uint32_t intid = ARMCPU_SLEEP_SPURIOUS;\n'
         '  enum armcpu_wake_reason reason = ArmcpuWakeNone;\n'
         '  if (entryWakeCheck && board != nullptr && board->should_wake != nullptr && board->should_wake (forcedSpi)) {\n'
         '    intid = forcedSpi;\n'
         '    reason = ArmcpuWakeSource;\n'
         '  }\n'
         '  while (reason == ArmcpuWakeNone) {'),
        # CPU_SUSPEND returns a signed PSCI status. Handle both zero-extended
        # and sign-extended negative status words before deciding to retry.
        ('      const int64_t rc = psciCall (gSleepHvc, ARMCPU_PSCI_FN_CPU_SUSPEND, deepState, gSleepResetEntry, 0);',
         '      const int32_t rc = static_cast<int32_t> (psciCall (gSleepHvc, ARMCPU_PSCI_FN_CPU_SUSPEND, deepState, gSleepResetEntry, 0));'),
        ('    if (intid >= 1020) { continue; }', SLEEP_INLINE_RECOVERY),
        ('    if (intid >= 32 && (keep[intid / 32] & bit) != 0) {',
         '    if (armGicSleepSpi (intid, words) && (keep[intid / 32] & bit) != 0) {'),
        # If the last wake SPI storms, only a running local timer can
        # replace it. A suspended tick must not strand this deep wait.
        ('      if (armcpu_sleep_armed (keep) || wakeAt != ARMCPU_SLEEP_NEVER) { continue; }',
         '      if (armcpu_sleep_armed (keep) || tickAt != ARMCPU_SLEEP_NEVER ||\n'
         '          (deepState == 0 && wakeAt != ARMCPU_SLEEP_NEVER)) { continue; }'),
        # GICv3 LPI dispatch. Origin: fakerUZI/tb710fu-macos
        # patches/armcpu/0001-dispatch-gicv3-lpis.patch (same board). A PCIe MSI
        # on SM8650 arrives as an LPI (INTID >= 8192); the pinned handler treats
        # every INTID >= 1020 as "special", so it completes the interrupt without
        # ever calling a device handler and WCN7850 never sees a DMA completion.
        (
            '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
            '#include <IOKit/IOCPU.h>\n',
            '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
            '#include "ArmGicLpi.h"\n'
            '#include <IOKit/IOCPU.h>\n',
        ),
        (
            'static bool spiDispatch (uint32_t intid)\n',
            'static ArmGicLpiDomain gLpiDomain;\n'
            'extern "C" bool armcpu_install_lpi_handler(ArmGicLpiHandler handler)\n'
            '{\n'
            '  return gLpiDomain.install(handler);\n'
            '}\n\n'
            'static bool spiDispatch (uint32_t intid)\n',
        ),
        (
            '    armcpu_irq_id=static_cast<uint32_t>(id & 0xffffff);\n'
            '    if ((id & 0xffffff) >= 1020) {\n',
            '    const uint32_t intid = static_cast<uint32_t>(id & 0xffffff);\n'
            '    const ArmGicIrqClass irqClass = armGicIrqClass(intid);\n'
            '    armcpu_irq_id=intid;\n'
            '    if (irqClass == ArmGicIrqClass::special) {\n',
        ),
        (
            '    } else {\n'
            '      const uint32_t intid = static_cast<uint32_t> (id & 0xffffff);\n'
            '      core.deviceInterrupts = core.deviceInterrupts + 1;\n'
            '      wokenBy (core, 2);\n'
            '      armcpu_irq_phase = 7;\n'
            '      if (spiDispatch (intid)) {\n'
            '      } else if (intid >= 32 && gDist != 0) {\n'
            '        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n'
            '        armcpu_spi_unhandled_id = intid;\n'
            '        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n'
            '      } else {\n'
            '        panic ("ArmCpu: unexpected architectural IRQ %llu", id);\n'
            '      }\n'
            '    }\n'
            '    armcpu_irq_phase=6;\n'
            '    __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");\n'
            '  }\n',
            '    } else {\n'
            '      core.deviceInterrupts = core.deviceInterrupts + 1;\n'
            '      wokenBy (core, 2);\n'
            '      armcpu_irq_phase = 7;\n'
            '      if (irqClass == ArmGicIrqClass::lpi) {\n'
            '        gLpiDomain.dispatch(intid);\n'
            '      } else if (irqClass == ArmGicIrqClass::legacy && !spiDispatch(intid)) {\n'
            '        if (intid < 32 || !gDist) {\n'
            '          panic ("ArmCpu: unexpected architectural IRQ %llu", id);\n'
            '        }\n'
            '        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n'
            '        armcpu_spi_unhandled_id = intid;\n'
            '        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n'
            '      }\n'
            '    }\n'
            '    armcpu_irq_phase=6;\n'
            '    __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");\n'
            '    // This board does not configure extended peripheral IRQs. Complete the\n'
            '    // acknowledge without touching legacy distributor registers or draining\n'
            '    // an unowned level source forever.\n'
            '    if (irqClass == ArmGicIrqClass::extendedOrReserved) {\n'
            '      armcpu_irq_phase = 0;\n'
            '      break;\n'
            '    }\n'
            '  }\n',
        ),
    )
    for before, after in patches:
        if text.count(before) != 1:
            raise SystemExit('ArmCpu.cpp patch anchor changed: ' + before.splitlines()[0])
        text = text.replace(before, after, 1)
    return text


def main():
    tree = Path.cwd().resolve()
    catalog = tree / 'components.toml'
    if not catalog.is_symlink():
        raise SystemExit('Expected resolved framework catalog link')
    framework = catalog.resolve().parent
    target = load_helper('tb710fu_armcpu_target', framework / 'scripts/kernel_target.py')

    driver = tree / 'refer/Tb710fuArmCpu'
    if not driver.exists():
        driver = framework / 'out/feeds/ArmCpu-55c46b3e'
    src = driver / 'ArmCpu.cpp'
    revision = subprocess.check_output(['git', '-C', str(driver), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != '13a27d44b1693cfe9073af6ab6264f8a307eccf7':
        raise SystemExit('Unexpected ArmCpu revision')
    if not src.is_file():
        raise SystemExit(f'Missing pinned ArmCpu source: {src}')

    recipe = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not recipe.is_file():
        raise SystemExit(f'Missing compile record: {recipe}')
    record = json.loads(recipe.read_text().strip().rstrip(','))

    out = tree / 'build/armcpu'
    out.mkdir(parents=True, exist_ok=True)
    gen_src = out / 'ArmCpu.cpp'
    gen_src.write_text(transform_armcpu(src.read_text()))

    # The generated ArmCpu.cpp is compiled from build/armcpu, so the overlay
    # header it includes is emitted beside it. The tree's package/ directory is
    # not refreshed by CI (only scripts/ is), so the header cannot be read from
    # there; emit it from this script instead.
    (out / 'ArmGicLpi.h').write_text(ARM_GIC_LPI_HEADER)

    obj = out / 'ArmCpu.o'
    archive = out / 'libArmCpu.a'
    old_sha = sha(archive) if archive.is_file() else None

    arguments = record['arguments']
    cmd = []
    i = 0
    while i < len(arguments):
        v = arguments[i]
        if v == record['file']:
            cmd.append(str(gen_src))
        elif v == '-o':
            cmd.extend(['-o', str(obj)])
            i += 1
        elif v == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1

    cmd.extend([
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-Wno-overriding-option', '-I', str(tree / '.cache/xnu-work/osfmk'), '-I', str(driver),
    ])
    cmd = [f'--target={target.TRIPLE}' if v.startswith('--target=') else v for v in cmd]
    (out / 'compile-command.json').write_text(json.dumps(cmd, indent=2) + '\n')

    res = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (out / 'compile.log').write_text(res.stdout)
    if res.returncode:
        raise SystemExit(res.stdout[-3500:])

    target.check_object(obj.read_bytes(), 'ArmCpu')
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(obj)], check=True)
    subprocess.run(['xcrun', 'ranlib', str(archive)], check=True)

    new_sha = sha(archive)
    if old_sha != new_sha:
        records = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
        for name in ('kernel.development.bcm2837', 'mach.development.bcm2837.unstripped.noctf'):
            p = records / name
            if p.is_file():
                p.unlink()
    print(f'ArmCpu (TB710FU standby + LPI): -Werror build and {target.TRIPLE} object audit passed')


if __name__ == '__main__':
    main()
