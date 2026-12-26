#!/usr/bin/env python3
"""Host checks for plane bounds, vblank timing and generated scanout use."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / 'scripts/tests/gop_display_layout_test.c'
HEADER = ROOT / 'package/GopDisplayLayout.h'
UPSTREAM = ROOT / '.work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
GENERATOR = ROOT / 'scripts/build-tb710fu-gop-display.py'


def load_generator():
    spec = importlib.util.spec_from_file_location('tb710fu_gop_display_build', GENERATOR)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_generated_display():
    if not UPSTREAM.is_file():
        raise SystemExit(f'pinned display source is unavailable: {UPSTREAM}')
    transformed = load_generator().transform_display(UPSTREAM)
    required = (
        '#include "GopDisplayLayout.h"',
        '#include "GopDisplayTiming.h"',
        '#include "NativeLatchSchedule.h"',
        'native_latch::planArm(cfg,edge,latchStart,fresh)',
        'if(plan.coarseWake)latchTimer->wakeAtTime(plan.deadline)',
        'tb710fu_vsync_tick(now,edge,vsyncInterval,lastVsync,&vsyncNext)',
        'native_legacy_vsync_notify(this,stamp,continuous-(now-stamp),effInterval)',
        'tbApplyVigScaling(fw,fh,sx,sy,sw,sh)',
        'tbRestoreVigScaling()',
        'native_legacy_copy_scaled_scanout(',
        'native_adreno_display_fence_wait()',
        'getDigitalModeBlock(task_t,uint32_t block',
        'tbCommitPendingSwap(request)',
        'setProperty("PreferredTimingElements",preferredTimings)',
        'if(latchRequest && latchTimer && mdp && tbDirectLatchReady())',
        'if(mdp[tbDirectCtlFlush[c]/4u]&tbDirectFlushMask)return false;',
        'if(pending){latchTimer->setTimeoutUS(late?8000:150);return;}',
        '(void)retireSwap(request,true,latchNow);',
        'mdp[0x350acu/4u]==tbFlipFrame[0] || mdp[0x360acu/4u]==tbFlipFrame[1]',
        'tbEnsureDirectCoherent(slot,planeOffset,planeBytes);',
        'native_legacy_pages_uncached(directPages,count)',
        'bool finfoSupportIOSharedQueue() override {return false;}',
        '"Presentation_time","Presentation_delta","Requested_presentation"',
        'native_legacy_relbufinfo_notify_dispatch(this,swapID,absTs,absTs)',
        'tb710fu_period_observe(&periodEst,latchNow,lastConfirmedLatchAbs,vsyncInterval)',
        'qFirst=slot->physical,qMid=slot->midPhysical,qLast=slot->lastPhysical',
        'tb710fu_dpu_ubwc_get_slot_any(unsigned(sIdx)',
        'qFirst=cFirst;qMid=cMid;qLast=cLast;',
        'native_adreno_surface_fence(qFirst,qMid,qLast,&sfi)',
        'native_adreno_arm_display_watch(e1SurfTarget[0],e1SurfTarget[1],fenceTarget,useSurf)',
        'tb710fu_gop_desktop_inset(width,height,srect,drectN,optN)',
        'tb710fu_gop_desktop_inset(width,height,srect,drect,optW)',
        'tb710fu_panel_fit_inset(drectN[0],drectN[1])',
        'tb710fu_panel_fit_inset(drect[0],drect[1])',
        'if(gopDirectPipeline)tryStageNext();',
        'if(stagedReady)flipStagedNow();',
        't[6]=(uint8_t)((preferred?0x80u:0u)|aspect);',
        'writeType7(x+24,120u,!boot144);',
        'writeType7(x+47,144u,boot144);',
        'native_legacy_surface_base_offset(surface)',
        'sourceAddress+sourceOffset',
        'sourceBytes,sourceStride,width,height',
        'flip(planeIova,uint32_t(sourceStride),srect[0],srect[1],srect[2],srect[3],slot)',
        'sourceOffset+uint64_t(y)*shownStride',
    )
    missing = [marker for marker in required if marker not in transformed]
    if transformed.count('tbArmFirstLatch();') != 2:
        raise SystemExit('direct and staged flips must share the first latch deadline')
    if missing:
        raise SystemExit('generated scanout omits: ' + ', '.join(missing))
    ordered_hooks = (
        'const void *sourcePixels=(const void *)(sourceAddress+sourceOffset);',
        'flush_dcache64((addr64_t)sourcePixels,(unsigned)sourceBytes,false);',
        'const uint64_t sampleFrame=native_legacy_gop_sample_begin(',
        'const bool captureFrame=native_legacy_gop_frame_begin(',
        'if(!native_legacy_copy_scanout(',
        'if(captureFrame)native_legacy_gop_frame_abort();',
        '__asm__ volatile("dsb sy"',
        'if(sampleFrame)native_legacy_gop_sample_end(',
        'if(captureFrame)native_legacy_gop_frame_end(',
        'finishTransfer(request,false,mach_absolute_time());',
    )
    index = 0
    for hook in ordered_hooks:
        index = transformed.find(hook, index)
        if index == -1:
            break
        index += len(hook)
    if index == -1:
        raise SystemExit('pixel observation must surround the CPU copy and finish before the swap retires')

    # Full-frame composition and the absence of an inline rotator must
    # be visible when the panel is announced, not after its first swap.
    start_hardware = transformed.index('bool startHardware() override')
    hotplug = transformed.index('native_legacy_hotplug_notify(this,1);', start_hardware)
    for prop in ('publishOneLayer();', '"IOMFBSupportsRotation",kOSBooleanFalse',
                 '"SupportsRotation",kOSBooleanFalse', '"IOMFBDisableFlip",kOSBooleanTrue'):
        if prop not in transformed[start_hardware:hotplug]:
            raise SystemExit(f'late or missing panel property: {prop}')
    if 'layers->setObject("FullFrameRequired",count)' not in transformed:
        raise SystemExit('compositor may submit a partial layer')
    # The staged path must release the buffer matching the confirmed
    # latch before moving the pending frame into the active pipe.
    start = transformed.index('shownSlot=pendingSlot;pendingSlot=-1;')
    end = transformed.index('if(stagedReady)flipStagedNow();', start)
    if 'retireSwap(request,true,latchNow)' not in transformed[start:end]:
        raise SystemExit('staged flip precedes the retirement of the latched surface')
    direct_order = (
        'const bool directScanout=',
        '!directScanout && !cpuLayout && !native_legacy_prepare_scanout()',
        'if(directScanout) {',
        'const int slot=directSlot(surface,memory);',
        'if(!gpuWrote(request,slot>=0?&directSlots[slot]:nullptr)) {transferred=true;return;}',
        'flip(planeIova,uint32_t(sourceStride),srect[0],srect[1],srect[2],srect[3],slot)',
    )
    index = 0
    for marker in direct_order:
        position = transformed.find(marker, index)
        if position < 0:
            raise SystemExit('direct scanout must check the fence before flipping')
        index = position + len(marker)
    direct_start = transformed.find('if(directScanout) {')
    flip_pos = transformed.find('flip(planeIova,uint32_t(sourceStride),srect[0],srect[1],srect[2],srect[3],slot)', direct_start)
    if 'native_legacy_prepare_scanout()' in transformed[direct_start:flip_pos]:
        raise SystemExit('direct scanout must not busy-spin in native_legacy_prepare_scanout before flip')
    transform = transformed[transformed.index('void publishTransformed('):
                            transformed.index('void directToBoot()')]
    present = transformed[direct_start:transformed.index('const uint64_t sampleFrame=', direct_start)]
    if ('native_legacy_blank_power(true)' in transform or 'tb710fu_gop_blank_now()' in transform or
            transform.index('dsb sy') > transform.index('flip(tbDirectBootIova,') or
            'if(!cpuLayout) { directToBoot();' not in present):
        raise SystemExit('transform hands off an empty or unfinished frame')
    if present.count('flush_dcache64((addr64_t)sourcePixels') != 1:
        raise SystemExit('CPU transform must synchronize its source exactly once')
    for index, op in enumerate(('rotated', 'dstrect', 'scaled')):
        pos = present.index('if(!native_legacy_copy_' + op + '_scanout(')
        commit = present.index('publishTransformed(request,' + str(index) + 'u,', pos)
        if commit >= present.index('finishTransfer(', pos):
            raise SystemExit('completed transform missing before buffer retirement: ' + op)
    return len(required) + 13


def main():
    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not compiler:
        raise SystemExit('no C compiler found (cc/gcc/clang)')
    with tempfile.TemporaryDirectory(prefix='tb710fu-gop-layout-') as temporary:
        binary = Path(temporary) / 'gop-layout-test'
        built = subprocess.run(
            [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
             '-I', str(HEADER.parent), str(TEST), '-o', str(binary)],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if built.returncode:
            raise SystemExit(built.stdout)
        tested = subprocess.run([str(binary)], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        print(tested.stdout, end='')
        if tested.returncode:
            raise SystemExit(f'plane layout checks failed ({tested.returncode})')
    generated = check_generated_display()
    print(f'PASS generated display checks={generated}')


if __name__ == '__main__':
    main()
