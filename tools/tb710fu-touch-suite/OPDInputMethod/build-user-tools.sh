#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Apple Silicon build host only. No installation or TIS calls here.
set -euo pipefail
[[ $# == 1 && -n "$1" && "$1" != -* ]] || { echo "Usage: bash $0 OUT/OPDInputMethod" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
out=$(cd "$1" && pwd)
[[ -d "$out/OPDInputMethod.app" && "$out" != "$here" ]] || {
    echo "Run build-only.sh OUT --with-rime first" >&2; exit 1;
}
unset SDKROOT
if [[ -d /Applications/Xcode.app/Contents/Developer ]]; then
    export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
fi
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -fobjc-arc -O2 \
    -Wall -Wextra -framework Foundation -framework Carbon "$here/ime-user.m" -o "$out/tb710fu-ime"
codesign --force --sign "${OPD_CODESIGN_ID:--}" "$out/tb710fu-ime"
codesign --verify --strict "$out/tb710fu-ime"
cp "$here/ime-user-common.sh" "$here/install-user.sh" "$here/uninstall-user.sh" "$out/"
echo "Built user tools beside $out/OPDInputMethod.app"
