#!/usr/bin/env bash
set -euo pipefail

DRY_RUN=0
EXT_ID="com.obsproject.Studio.Plugin.InputSwitcher"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--dry-run]"
            exit 0
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

run_cmd() {
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "[DRY-RUN] $*"
    else
        eval "$@"
    fi
}

echo "=== InputSwitcher Linux Uninstaller ==="

if command -v flatpak >/dev/null 2>&1; then
    if flatpak info --user "$EXT_ID" >/dev/null 2>&1; then
        echo "Removing Flatpak --user extension: $EXT_ID"
        run_cmd "flatpak uninstall --user -y \"$EXT_ID\""
    fi
    if flatpak info --system "$EXT_ID" >/dev/null 2>&1; then
        echo "Removing Flatpak --system extension: $EXT_ID"
        run_cmd "sudo flatpak uninstall --system -y \"$EXT_ID\""
    fi
fi

if command -v dpkg-query >/dev/null 2>&1 && dpkg-query -W -f='${Status}\n' obs-inputswitcher 2>/dev/null | grep -q "install ok installed"; then
    echo "Removing native APT package: obs-inputswitcher"
    run_cmd "sudo apt-get remove -y obs-inputswitcher"
fi

for dir in \
    "$HOME/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-inputswitcher" \
    "$HOME/.config/obs-studio/plugins/obs-inputswitcher"; do
    if [[ -d "$dir" ]]; then
        echo "Removing user plugin directory: $dir"
        run_cmd "rm -rf \"$dir\""
    fi
done

echo "Uninstall complete."
