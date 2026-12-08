#!/usr/bin/env bash
# Rebuilds orbit.so against the Hyprland headers now installed. Run as your own user,
# the pacman hook does it after each update that would make Hyprland refuse the plugin.
set -euo pipefail

cd "$(dirname "$(readlink -f "$0")")/.."

if make --no-print-directory all >/dev/null 2>build.log; then
    rm -f build.log
    echo "orbit: rebuilt, Hyprland loads it at its next start"
else
    echo "orbit: the rebuild failed, see $PWD/build.log" >&2
    exit 1
fi
