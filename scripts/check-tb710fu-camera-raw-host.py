#!/usr/bin/env python3
"""Compare both camera paths with the pinned dev conversion before DMA/AE publication."""
import argparse
import os
from pathlib import Path
import platform
import subprocess
import tempfile

from tb710fu_camera_reference import camera_reference

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--bench', action='store_true', help='Also measure 11 alternating batches of 8 frames')
args = parser.parse_args()

reference = camera_reference(root)

with tempfile.TemporaryDirectory(prefix='tb710fu-raw-') as temp:
    scratch = Path(temp)
    (scratch / 'baseline.inc').write_text(reference, encoding='utf-8')
    binary = scratch / 'raw-test'
    flags = [os.getenv('CXX', 'clang++'), '-O2', '-std=c++17', '-Wall', '-Wextra', '-Werror',
             '-I', str(root / 'package/Tb710fuCamera'), '-I', temp,
             str(root / 'tests/tb710fu_camera_raw.cpp'), '-o', str(binary)]
    subprocess.run(flags + ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'], check=True)
    subprocess.run([binary], check=True)
    if args.bench:
        if platform.machine() in ('arm64', 'aarch64'):
            flags.append('-mgeneral-regs-only')
        subprocess.run(flags + ['-DTB_CAM_BENCH'], check=True)
        subprocess.run([binary], check=True)
