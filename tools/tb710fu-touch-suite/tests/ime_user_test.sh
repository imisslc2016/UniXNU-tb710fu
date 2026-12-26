#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Test the shipping scripts under an isolated fake HOME. Never run the macOS
# TIS binary, even if one was built in the source directory.
set -euo pipefail
src=$(cd "$(dirname "$0")/../OPDInputMethod" && pwd)
for script in "$src"/*user*.sh; do bash -n "$script"; done
tmp=$(mktemp -d "$PWD/.tb710fu-ime.XXXXXXXX")
trap '[[ "$tmp" == "$PWD"/.tb710fu-ime.* ]] && rm -rf "$tmp"' EXIT
export HOME="$tmp/Fake Home"
bin="$tmp/fakes"
kit="$tmp/User Tools"
methods="$HOME/Library/Input Methods"
target="$methods/OPDInputMethod.app"
receipt="$HOME/Library/Application Support/TB710FU-OPDInputMethod"
mkdir -p "$bin" "$kit" "$HOME/Library/RimeOPD"
echo preserve > "$HOME/Library/RimeOPD/default.custom.yaml"
cp "$src"/{install-user,uninstall-user,ime-user-common}.sh "$kit/"
cat >"$bin/stub" <<'STUB'
#!/bin/bash
set -eu
case "$(basename "$0")" in
    uname) echo Darwin ;;
    id) [[ ! -e "$HOME/bad-user" ]] && echo 501 || echo 0 ;;
    stat)
        if [[ "$2" == %u ]]; then echo 501
        else cat "$3/identity"; fi ;;
    plutil)
        if [[ "$2" == CFBundleIdentifier ]]; then echo org.unixnu.inputmethod.OPDRime
        else echo OPDInputMethod; fi ;;
    codesign)
        [[ ! -e "$HOME/bad-signature" ]] || exit 1
        if [[ "$1" == -d ]]; then echo CDHash=1234567890abcdef1234567890abcdef12345678 >&2; fi ;;
    ditto)
        cp -R "$1" "$2"
        [[ ! -e "$HOME/fail-copy" ]] ;;
    *) exit 2 ;;
esac
STUB
for name in uname id stat plutil codesign ditto; do
    cp "$bin/stub" "$bin/$name"
    chmod +x "$bin/$name"
done
export PATH="$bin:$PATH"
cat >"$kit/tb710fu-ime" <<'FAKE'
#!/bin/bash
set -eu
target="$HOME/Library/Input Methods/OPDInputMethod.app"
receipt="$HOME/Library/Application Support/TB710FU-OPDInputMethod"
case "$1" in
    preflight) [[ ! -e "$HOME/registered" ]] ;;
    publish)
        [[ ! -e "$target" && ! -e "$HOME/fail-publish" ]] || exit 1
        mv "$receipt/staged.app" "$target" ;;
    enable)
        [[ ! -e "$HOME/fail-enable" ]] || exit 1
        touch "$HOME/registered" ;;
    status) echo status ;;
    check-remove) [[ ! -e "$HOME/selected" ]] ;;
    disable) [[ ! -e "$HOME/fail-disable" ]] || exit 1; rm -f "$HOME/registered" ;;
    trash) [[ ! -e "$HOME/registered" ]] || exit 1; mv "$target" "$HOME/Trash" ;;
    *) exit 2 ;;
esac
FAKE
chmod +x "$kit/tb710fu-ime"
app="$kit/OPDInputMethod.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/SharedSupport"
echo '1:5:501' >"$app/identity"
echo '#!/bin/bash' >"$app/Contents/MacOS/OPDInputMethod"
chmod +x "$app/Contents/MacOS/OPDInputMethod"
echo schema >"$app/Contents/SharedSupport/rime_ice.schema.yaml"
add_ime() { bash "$kit/install-user.sh" "$@"; }
remove_ime() { bash "$kit/uninstall-user.sh" "$@"; }
reject() {
    if "$@" >"$tmp/rejected.log" 2>&1; then echo "Unexpected success: $*" >&2; exit 1; fi
}
add_ime
[[ ! -e "$methods" && ! -e "$receipt" && ! -e "$HOME/registered" ]]
for fault in bad-user registered bad-signature fail-copy fail-publish; do
    touch "$HOME/$fault"
    reject add_ime --install
    [[ ! -e "$target" && ! -e "$receipt" ]]
    rm "$HOME/$fault"
done
mkdir "$target"
reject add_ime --install
reject remove_ime --remove
rmdir "$target"
mkdir "$methods/Other Name.app"
reject add_ime --install
rmdir "$methods/Other Name.app"
touch "$HOME/fail-enable"
reject add_ime --install
[[ -f "$receipt/identity" && -d "$target" && ! -e "$HOME/registered" ]]
rm "$HOME/fail-enable"
add_ime --enable
reject add_ime --install
remove_ime
[[ -d "$target" && -e "$HOME/registered" ]]
for fault in selected fail-disable; do
    touch "$HOME/$fault"
    reject remove_ime --remove
    [[ -d "$target" && -e "$HOME/registered" ]]
    rm "$HOME/$fault"
done
echo '1:88:501' >"$target/identity"
reject remove_ime --remove
[[ -e "$HOME/registered" ]]
echo '1:5:501' >"$target/identity"
remove_ime --remove
[[ ! -e "$target" && ! -e "$receipt" && ! -e "$HOME/registered" && -d "$HOME/Trash" ]]
[[ $(cat "$HOME/Library/RimeOPD/default.custom.yaml") == preserve ]]
echo "PASS user IME installation, deferred registration and rollback (mocked TIS)"
