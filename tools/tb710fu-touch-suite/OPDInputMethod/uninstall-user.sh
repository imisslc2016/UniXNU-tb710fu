#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
source "$(dirname "$0")/ime-user-common.sh"
[[ $# -le 1 ]] || fail "Usage: bash $0 [--check|--remove]"
case "${1:---check}" in
    --check|--remove) ;;
    *) fail "Usage: bash $0 [--check|--remove]" ;;
esac
check_owned
"$tool" check-remove || fail "Cannot remove an active or ambiguous source"
if [[ "${1:---check}" == --check ]]; then
    echo "Ready to move $app to Trash"
    exit 0
fi
"$tool" disable || fail "Could not disable OPD Pinyin. Check Keyboard > Input Sources, then retry"
check_owned
"$tool" trash || fail "Could not move app to Trash. Receipt retained"
rm "$receipt/identity"
rmdir "$receipt"
echo "Moved OPDInputMethod.app to Trash. Preserved ~/Library/RimeOPD. Sign out and back in if a stale input source remains."
