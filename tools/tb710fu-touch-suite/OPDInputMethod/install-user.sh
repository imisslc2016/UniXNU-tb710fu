#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
source "$(dirname "$0")/ime-user-common.sh"
[[ $# -le 1 ]] || fail "Usage: bash $0 [--check|--install|--enable|--status]"
case "${1:---check}" in
    --status) exec "$tool" status ;;
    --check|--install)
        [[ ! -e "$app" && ! -L "$app" ]] || fail "Existing app at $app"
        [[ ! -e "$receipt" ]] || fail "An installation receipt already exists"
        check_duplicates
        "$tool" preflight || fail "OPDRime already registered or TIS unavailable"
        source_app="$here/OPDInputMethod.app"
        identity "$source_app" >/dev/null
        if [[ "${1:---check}" == --check ]]; then
            echo "Ready to install $app"
            exit 0
        fi
        mkdir -p "$methods" "$support"
        mkdir "$receipt"
        # This directory was just created exclusively. After publication the
        # receipt remains, even if TIS needs a new login session to see the IME.
        cleanup_stage() {
            if [[ -e "$stage" || ! -f "$receipt/identity" ]]; then
                rm -rf "$stage"
                rm -f "$receipt/identity"
                rmdir "$receipt"
            fi
        }
        trap cleanup_stage EXIT
        ditto "$source_app" "$stage"
        identity "$stage" >"$receipt/identity"
        "$tool" publish
        trap - EXIT
        ;;
    --enable) ;;
    *) fail "Usage: bash $0 [--check|--install|--enable|--status]" ;;
esac
check_owned
"$tool" enable || fail "App installed, Pinyin not yet selectable. Check Keyboard > Input Sources, sign out and back in, then retry --enable or run uninstall-user.sh --remove"
"$tool" status
