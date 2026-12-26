# SPDX-License-Identifier: BSD-2-Clause-Patent
# Sourced by the two user-level entry points. No direct preferences writes.
set -euo pipefail
umask 077

fail() { printf '%s\n' "$*" >&2; exit 1; }
[[ $(uname -s) == Darwin ]] || fail "Requires macOS"
uid=$(id -u)
[[ $uid -ge 500 && $(stat -f %u /dev/console) == "$uid" ]] || fail "Use Terminal in the logged-in desktop account, without sudo"
[[ "$HOME" == /* && "$HOME" != / && $(stat -f %u "$HOME") == "$uid" ]] || fail "Unexpected home directory"

here=$(cd "$(dirname "$0")" && pwd)
tool="$here/tb710fu-ime"
[[ -x "$tool" && ! -L "$tool" ]] || fail "Missing helper. Run build-user-tools.sh on the build host"
codesign --verify --strict "$tool"
methods="$HOME/Library/Input Methods"
support="$HOME/Library/Application Support"
receipt="$support/TB710FU-OPDInputMethod"
app="$methods/OPDInputMethod.app"
stage="$receipt/staged.app"
bid=org.unixnu.inputmethod.OPDRime
for dir in "$HOME/Library" "$methods" "$support" "$receipt"; do
    [[ ! -L "$dir" ]] || fail "Refusing a symbolic link at $dir"
    if [[ -e "$dir" ]]; then
        [[ -d "$dir" && $(stat -f %u "$dir") == "$uid" ]] || fail "Unexpected directory owner at $dir"
    fi
done

check_duplicates() {
    local other otherid
    for other in "$methods"/*.app "/Library/Input Methods"/*.app; do
        [[ "$other" != "$app" && ( -e "$other" || -L "$other" ) ]] || continue
        [[ "$(basename "$other")" != OPDInputMethod.app ]] || fail "Existing app at $other"
        otherid=$(plutil -extract CFBundleIdentifier raw "$other/Contents/Info.plist" 2>/dev/null || true)
        [[ "$otherid" != "$bid" ]] || fail "Existing OPDRime at $other"
    done
}

identity() {
    local bundle="$1" hash plist="$1/Contents/Info.plist"
    [[ -d "$bundle" && ! -L "$bundle" && -x "$bundle/Contents/MacOS/OPDInputMethod" &&
       -s "$bundle/Contents/SharedSupport/rime_ice.schema.yaml" ]] || fail "Incomplete app at $bundle"
    [[ $(plutil -extract CFBundleIdentifier raw "$plist") == "$bid" &&
       $(plutil -extract CFBundleExecutable raw "$plist") == OPDInputMethod ]] || fail "Unexpected app at $bundle"
    codesign --verify --deep --strict "$bundle" || fail "Signature verification failed at $bundle"
    hash=$(codesign -d --verbose=4 "$bundle" 2>&1 | awk -F= '/^CDHash=/{print $2}') || fail "No CDHash"
    [[ "$hash" =~ ^[a-fA-F0-9]+$ && ${#hash} -ge 40 ]] || fail "No CDHash"
    printf '%s %s\n' "$(stat -f '%d:%i:%u' "$bundle")" "$hash"
}

check_owned() {
    [[ -f "$receipt/identity" && ! -L "$receipt/identity" ]] || fail "No user installation receipt"
    local current
    current=$(identity "$app") || fail "Cannot verify installed app"
    [[ "$current" == "$(cat "$receipt/identity")" ]] || fail "App has changed. Existing installation left intact"
    check_duplicates
}
