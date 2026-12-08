#!/usr/bin/env bash
# Installs a pacman hook that rebuilds orbit after Hyprland or one of its libraries is
# updated. Hyprland only loads a plugin built against its exact commit and the minor
# versions of aquamarine, hyprutils, hyprgraphics, hyprcursor and hyprlang.
#   contrib/install-pacman-hook.sh            installs it (asks for sudo)
#   contrib/install-pacman-hook.sh --remove   takes it away
set -euo pipefail

HOOK=/etc/pacman.d/hooks/orbit-rebuild.hook
SCRIPT="$(dirname "$(readlink -f "$0")")/rebuild.sh"

if [[ "${1:-}" == "--remove" ]]; then
    sudo rm -f "$HOOK"
    echo "Removed $HOOK"
    exit 0
fi

if [[ "$SCRIPT" == *" "* ]]; then
    echo "pacman can't run a path with spaces in it: move the orbit folder first" >&2
    exit 1
fi

# The build runs as you, never as root
sudo install -Dm644 /dev/stdin "$HOOK" <<HOOK_FILE
[Trigger]
Operation = Install
Operation = Upgrade
Type = Package
Target = hyprland
Target = hyprland-git
Target = aquamarine
Target = aquamarine-git
Target = hyprutils
Target = hyprutils-git
Target = hyprgraphics
Target = hyprgraphics-git
Target = hyprcursor
Target = hyprcursor-git
Target = hyprlang
Target = hyprlang-git

[Action]
Description = Rebuilding the orbit plugin for the new Hyprland...
When = PostTransaction
Exec = /usr/bin/runuser -u $USER -- $SCRIPT
HOOK_FILE

echo "Installed $HOOK: orbit rebuilds itself after each Hyprland update"
