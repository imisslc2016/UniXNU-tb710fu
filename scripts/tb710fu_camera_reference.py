# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the one pinned, unmodified RAW10 reference for both host and board."""
import subprocess

BASE = '1c96a1597146200de30bc6d6c9feb02e5b18872f'


def camera_reference(root):
    src = subprocess.check_output(
        ['git', 'show', f'{BASE}:package/Tb710fuCamera/Tb710fuCamera.cpp'], cwd=root, text=True)
    start = src.index('static const uint8_t kGammaLut[256]')
    end = src.index('    if (statN > 32u)', start)
    return src[start:end] + '    expected = {uint32_t(sumR), uint32_t(sumG), uint32_t(sumB), statN, yMin, yMax};\n}\n'
