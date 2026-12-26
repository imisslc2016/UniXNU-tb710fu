#!/bin/bash
# Run as the signed-in user. Only retiring the old system helper needs sudo.
set -euo pipefail
source_app="${1:?Pass the built OPDTouchControl.app}"
here="$(cd "$(dirname "$0")" && pwd)"
user_id="$(id -u)"
[[ "$user_id" -ge 500 && "$user_id" = "$(stat -f %u /dev/console)" ]]
domain="gui/$user_id"
label=org.unixnu.opd-touch-ui
agents="$HOME/Library/LaunchAgents"
apps=/Applications
app="$apps/OPDTouchControl.app"
legacy="$apps/TB710FUControls.app"
widget=Contents/PlugIns/OPDTouchControlWidget.appex
registration=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
helper=/usr/local/bin/tb710fu-autorotate
check_id() {
    [[ ! -L "$1" && "$(plutil -extract CFBundleIdentifier raw "$1/Contents/Info.plist")" = "$2" ]]
}
check_id "$source_app" org.unixnu.OPDTouchControl
check_id "$source_app/$widget" org.unixnu.OPDTouchControl.Widget
[[ -s "$source_app/$widget/Contents/Resources/Metadata.appintents/extract.actionsdata" ]]
codesign --verify --deep --strict "$source_app"
[[ ! -e "$app" ]] || check_id "$app" org.unixnu.OPDTouchControl
[[ ! -e "$legacy" ]] || check_id "$legacy" com.tb710fu.controls
[[ -w "$apps" && ! -L "$app" && ! -L "$legacy" ]]
[[ ! -e "/Library/LaunchAgents/$label.plist" ]] || { echo "System agent already owns $label" >&2; exit 1; }
mkdir -p "$agents" "$HOME/Library/Application Support/OPDTouchControl"
backup="$(mktemp -d "$HOME/Library/Application Support/OPDTouchControl/previous.XXXXXXXX")"
echo "Backup $backup"
# Launch Services can discover an old .app even inside Application Support.
# Keep only verified archives there. Stage on the same volume as the live app
# so the rollback path never needs to decompress or re-sign a replacement.
work="$(mktemp -d "$apps/.OPDTouchControl.XXXXXXXX")"
staged="$work/OPDTouchControl.app"
armed=0
preserve=0
archive() {
    local original="$1" name="${1##*/}" out
    out="$backup/${name%.app}.zip"
    ditto -c -k --keepParent "$original" "$out.partial"
    ditto -x -k "$out.partial" "$work/check"
    diff -qr "$original" "$work/check/$name"
    mv "$out.partial" "$out"
}
rollback() {
    launchctl bootout "$domain/$label" 2>/dev/null || true
    if [[ ! -d "$staged" && -d "$app" ]]; then
        pluginkit -r "$app/$widget" || true
        mv "$app" "$work/failed" || return 1
    fi
    if [[ -d "$work/old" ]]; then
        [[ ! -e "$app" && ! -L "$app" ]] && mv "$work/old" "$app" || return 1
    fi
    if [[ -d "$app" ]]; then
        "$registration" -f "$app"
        [[ ! -d "$app/$widget" ]] || pluginkit -a "$app/$widget"
    fi
    if [[ -f "$backup/$label.plist" ]]; then
        cp -p "$backup/$label.plist" "$agents/$label.plist" || return 1
        launchctl bootstrap "$domain" "$agents/$label.plist" || return 1
    elif [[ -f "$agents/$label.plist" ]]; then
        mv "$agents/$label.plist" "$backup/new.plist" || return 1
    fi
}
cleanup() {
    local status=$?
    trap - EXIT HUP INT TERM
    set +e
    if ((armed)); then rollback || preserve=1; fi
    if ((preserve)); then
        echo "Check the restore in $work and the archive in $backup" >&2
        exit 1
    fi
    [[ "$work" == "$apps"/.OPDTouchControl.???????? && ! -L "$work" ]] || exit 1
    rm -rf "$work" || exit 1
    exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
ditto "$source_app" "$staged"
codesign --verify --deep --strict "$staged"
plutil -lint "$here/$label.plist"
if [[ -f "$agents/$label.plist" ]]; then cp -p "$agents/$label.plist" "$backup/$label.plist"; fi
if [[ -d "$app" ]]; then archive "$app"; fi
if [[ -d "$legacy" ]]; then archive "$legacy"; fi
armed=1
launchctl bootout "$domain/$label" 2>/dev/null || true
if [[ -d "$app" ]]; then
    mv "$app" "$work/old"
    diff -qr "$work/old" "$work/check/OPDTouchControl.app"
fi
mv "$staged" "$app"
install -m 644 "$here/$label.plist" "$agents/$label.plist"
"$registration" -f "$app"
pluginkit -a "$app/$widget"
launchctl bootstrap "$domain" "$agents/$label.plist"
ready=0
for ((i=0; i<20; ++i)); do
    sleep 1
    pid="$(launchctl print "$domain/$label" 2>/dev/null | awk '$1=="pid" && $2=="=" {print $3; exit}' || true)"
    if [[ "$pid" =~ ^[1-9][0-9]*$ && "$pid" = "$(plutil -extract publisherPID raw /tmp/opd2515_control_state.json 2>/dev/null)" ]] &&
       plutil -extract keepAwake raw /tmp/opd2515_control_state.json >/dev/null 2>&1 &&
       pluginkit -m -v -i org.unixnu.OPDTouchControl.Widget | grep -F "$app/$widget" >/dev/null; then
        ready=1
        break
    fi
done
test "$ready" = 1
armed=0

# Retire both redundant jobs only after the replacement reports state.
for job in com.tb710fu.controls.app com.tb710fu.autorotate; do
    launchctl bootout "$domain/$job" 2>/dev/null || true
    if launchctl print "$domain/$job" >/dev/null 2>&1; then echo "$job still loaded" >&2; exit 1; fi
    if [[ -f "$agents/$job.plist" ]]; then mv "$agents/$job.plist" "$backup/"; fi
done
if [[ -d "$legacy" ]]; then
    pluginkit -r "$legacy/Contents/PlugIns/TB710FUControlsWidget.appex" || true
    "$registration" -u "$legacy" || true
    diff -qr "$legacy" "$work/check/TB710FUControls.app"
    mv "$legacy" "$work/legacy"
fi
if [[ -f "$helper" ]]; then
    cp -p "$helper" "$backup/"
    if [[ -t 0 ]]; then sudo /bin/rm "$helper"; else sudo -S /bin/rm "$helper"; fi
fi
echo "OPDTouchControl installed"
