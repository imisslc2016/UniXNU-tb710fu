#!/bin/sh
# Usage: sh sample-grid.sh reference|tablet ./grid-render /path/image.heic fresh-output-dir
set -eu
[ "$#" -eq 4 ] || exit 2
case "$1" in tablet|reference) ;; *) exit 2 ;; esac
mkdir "$4"
for mode in full thumb; do
    if [ "$1" = tablet ]; then
        sysctl -n hw.tb710fu_iris33_status > "$4/$mode.before"
    fi
    "$2" "$mode" "$3" > "$4/$mode.json"
    if [ "$1" = tablet ]; then
        sleep 1
        sysctl -n hw.tb710fu_iris33_status > "$4/$mode.after"
    fi
done
