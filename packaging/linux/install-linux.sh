#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -d "$SCRIPT_DIR/packages" ]]; then
    PKG_DIR="$SCRIPT_DIR/packages"
elif [[ -d "$SCRIPT_DIR/../../dist" ]]; then
    PKG_DIR="$(cd "$SCRIPT_DIR/../../dist" && pwd)"
else
    PKG_DIR="$SCRIPT_DIR"
fi

AUTO_MODE=0
INSTALL_ALL=0
ASSUME_YES=0
DRY_RUN=0
FILTER_TARGET=""

usage() {
    cat <<EOF
InputSwitcher Linux Auto-Installer

Usage: $(basename "$0") [OPTIONS]

Options:
  --auto              Automatically choose best single match or install non-interactively
  --all               Install for all detected compatible OBS installations
  --target TARGET     Filter target: flatpak-obs32 | flatpak-obs33 | native
  -y, --yes           Confirm prompts automatically (including legacy cleanup)
  --dry-run           Detect OBS installations and print plan without making changes
  -h, --help          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --auto) AUTO_MODE=1; shift ;;
        --all) INSTALL_ALL=1; shift ;;
        --target) FILTER_TARGET="${2:-}"; shift 2 ;;
        -y|--yes) ASSUME_YES=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

run_cmd() {
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "[DRY-RUN] $*"
    else
        eval "$@"
    fi
}

extract_major() {
    echo "$1" | sed -nE 's/^([0-9]+)\..*/\1/p' | head -n1
}

find_pkg() {
    local pattern="$1"
    local found
    found="$(find "$PKG_DIR" -maxdepth 1 -type f -name "$pattern" | sort | head -n1)"
    echo "$found"
}

declare -a TARGET_IDS=()
declare -a TARGET_DESCS=()
declare -a TARGET_KINDS=()
declare -a TARGET_SCOPES=()
declare -a TARGET_VERSIONS=()
declare -a TARGET_RUNTIMES=()
declare -a TARGET_PKGS=()
declare -a BLOCKED_MSGS=()

detect_flatpak_scope() {
    local scope="$1"
    if ! command -v flatpak >/dev/null 2>&1; then
        return 0
    fi
    if ! flatpak info "--${scope}" com.obsproject.Studio >/dev/null 2>&1; then
        return 0
    fi

    local info ver runtime runtime_ver major target_ver pkg
    info="$(flatpak info "--${scope}" com.obsproject.Studio 2>/dev/null)"
    ver="$(echo "$info" | awk -F':' '/Versão:|Version:/ {gsub(/^[ \t]+/, "", $2); print $2; exit}')"
    runtime="$(flatpak info "--${scope}" --show-metadata com.obsproject.Studio 2>/dev/null | sed -nE 's/^runtime=(.*)/\1/p' | head -n1)"
    runtime_ver="${runtime##*/}"
    major="$(extract_major "${ver:-0}")"

    if [[ -n "$major" && "$major" -lt 32 ]]; then
        BLOCKED_MSGS+=("OBS Flatpak (--$scope) version $ver is below minimum supported OBS 32.0.")
        return 0
    fi

    if [[ "$runtime_ver" == "26.08" || "${major:-0}" -ge 33 ]]; then
        target_ver="obs33"
        pkg="$(find_pkg "obs-inputswitcher-*-flatpak-obs33-*.flatpak")"
    else
        target_ver="obs32"
        pkg="$(find_pkg "obs-inputswitcher-*-flatpak-obs32-*.flatpak")"
    fi

    local tid="flatpak-${target_ver}-${scope}"
    TARGET_IDS+=("$tid")
    TARGET_DESCS+=("OBS Studio ${ver:-unknown} (Flatpak --${scope}, Runtime ${runtime_ver:-unknown})")
    TARGET_KINDS+=("flatpak-${target_ver}")
    TARGET_SCOPES+=("$scope")
    TARGET_VERSIONS+=("${ver:-unknown}")
    TARGET_RUNTIMES+=("${runtime_ver:-unknown}")
    TARGET_PKGS+=("$pkg")
}

detect_native_obs() {
    local ver="" major="" pkg="" kind="" desc=""
    if command -v dpkg-query >/dev/null 2>&1 && dpkg-query -W -f='${Status}\n' obs-studio 2>/dev/null | grep -q "install ok installed"; then
        ver="$(dpkg-query -W -f='${Version}' obs-studio 2>/dev/null | sed -E 's/^[0-9]+://; s/[+-].*//')"
        desc="OBS Studio $ver (Native APT/DEB)"
    elif command -v obs >/dev/null 2>&1; then
        ver="$(obs --version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -n1 || true)"
        desc="OBS Studio ${ver:-unknown} (Native binary: $(command -v obs))"
    else
        return 0
    fi

    major="$(extract_major "${ver:-0}")"
    if [[ -n "$major" && "$major" -lt 32 ]]; then
        BLOCKED_MSGS+=("$desc — unsupported: InputSwitcher requires OBS Studio 32.0 or newer.")
        return 0
    fi

    if [[ "${major:-0}" -ge 33 ]]; then
        kind="native-obs33"
        pkg="$(find_pkg "obs-inputswitcher-*-obs33-*.deb")"
        if [[ -z "$pkg" ]]; then
            pkg="$(find_pkg "obs-inputswitcher-*-obs33-*.tar.gz")"
        fi
    else
        kind="native-obs32"
        pkg="$(find_pkg "obs-inputswitcher-*-obs32-*.deb")"
        if [[ -z "$pkg" ]]; then
            pkg="$(find_pkg "obs-inputswitcher-*-obs32-*.tar.gz")"
        fi
    fi

    TARGET_IDS+=("native")
    TARGET_DESCS+=("$desc")
    TARGET_KINDS+=("$kind")
    TARGET_SCOPES+=("system")
    TARGET_VERSIONS+=("${ver:-unknown}")
    TARGET_RUNTIMES+=("native")
    TARGET_PKGS+=("$pkg")
}

detect_flatpak_scope "user"
detect_flatpak_scope "system"
detect_native_obs

echo "=== InputSwitcher Linux Installer ==="
echo "Package directory: $PKG_DIR"
echo ""

if [[ ${#BLOCKED_MSGS[@]} -gt 0 ]]; then
    echo "Notice — Unsupported OBS installations detected:"
    for msg in "${BLOCKED_MSGS[@]}"; do
        echo "  [!] $msg"
    done
    echo ""
fi

if [[ ${#TARGET_IDS[@]} -eq 0 ]]; then
    echo "No compatible OBS Studio (32.0+) installation detected." >&2
    exit 1
fi

echo "Detected OBS installations:"
for i in "${!TARGET_IDS[@]}"; do
    pkg_label="${TARGET_PKGS[$i]:-(package not found in $PKG_DIR)}"
    echo "  [$((i+1))] ${TARGET_DESCS[$i]}"
    echo "      ID: ${TARGET_IDS[$i]} | Selected package: $(basename "$pkg_label")"
done
echo ""

declare -a SELECTED_INDICES=()
if [[ -n "$FILTER_TARGET" ]]; then
    for i in "${!TARGET_IDS[@]}"; do
        if [[ "${TARGET_IDS[$i]}" == *"$FILTER_TARGET"* || "${TARGET_KINDS[$i]}" == *"$FILTER_TARGET"* ]]; then
            SELECTED_INDICES+=("$i")
        fi
    done
elif [[ "$INSTALL_ALL" -eq 1 || ${#TARGET_IDS[@]} -eq 1 ]]; then
    for i in "${!TARGET_IDS[@]}"; do
        SELECTED_INDICES+=("$i")
    done
elif [[ "$AUTO_MODE" -eq 1 ]]; then
    SELECTED_INDICES+=(0)
else
    read -r -p "Choose target number (or 'a' for all, 'q' to quit): " choice
    case "$choice" in
        q|Q) exit 0 ;;
        a|A)
            for i in "${!TARGET_IDS[@]}"; do
                SELECTED_INDICES+=("$i")
            done
            ;;
        *)
            if [[ "$choice" =~ ^[0-9]+$ ]] && (( choice >= 1 && choice <= ${#TARGET_IDS[@]} )); then
                SELECTED_INDICES+=("$((choice-1))")
            else
                echo "Invalid selection: $choice" >&2
                exit 1
            fi
            ;;
    esac
fi

if [[ ${#SELECTED_INDICES[@]} -eq 0 ]]; then
    echo "No targets matched selection." >&2
    exit 1
fi

maybe_cleanup_flatpak_legacy() {
    local legacy_dir="$HOME/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-inputswitcher"
    if [[ -d "$legacy_dir" ]]; then
        echo "Found legacy Flatpak user plugin copy: $legacy_dir"
        if [[ "$ASSUME_YES" -eq 1 || "$DRY_RUN" -eq 1 ]]; then
            run_cmd "rm -rf \"$legacy_dir\""
        else
            read -r -p "Remove legacy copy to avoid 'Legacy' warnings in OBS 33+? [y/N]: " ans
            if [[ "$ans" =~ ^[yYsS]$ ]]; then
                rm -rf "$legacy_dir"
            fi
        fi
    fi
}

install_flatpak_woff_fontconfig_guard() {
    if [[ -d /usr/share/fonts/woff ]] || find /usr/share/fonts -maxdepth 3 -type f \( -name "*.woff" -o -name "*.woff2" \) -print -quit 2>/dev/null | grep -q .; then
        local fc_dir="$HOME/.var/app/com.obsproject.Studio/config/fontconfig/conf.d"
        local fc_file="$fc_dir/99-reject-woff.conf"
        echo "Host .woff/.woff2 fonts detected; applying Flatpak 26.08 fontconfig stability guard: $fc_file"
        if [[ "$DRY_RUN" -eq 1 ]]; then
            echo "[DRY-RUN] write $fc_file"
        else
            mkdir -p "$fc_dir"
            cat > "$fc_file" <<'EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <selectfont>
    <rejectfont>
      <glob>*.woff</glob>
      <glob>*.woff2</glob>
    </rejectfont>
  </selectfont>
</fontconfig>
EOF
        fi
    fi
}

for idx in "${SELECTED_INDICES[@]}"; do
    kind="${TARGET_KINDS[$idx]}"
    scope="${TARGET_SCOPES[$idx]}"
    pkg="${TARGET_PKGS[$idx]}"

    if [[ -z "$pkg" || ! -f "$pkg" ]]; then
        echo "Error: required package for '${TARGET_DESCS[$idx]}' is missing in $PKG_DIR" >&2
        exit 1
    fi

    echo "Installing for: ${TARGET_DESCS[$idx]}"
    if [[ "$kind" == flatpak-* ]]; then
        if [[ "$scope" == "system" ]]; then
            run_cmd "sudo flatpak install --system -y --reinstall \"$pkg\""
        else
            run_cmd "flatpak install --user -y --reinstall \"$pkg\""
        fi
        if [[ "$kind" == "flatpak-obs33" ]]; then
            maybe_cleanup_flatpak_legacy
            install_flatpak_woff_fontconfig_guard
        fi
    elif [[ "$pkg" == *.deb ]]; then
        run_cmd "sudo apt-get install -y \"$pkg\""
    elif [[ "$pkg" == *.tar.gz ]]; then
        run_cmd "sudo tar -xzf \"$pkg\" -C / --strip-components=1"
    fi
    echo "Done: ${TARGET_IDS[$idx]}"
done
