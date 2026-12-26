#!/bin/bash
# The six TB710FU controls are now part of OPDTouchControl.
set -euo pipefail
suite="$(cd "$(dirname "$0")/../tb710fu-touch-suite/OPDTouchControl" && pwd)"
if [[ $# != 0 ]]; then
    # Only the caller knows the lifetime of a supplied build directory.
    exec bash "$suite/install.sh" "$1/OPDTouchControl.app"
fi
out="$(mktemp -d "$HOME/Library/Caches/tb710fu-ui.XXXXXXXX")"
cleanup() {
    [[ "$out" == "$HOME"/Library/Caches/tb710fu-ui.???????? && ! -L "$out" ]] || exit 1
    rm -rf "$out"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
bash "$suite/build_and_install.sh" "$out"
bash "$suite/install.sh" "$out/OPDTouchControl.app"
