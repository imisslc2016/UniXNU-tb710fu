#!/bin/bash
# Test real signed copies and ZIPs. Only a private tree and simulated services
# are visible to the copied installer. Never start or register the app.
set -euo pipefail
src="$(cd "$(dirname "$0")/../.." && pwd)"
export sample="${1:?built control panel required}"
tmp="$(mktemp -d "$PWD/.tb710fu-install.XXXXXXXX")"
trap '[[ "$tmp" == "$PWD"/.tb710fu-install.???????? && ! -L "$tmp" ]] && rm -rf "$tmp"' EXIT
export HOME="$tmp/Simulated Home"
wrapper="$tmp/tb710fu-controls"
suite="$tmp/tb710fu-touch-suite/OPDTouchControl"
label=org.unixnu.opd-touch-ui
app="$HOME/Applications/OPDTouchControl.app"
agent="$HOME/Library/LaunchAgents/$label.plist"
receipts="$HOME/Library/Application Support/OPDTouchControl"
mkdir -p "$wrapper" "$suite" "$tmp/bin" "$HOME/Library/Caches" "$HOME/Applications"
cp "$src/tb710fu-controls/install.sh" "$wrapper/"
cp "$src/tb710fu-touch-suite/OPDTouchControl/$label.plist" "$suite/"
sed -e 's|^apps=/Applications$|apps="$HOME/Applications"|' \
    -e 's|^registration=.*|registration=mock-register|' \
    -e 's|^helper=.*|helper="$HOME/no-helper"|' \
    -e 's|"/Library/LaunchAgents/|"$HOME/System/LaunchAgents/|g' \
    -e 's|/tmp/opd2515_control_state.json|"$HOME/state.json"|g' \
    -e 's|/dev/console|"$HOME"|g' \
    "$src/tb710fu-touch-suite/OPDTouchControl/install.sh" >"$suite/install.sh"
grep -Fx 'apps="$HOME/Applications"' "$suite/install.sh" >/dev/null
grep -Fx 'registration=mock-register' "$suite/install.sh" >/dev/null
grep -Fx 'helper="$HOME/no-helper"' "$suite/install.sh" >/dev/null
cat >"$suite/build_and_install.sh" <<'BUILD'
set -eu
ditto "$sample" "$1/OPDTouchControl.app"
[[ ! -f "$HOME/fail-build" ]]
BUILD
cat >"$tmp/bin/service" <<'MOCK'
#!/bin/bash
set -eu
case "${0##*/}" in
    mock-register|sleep) exit 0 ;;
    sudo) exit 99 ;;
    ditto)
        if [[ "$1" == -c && -f "$HOME/fail-archive" ]]; then
            printf broken >"${!#}"
        else
            exec /usr/bin/ditto "$@"
        fi ;;
    launchctl)
        echo "$1" >>"$HOME/services"
        if [[ "$1" == print ]]; then
            [[ "$2" == */org.unixnu.opd-touch-ui ]] || exit 1
            echo 'pid = 734'
        fi ;;
    pluginkit)
        if [[ "$1" == -m ]]; then
            echo "$HOME/Applications/OPDTouchControl.app/Contents/PlugIns/OPDTouchControlWidget.appex"
        fi ;;
    *) exit 2 ;;
esac
MOCK
for cmd in launchctl pluginkit mock-register sleep sudo ditto; do
    cp "$tmp/bin/service" "$tmp/bin/$cmd"
    chmod +x "$tmp/bin/$cmd"
done
export PATH="$tmp/bin:$PATH"
run() { bash "$wrapper/install.sh" "$@" >"$tmp/output" 2>&1; }
reject() { if run "$@"; then echo 'Unexpected successful install' >&2; exit 1; fi; }
clean() {
    [[ -z "$(find "$HOME" -name '.OPDTouchControl.*' -o -name 'tb710fu-ui.*')" ]]
    [[ -z "$(find "$HOME/Library" -name '*.app')" ]]
}
echo '{"publisherPID":0,"keepAwake":false}' >"$HOME/state.json"
touch "$HOME/fail-build"
reject
clean
rm "$HOME/fail-build"
reject
[[ ! -e "$app" && ! -e "$agent" ]]
clean
echo '{"publisherPID":734,"keepAwake":false}' >"$HOME/state.json"
run || { cat "$tmp/output"; exit 1; }
clean
diff -qr "$app" "$sample"
echo old >"$app/Contents/Resources/previous-install"
codesign --force --sign - "$app" 2>/dev/null
echo '<!-- saved user agent -->' >>"$agent"
cp "$agent" "$tmp/old.plist"
ditto "$app" "$tmp/before.app"
: >"$HOME/services"
touch "$HOME/fail-archive"
reject
[[ ! -s "$HOME/services" ]]
clean
rm "$HOME/fail-archive"
echo '{"publisherPID":0,"keepAwake":false}' >"$HOME/state.json"
reject
diff -qr "$app" "$tmp/before.app"
cmp "$agent" "$tmp/old.plist"
clean
echo '{"publisherPID":734,"keepAwake":false}' >"$HOME/state.json"
ditto "$sample" "$tmp/Build/OPDTouchControl.app"
run "$tmp/Build" || { cat "$tmp/output"; exit 1; }
diff -qr "$app" "$sample"
diff -qr "$app" "$tmp/Build/OPDTouchControl.app"
clean
archives=("$receipts"/previous.*/OPDTouchControl.zip)
[[ "${#archives[@]}" == 2 ]]
for zip in "${archives[@]}"; do
    out="$(mktemp -d "$tmp/restore.XXXXXXXX")"
    ditto -x -k "$zip" "$out"
    diff -qr "$tmp/before.app" "$out/OPDTouchControl.app"
    codesign --verify --deep --strict "$out/OPDTouchControl.app"
done
echo 'PASS control panel fresh install, verified archives, failed startup, rollback and cleanup'
