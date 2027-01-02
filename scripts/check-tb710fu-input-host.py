#!/usr/bin/env python3
"""Host-side checks for the TB710FU input subsystem.

Compiles the portable C layer (transport, protocol, tracking, HID packing, key
policy) with the distribution compiler and runs the unit tests in
package/Tb710fuInput/host/Tb710fuInputHostTests.c. No IOKit, no XNU headers, no
cross compiler: the models drive the same callbacks the probe installs.

Optionally re-proves the generated IOHIDDevice vtable table against this board's
prelinked kernel (--kernel, defaulting to .local/prelink-kernel.macho when it
exists) and the reference firmware image (--firmware).

Exit status is 0 only when the compile is clean and every check passes.
"""
import argparse
import hashlib
import importlib.util
import json
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(__import__('os').environ.get('UNIXNU_DEVICE', ROOT)).resolve()
PACKAGE = DEVICE / 'package/Tb710fuInput'
TESTS = PACKAGE / 'host/Tb710fuInputHostTests.c'
PROBE = PACKAGE / 'Tb710fuInputProbe.cpp'
OUT = ROOT / 'build/tb710fu-input-host'

SOURCES = [PACKAGE / name for name in (
    'Tb710fuInputConfig.c',
    'Tb710fuGeni.c',
    'Tb710fuBacklightCore.c',
    'Tb710fuNvt.c',
    'Tb710fuNvtFirmware.c',
    'Tb710fuTracker.c',
    'Tb710fuHid.c',
    'Tb710fuSpmi.c',
    'Tb710fuKeys.c',
    'Tb710fuPogoTrackpad.c',
    'Tb710fuPogoLed.c',
)]
HEADERS = [PACKAGE / name for name in (
    'Tb710fuInputHardware.h', 'Tb710fuInputConfig.h', 'Tb710fuInputHidSlots.h',
    'Tb710fuMem.h', 'Tb710fuGeni.h', 'Tb710fuBacklightCore.h', 'Tb710fuNvt.h', 'Tb710fuNvtFirmware.h',
    'Tb710fuPogoTrackpad.h', 'Tb710fuPogoLed.h', 'Tb710fuKeyboard.h', 'Tb710fuVirtualKeyboard.h',
    'Tb710fuTouchRouting.h', 'Tb710fuTorch.h',
    'Opd2515KbdProto.h', 'Opd2515TouchProto.h', 'Opd2515TouchGesture.h',
    'Tb710fuTracker.h', 'Tb710fuHid.h', 'Tb710fuSpmi.h', 'Tb710fuKeys.h',
)]
KERNEL_IMAGE = DEVICE / '.local/prelink-kernel.macho'
FIRMWARE_IMAGE = DEVICE / '.local/input-sources/firmware/novatek/novatek_nt36532_fw.bin'

CFLAGS = ['-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
          '-Wno-unused-parameter', '-Wshadow', '-Wstrict-prototypes',
          '-Wmissing-prototypes', '-Wvla', '-fno-strict-aliasing']


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def compiler():
    for candidate in (['cc'], ['gcc'], ['clang']):
        if shutil.which(candidate[0]):
            return candidate
    raise SystemExit('no C compiler found (cc/gcc/clang)')


def parse_slot_array(text):
    """Read the uint16 diversity array out of the generated header."""
    marker = 'tb710fu_hid_slot_diversity[TB710FU_HID_VTABLE_SLOTS] = {'
    start = text.index(marker) + len(marker)
    end = text.index('};', start)
    values = []
    for token in text[start:end].replace('\n', ' ').split(','):
        token = token.strip()
        if not token:
            continue
        if not token.startswith('0x'):
            raise SystemExit(f'slot table has a non-numeric entry: {token}')
        values.append(int(token, 16))
    return values


def check_slots(kernel):
    build = helper('tb710fu_input_build', ROOT / 'scripts/build-tb710fu-input.py')
    rows = build.vtable_rows(kernel)
    build.verify_named_slots(rows)
    header = (PACKAGE / 'Tb710fuInputHidSlots.h').read_text()
    table = parse_slot_array(header)
    if len(table) != len(rows):
        raise SystemExit(f'header has {len(table)} slots, the kernel image has {len(rows)}')
    for index, (want, row) in enumerate(zip(table, rows)):
        if want != row['diversity']:
            raise SystemExit(f'slot {index}: header 0x{want:04x}, kernel 0x{row["diversity"]:04x}')
    for name in ('TB710FU_HID_VTABLE_SLOTS', 'TB710FU_HID_SLOT_NEW_REPORT_DESC',
                 'TB710FU_HID_SLOT_HANDLE_REPORT', 'TB710FU_HID_INSTANCE_BYTES'):
        if name not in header:
            raise SystemExit(f'header is missing {name}')
    if '0xD0u' not in header:
        raise SystemExit('header does not pin the IOHIDDevice instance size')
    return {'image': str(kernel), 'image_sha256': sha(kernel), 'slots': len(rows),
            'named': [{'slot': slot, 'diversity': f'0x{rows[slot]["diversity"]:04x}'}
                      for _, slot, _ in build.NAMED_SLOTS]}


FIRMWARE_PROBE = '''\
#include "Tb710fuNvtFirmware.h"
#include <stdio.h>

static unsigned char image[262144];

int main(int argc, char **argv)
{
    FILE *file;
    size_t bytes;
    struct tb710fu_nvt_firmware firmware;
    int result;

    if (argc < 2) return 2;
    file = fopen(argv[1], "rb");
    if (!file) return 2;
    bytes = fread(image, 1u, sizeof(image), file);
    fclose(file);
    result = tb710fu_nvt_firmware_parse(image, bytes, &firmware);
    printf("parse=%d bytes=%u ilm=0x%06x+%u@0x%06x dlm=0x%06x+%u@0x%06x dlm-crc=%s\\n",
           result, firmware.image_bytes, firmware.ilm_address, firmware.ilm_bytes,
           firmware.ilm_sram, firmware.dlm_address, firmware.dlm_bytes, firmware.dlm_sram,
           firmware.dlm_crc_valid ? "ok" : "MISMATCH");
    return result == 0 && firmware.dlm_crc_valid ? 0 : 1;
}
'''


def check_firmware(cc, image):
    """Run the real parser from Tb710fuNvtFirmware.c against the real blob."""
    probe = OUT / 'firmware-probe.c'
    probe.write_text(FIRMWARE_PROBE)
    binary = OUT / 'firmware-probe'
    command = [*cc, *CFLAGS, '-I', str(PACKAGE), str(probe),
               str(PACKAGE / 'Tb710fuNvtFirmware.c'), '-o', str(binary)]
    built = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if built.returncode:
        raise SystemExit(built.stdout[-4000:])
    run = subprocess.run([str(binary), str(image)], text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if run.returncode:
        raise SystemExit(f'{image}: parser rejected the reference blob:\n{run.stdout}')
    return {'image': str(image), 'bytes': image.stat().st_size, 'sha256': sha(image),
            'parser': run.stdout.strip()}


def check_probe_contract():
    """Keep the IOKit report cache and runtime metaclass paths fail-closed."""
    text = PROBE.read_text()
    routing = (PACKAGE / 'Tb710fuTouchRouting.h').read_text()
    kinds = re.findall(r'^\s+kHid\w+\s*=\s*(\d+),', text, re.M)
    worker = text.split('bool virtualSubmit(', 1)[-1].split('thread_terminate(current_thread());', 1)[0]
    checks = {
        'metaclass_registration_status': ('if (status != kOSReturnSuccess)' in text and
                                           'if (!modHandle)' in text),
        'touch_first_report': 'if (gTouchReportSent && memcmp(report, gLastTouch, length) == 0)' in text,
        'keys_first_report': 'if (gKeysReportSent && memcmp(report, gLastKeys, sizeof(gLastKeys)) == 0)' in text,
        'fallback_all_input_options': all(
            f'PE_parse_boot_argn("{name}"' in text for name in (
                'tb710fu-touch-fuse', 'tb710fu-touch-irq',
                'tb710fu-input-verbose', 'tb710fu-input-frames')),
        # Pogo touchpad uses the native MTCompactV7 Apple embedded personality;
        # the legacy relative-mouse Pogo simulation is not driven by the Pogo RX
        # loop (upstream's OPD touch/gesture framework remains available for the
        # display touch path).
        'pogo_native_trackpad_only': (
            'tb710fu_pogo_tp_feed(' in text and
            'pogo_trackpad_submit(' in text and
            'create_hid_device("Apple Internal Keyboard / Trackpad"' in text and
            'TB710FU_POGO_EVT_TOUCH' in text and
            'OSUnserializeXML(' in text and
            'pogo_mouse_submit(' not in text[text.index('if (pogo_init(&gPogoState))'):] and
            'pogo_gesture_action(' not in text[text.index('if (pogo_init(&gPogoState))'):]),
        # These paths coexist with the physical native trackpad. Compiling
        # the portable C packers alone did not catch the incomplete merge.
        'opd_screen_dispatch': (
            'OPD2515_VENDOR_CTRL_WITH_KBD_DESC' in text and
            'opd2515_kbd::decodeKbdInjectReport(' in text and
            'gBuf->routing.route(' in text and
            'gBuf->requested.request(pkt)' in text and
            'gTouchHistory.publish(' in text and
            'opd2515_kbd::splitTrackpadTouchesForDirectRects(' in routing and
            'opd2515_touch::processGestureFrame(' in routing and
            'touch_dispatch_frame(points, clampedCount)' in text and
            'kernel_thread_start(kbd_inject_thread_entry,' in text),
        'independent_screen_keyboard': (
            len(kinds) == len(set(kinds)) and 'kHidKeyboard = 3,' in text and
            'kHidPogoTrackpad = 10,' in text and 'kHidVirtualKeyboard = 11,' in text and
            'gBuf->virtualKeyboardVtable, kHidVirtualKeyboard' in text and
            'descriptor = tb710fu_vk::descriptor;' in text and
            'submit_report(gVirtualKeyboardDevice, gBuf->virtualKeyboardVtable' in worker and
            'gVirtualKeyboardReport, report, length)' in worker and
            'keyboard_submit(' not in worker and 'gKeyboardDevice' not in worker and
            'kbd_enqueue_event(KbdAction::ConsumerTap, 0u, dec.consumerUsage)' in text and
            'tb710fu_vk::consumerReport(item.usage, down);' in worker and
            'kbdWatchdogCheckTimeout(' in worker and 'kbd_set_sleeping(true);' in text),
        'native_only_touch_publish': (
            'create_hid_device("TB710FU Touchscreen", 0x0Du, 0x04u, 0x17EFu, 0x0001u,' in text and
            'kHidTouch' in text and
            'gTouchReportFailures' in text and
            'touch_hid=' in text),
        'scroll_lease_removed': (
            'tb710fu_pogo_scroll_snapshot' not in text and
            'tb710fu_pogo_scroll_user_claim' not in text and
            'pogo_scroll_sysctl' not in text and
            'pogo_scroll_claim_sysctl' not in text and
            'tb710fu_pogo_lease' not in text),
        # Caps Lock feedback needs all three links: the LED output report in
        # the keyboard descriptor, the setReport hook that receives it, and the
        # Pogo firmware command that drives the physical indicator.
        'pogo_caps_led_feedback': (
            'kind == kHidKeyboard' in text and
            'TB710FU_HID_KEYBOARD_LED_CAPS' in text and
            'pogo_led_note_host(led)' in text and
            '0x27u' in text and
            'ledCmd[4] = wantLed' in text and
            'pogo_send_cmd(&gPogoState, ledCmd, sizeof(ledCmd))' in text and
            'pogo_led_note_send(wantLed, sent)' in text and
            'tb710fu_pogo_led_note_send(&gPogoLed, sent_caps, ok)' in text),
        # Physical Caps key-down mirrors the indicator and opens a 1s window
        # that suppresses macOS's immediate Caps=0 input-source echo. Host
        # LED Output outside that window remains authoritative, and the old
        # unsynchronised gPogoLedState / XOR state is never brought back.
        'pogo_caps_led_edge_and_host_guard': (
            'Tb710fuPogoLed.h' in text and
            'tb710fu_pogo_led_note_host_caps' in text and
            'pogo_led_note_local_toggle()' in text and
            'capsDown && !capsWasDown' in text and
            'tb710fu_pogo_led_note_host_caps_suppressed' in text and
            'gPogoLedLocalToggleNs' in text and
            'TB710FU_POGO_LED_LOCAL_WINDOW_NS 1000000000ull' in text and
            'gPogoLedState' not in text and
            '__atomic_fetch_xor' not in text),
        # Detach/attach preserves the host value; attach, uplink sync, enable
        # retry and wake each invalidate the old link epoch for a forced resend.
        'pogo_caps_led_relink': (
            'tb710fu_pogo_led_init(&gPogoLed)' in text and
            'pogo_led_note_link_lost();' in text and
            'pogo_led_note_link_refresh();' in text and
            'gPogoLedResyncPending' in text and
            'if (pogoLedWants)' not in text and
            'pogo_led_wants_send(&wantLed)' in text and
            'now + 250000000ull' in text),
        # Native path: absolute Pogo frames must reach the MTCompactV7
        # generator and the virtual built-in trackpad unconditionally.
        'pogo_native_trackpad': (
            'tb710fu_pogo_tp_feed(' in text and
            'pogo_trackpad_submit(&reports[r])' in text and
            'tb710fu_pogo_tp_cancel(&pogoTrackpad, at_ns, reports)' in text and
            'tb710fu_pogo_tp_init(&pogoTrackpad);' in text and
            text.count('auto resetSession =') == 1 and
            'tb710fu_pogo_key_release_all(&gPogoState.keys)' in text and
            'flushTrackpad(now_ns());' in text and
            'gPogoState.kbModifiers' not in text),
        'pogo_scroll_official_rate': (
            'pogo_personality_set_number(personality, "HIDScrollResolution", 26214400u);' in text and
            'pogo_personality_set_number(mp, "HIDScrollResolution", 26214400u);' in text and
            'mp, "HIDScrollAccelCurves", 196608u, 113512u, 94519u, 86250u);' in text and
            '3x scroll curve boost' in text and
            '2097152u' not in text),
        'pogo_native_identity': (
            'kHidPogoTrackpad' in text and
            'create_hid_device("Apple Internal Keyboard / Trackpad", 0x01u, 0x02u, 0x0u, 0x0u,' in text and
            'device->setProperty("Product", "Apple Internal Keyboard / Trackpad");' in text and
            'device->setProperty("Manufacturer", "Apple Inc.");' in text and
            'device->setProperty("Transport", "FIFO");' in text and
            'device->setProperty("ModelNumber", "Mac14,6");' in text and
            'device->setProperty("TrackpadEmbedded", kOSBooleanTrue);' in text and
            'device->setProperty("MTEventSource", kOSBooleanTrue);' in text and
            'kind != kHidAls && kind != kHidPogoTrackpad' in text and
            'device->setProperty("VersionNumber", 0x0804, 32);' in text and
            'kHidSlotNewTransportString' in text and
            'hid_new_transport_string' in text and
            'kHidSlotNewSerialNumberString' in text and
            'hid_new_location_id_number' in text and
            'gPogoTrackpadDevice' in text),
        'pogo_native_feature_reports': (
            'tb710fu_pogo_tp_get_report(report_id,' in text and
            'tb710fu_pogo_tp_make_reply(request' in text and
            'gPogoTrackpadGetReply' in text and
            'gPogoTrackpadGetReplyValid' in text),
        'pogo_native_kext_load': (
            'OSKext::loadKextWithIdentifier(' in text and
            '"com.apple.driver.AppleMultitouchDriver"' in text and
            '"com.apple.driver.AppleTopCaseHIDEventDriver"' in text and
            'load_native_trackpad_kext();' in text and
            'Tb710fuNativeKextLoad' in text and
            'gIOCatalogue->addDrivers(array, true)' in text and
            '"AppleMultitouchTrackpadHIDEventDriver"' in text and
            '"IOProbeScore"' in text and
            'Tb710fuTrackpadPersonality' in text),
        # The old in-kernel wheel momentum must not duplicate the native stack
        # or the userland daemon.
    }
    failed = [name for name, passed in checks.items() if not passed]
    if failed:
        raise SystemExit('IOKit probe contract failed: ' + ', '.join(failed))
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, default=KERNEL_IMAGE,
                        help='prelinked kernel to re-prove the IOHIDDevice slot table against')
    parser.add_argument('--firmware', type=Path, default=FIRMWARE_IMAGE,
                        help='reference NT36532 firmware image to fingerprint')
    parser.add_argument('--keep', action='store_true', help='keep the built test binary')
    args = parser.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    binary = OUT / 'tb710fu-input-host-tests'
    command = [*compiler(), *CFLAGS, '-I', str(PACKAGE), str(TESTS), *map(str, SOURCES),
               '-o', str(binary)]
    print('compile:', ' '.join(shlex.quote(part) for part in command))
    compiled = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (OUT / 'compile.log').write_text(compiled.stdout)
    if compiled.returncode:
        raise SystemExit(compiled.stdout[-6000:])

    tested = subprocess.run([str(binary)], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (OUT / 'tests.log').write_text(tested.stdout)
    print(tested.stdout, end='')
    if tested.returncode:
        raise SystemExit(f'host tests failed ({tested.returncode})')

    report = {
        'compiler': compiled.args[0],
        'compiler_version': subprocess.check_output([compiled.args[0], '--version'], text=True).splitlines()[0],
        'command': command,
        'sources': {str(path.relative_to(DEVICE)): sha(path)
                    for path in SOURCES + [TESTS, PROBE] + HEADERS},
        'result': 'PASS',
        'checks': tested.stdout.strip(),
        'probe_contract': check_probe_contract(),
    }
    if args.kernel.is_file():
        report['hid_slots'] = check_slots(args.kernel)
        print(f'hid slot table re-proved against {args.kernel}')
    else:
        print(f'kernel image {args.kernel} absent: slot table not re-proved')
    if args.firmware.is_file():
        report['firmware'] = check_firmware(compiler(), args.firmware)
        print(f'firmware {report["firmware"]["parser"]}')
    else:
        print(f'firmware image {args.firmware} absent: parser checked on synthetic headers only')
    (OUT / 'host-report.json').write_text(json.dumps(report, indent=2) + '\n')
    if not args.keep:
        binary.unlink(missing_ok=True)
    print('PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
