"""Check the TB710FU XNU page size against the DarwinBoot in the boot carrier.

Use the actual loader source from the firmware build record. The DarwinBoot
parser in the kernel build runs on the host and may be a different revision.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import sys


def unique(pattern, text, label):
    matches = re.findall(pattern, text, flags=re.MULTILINE)
    if len(matches) != 1:
        raise ValueError(f"expected exactly one {label}, found {len(matches)}")
    return matches[0]


def configured_shift(config):
    value = unique(r'^CONFIG_XNU_EXTRA_CFLAGS=(.*)$', config, 'CONFIG_XNU_EXTRA_CFLAGS')
    words = shlex.split(value)
    if len(words) != 1:
        raise ValueError('invalid CONFIG_XNU_EXTRA_CFLAGS')
    defines = [word for word in shlex.split(words[0]) if 'XNU_ARM64_16K_PAGES' in word]
    if not defines or defines == ['-DXNU_ARM64_16K_PAGES=0']:
        return 12
    if defines == ['-DXNU_ARM64_16K_PAGES=1']:
        return 14
    raise ValueError('ambiguous XNU_ARM64_16K_PAGES flags')


def code_signature_policy(config):
    # UniXNU appends the board defconfig to its defaults. The last assignment
    # wins. In particular, finding the first '=y' does not establish support.
    shift = configured_shift(config)
    key = 'CONFIG_XNU_NATIVE_CS_HASH_CACHE'
    values = re.findall(r'^' + key + r'=(.*)$', config, flags=re.MULTILINE)
    if not values or values[-1] not in ('y', 'n'):
        raise ValueError(f'missing or invalid {key} in resolved .config')
    enabled = values[-1] == 'y'
    if shift == 12 and not enabled:
        raise ValueError('4 KiB macOS requires CONFIG_XNU_NATIVE_CS_HASH_CACHE=y '
                         'to verify 16 KiB CodeDirectory blocks')
    return shift, enabled


def object_policy(command):
    # Clang -MJ emits a compilation database fragment with a trailing comma.
    record = json.loads(command.strip().removesuffix(','))
    if (not isinstance(record, dict) or not isinstance(record.get('file'), str) or
            Path(record['file']).name != 'ubc_subr.c' or record.get('output') != 'ubc_subr.o'):
        raise ValueError('expected the ubc_subr.c object command')
    args = record.get('arguments')
    if not isinstance(args, list) or not all(isinstance(arg, str) for arg in args):
        raise ValueError('missing Clang arguments')
    options = {'XNU_ARM64_16K_PAGES': [], 'XNU_NATIVE_CS_HASH_CACHE': []}
    it = iter(args)
    for arg in it:
        if arg in ('-D', '-U'):
            arg += next(it, '')
        if arg[:2] not in ('-D', '-U'):
            continue
        name, _, value = arg[2:].partition('=')
        if name in options:
            if arg.startswith('-U') or value not in ('0', '1') or options[name]:
                raise ValueError(f'ambiguous object flag for {name}')
            options[name].append(value)
    cache = options['XNU_NATIVE_CS_HASH_CACHE']
    if not cache:
        raise ValueError('ubc_subr.o has no XNU_NATIVE_CS_HASH_CACHE flag')
    return (14 if options['XNU_ARM64_16K_PAGES'] == ['1'] else 12, cache == ['1'])


def check_build(config, assym, ubc_command):
    shift, cache = code_signature_policy(config)
    if (shift, cache) != object_policy(ubc_command):
        raise ValueError('ubc_subr.o flags disagree with resolved XNU configuration')
    if not all(define(assym, key) == str(shift) for key in ('PGSHIFT', 'PGSHIFT_NUM')):
        raise ValueError('assym.s disagrees with XNU flags; rebuild in an empty output tree')
    return dict(arm_pgshift=shift, kernel_page_bytes=1 << shift,
                native_cs_hash_cache=cache)


def define(text, name):
    # Only the literal constants in the board's generated assym.s and the
    # supported DarwinBoot drivers are meaningful. Do not guess expressions.
    clean = re.sub(r'/\*.*?\*/', ' ', text, flags=re.DOTALL)
    clean = re.sub(r'//[^\n]*', '', clean)
    return unique(r'^[ \t]*#[ \t]*define[ \t]+' + re.escape(name) +
                  r'\b[ \t]*([^\n]*)$', clean, name).strip()


def check(config, assym, ubc_command, driver):
    report = check_build(config, assym, ubc_command)
    shift = report['arm_pgshift']
    block = define(driver, 'BLOCK_SIZE')
    sizes = {'SIZE_2MB': 2, 'SIZE_32MB': 32}
    if block not in sizes:
        raise ValueError(f'unsupported DarwinBoot BLOCK_SIZE {block!r}')
    required = {12: 2, 14: 32}[shift]
    if sizes[block] < required:
        raise ValueError(f'{1 << (shift - 10)} KiB XNU pages need {required} MiB alignment; '
                         f'this DarwinBoot provides {sizes[block]} MiB')
    return dict(report, darwinboot_block_bytes=sizes[block] << 20, minimum_block_bytes=required << 20)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', type=Path, required=True, help='resolved kernel build .config')
    parser.add_argument('--assym', type=Path, required=True, help='same build osfmk/.../assym.s')
    parser.add_argument('--ubc-command', type=Path, required=True, help='same build bsd/.../ubc_subr.o.json')
    parser.add_argument('--driver', type=Path, required=True, help='carrier DarwinBootPkg/Driver/DarwinBoot.c')
    args = parser.parse_args()
    data = {name: path.read_bytes() for name, path in vars(args).items()}
    result = check(**{name: value.decode('utf-8-sig').replace('\r\n', '\n')
                      for name, value in data.items()})
    result['input_sha256'] = {name: hashlib.sha256(value).hexdigest() for name, value in data.items()}
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError) as error:
        sys.exit(f'Boot layout check failed: {error}')
