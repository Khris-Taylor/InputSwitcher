#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
DIST_DIR="$ROOT_DIR/dist"
EXT_ID="com.obsproject.Studio.Plugin.InputSwitcher"
EXT_BRANCH="stable"
ARCH="$(uname -m)"
TARGET="all"
CLEAN_WORK=1

usage() {
    cat <<EOF
Usage: $(basename "$0") [--target obs33|obs32|all] [--keep-work]
Builds official Flatpak Extension bundles (.flatpak) for InputSwitcher.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target)
            TARGET="${2:-}"
            shift 2
            ;;
        --keep-work)
            CLEAN_WORK=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

case "$TARGET" in
    obs33|obs32|all) ;;
    *)
        echo "Invalid --target '$TARGET'. Expected obs33, obs32, or all." >&2
        exit 1
        ;;
esac

VERSION="$(sed -nE 's/^project\(obs-inputswitcher VERSION ([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$ROOT_DIR/CMakeLists.txt" | head -n1)"
if [[ -z "$VERSION" ]]; then
    echo "Failed to detect plugin version from CMakeLists.txt" >&2
    exit 1
fi

mkdir -p "$DIST_DIR"

build_target() {
    local label="$1"
    local sdk_ver="$2"
    local preset="$3"
    local obs_scope="$4"
    local obs_prefix="$5"
    local so_rel="$6"

    if [[ ! -d "$obs_prefix/lib/cmake/libobs" ]]; then
        echo "Error: OBS SDK headers not found at $obs_prefix (scope=$obs_scope)" >&2
        exit 1
    fi
    if ! flatpak info "org.freedesktop.Sdk/$ARCH/$sdk_ver" >/dev/null 2>&1; then
        echo "Error: org.freedesktop.Sdk/$ARCH/$sdk_ver is not installed." >&2
        exit 1
    fi

    echo "=== Building Flatpak Extension ($label | SDK $sdk_ver) ==="
    local work_dir
    work_dir="$(mktemp -d "/tmp/inputswitcher-flatpak-${label}.XXXXXX")"
    local stage_dir="$work_dir/stage"
    local repo_dir="$work_dir/repo"
    local out_bundle="$DIST_DIR/obs-inputswitcher-${VERSION}-flatpak-${label}-${ARCH}.flatpak"
    local build_dir="$ROOT_DIR/build-${label}"

    flatpak run --filesystem=host --filesystem="$obs_prefix:ro" --command=sh "org.freedesktop.Sdk//$sdk_ver" -c "
        set -euo pipefail
        cd \"$ROOT_DIR\"
        cmake --preset \"$preset\" -DCMAKE_PREFIX_PATH=\"$obs_prefix\"
        cmake --build --preset \"$preset\" -j\"$(nproc)\"
    "

    flatpak build-init --type=extension --arch="$ARCH" \
        "$stage_dir" "$EXT_ID" \
        "org.freedesktop.Sdk//$sdk_ver" \
        "org.freedesktop.Platform//$sdk_ver" \
        "$EXT_BRANCH"

    cat > "$stage_dir/metadata" <<EOF
[Runtime]
name=$EXT_ID
runtime=org.freedesktop.Platform/$ARCH/$sdk_ver
sdk=org.freedesktop.Sdk/$ARCH/$sdk_ver

[ExtensionOf]
ref=app/com.obsproject.Studio/$ARCH/stable
EOF

    flatpak run --filesystem=host --filesystem="$stage_dir:rw" --command=sh "org.freedesktop.Sdk//$sdk_ver" -c "
        set -euo pipefail
        DESTDIR=\"$stage_dir/files\" cmake --install \"$build_dir\" --prefix / --strip
    "

    local so_path="$stage_dir/files/$so_rel"
    if [[ ! -f "$so_path" ]]; then
        echo "Error: expected plugin binary not found at $so_path" >&2
        exit 1
    fi

    if readelf -d "$so_path" | grep -qE "RPATH|RUNPATH"; then
        echo "Error: forbidden RPATH/RUNPATH detected in $so_path:" >&2
        readelf -d "$so_path" | grep -E "RPATH|RUNPATH" >&2
        exit 1
    fi
    echo "RPATH check OK (clean): $so_path"

    mkdir -p "$stage_dir/files/share/metainfo"
    cp -f "$SCRIPT_DIR/com.obsproject.Studio.Plugin.InputSwitcher.metainfo.xml" \
        "$stage_dir/files/share/metainfo/$EXT_ID.metainfo.xml"

    mkdir -p \
        "$stage_dir/files/share/icons/hicolor/64x64/apps" \
        "$stage_dir/files/share/icons/hicolor/128x128/apps" \
        "$stage_dir/files/share/icons/hicolor/256x256/apps" \
        "$stage_dir/files/share/icons/hicolor/512x512/apps" \
        "$stage_dir/files/share/icons/hicolor/scalable/apps"
    cp -f "$ROOT_DIR/data/icons/icon-64.png" "$stage_dir/files/share/icons/hicolor/64x64/apps/$EXT_ID.png"
    cp -f "$ROOT_DIR/data/icons/icon-128.png" "$stage_dir/files/share/icons/hicolor/128x128/apps/$EXT_ID.png"
    cp -f "$ROOT_DIR/data/icons/icon-256.png" "$stage_dir/files/share/icons/hicolor/256x256/apps/$EXT_ID.png"
    cp -f "$ROOT_DIR/docs/assets/icon-512.png" "$stage_dir/files/share/icons/hicolor/512x512/apps/$EXT_ID.png"
    cp -f "$ROOT_DIR/docs/assets/logo.svg" "$stage_dir/files/share/icons/hicolor/scalable/apps/$EXT_ID.svg"

    flatpak build-export --runtime --files=files --arch="$ARCH" --disable-sandbox \
        "$repo_dir" "$stage_dir" "$EXT_BRANCH" >/dev/null
    flatpak build-bundle --runtime --arch="$ARCH" \
        "$repo_dir" "$out_bundle" "$EXT_ID" "$EXT_BRANCH"

    echo "Created bundle: $out_bundle ($(du -h "$out_bundle" | cut -f1))"

    if [[ "$CLEAN_WORK" -eq 1 ]]; then
        rm -rf "$work_dir"
    else
        echo "Preserved work dir: $work_dir"
    fi
}

if [[ "$TARGET" == "obs33" || "$TARGET" == "all" ]]; then
    OBS33_PREFIX="$HOME/.local/share/flatpak/app/com.obsproject.Studio/$ARCH/stable/active/files"
    [[ -d "$OBS33_PREFIX/lib/cmake/libobs" ]] || OBS33_PREFIX="$HOME/.local/share/flatpak/app/com.obsproject.Studio/current/active/files"
    build_target "obs33" "26.08" "linux-flatpak-obs33" "user" "$OBS33_PREFIX" \
        "lib/obs-modules/plugins/obs-inputswitcher.so"
fi

if [[ "$TARGET" == "obs32" || "$TARGET" == "all" ]]; then
    OBS32_PREFIX="/var/lib/flatpak/app/com.obsproject.Studio/$ARCH/stable/active/files"
    [[ -d "$OBS32_PREFIX/lib/cmake/libobs" ]] || OBS32_PREFIX="/var/lib/flatpak/app/com.obsproject.Studio/current/active/files"
    build_target "obs32" "25.08" "linux-flatpak-obs32" "system" "$OBS32_PREFIX" \
        "lib/obs-plugins/obs-inputswitcher.so"
fi
