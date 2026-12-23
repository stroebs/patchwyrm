#!/bin/sh
# Installs (or with --uninstall removes) the HAL plug-in. Restarts coreaudiod,
# which interrupts all audio for a moment.
set -eu
dest=/Library/Audio/Plug-Ins/HAL/Patchwyrm.driver
case "${1:-}" in
--uninstall) sudo rm -rf "$dest" ;;
"") echo "usage: $0 <path to Patchwyrm.driver> | --uninstall" >&2; exit 2 ;;
*)
    [ -f "$1/Contents/MacOS/Patchwyrm" ] || { echo "$1 is not a built Patchwyrm.driver" >&2; exit 1; }
    sudo rm -rf "$dest"
    sudo cp -R "$1" "$dest"
    sudo chown -R root:wheel "$dest"
    ;;
esac
sudo killall coreaudiod
