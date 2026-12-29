#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
DIST_DIR="$ROOT_DIR/dist"
ARCH="$(uname -m)"

VERSION="$(sed -nE 's/^project\(obs-inputswitcher VERSION ([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$ROOT_DIR/CMakeLists.txt" | head -n1)"
if [[ -z "$VERSION" ]]; then
    echo "Failed to detect version from CMakeLists.txt" >&2
    exit 1
fi

BUNDLE_NAME="InputSwitcher-${VERSION}-Linux-${ARCH}"
STAGE_DIR="$(mktemp -d "/tmp/${BUNDLE_NAME}.XXXXXX")"
trap 'rm -rf "$STAGE_DIR"' EXIT

BUNDLE_ROOT="$STAGE_DIR/$BUNDLE_NAME"
mkdir -p "$BUNDLE_ROOT/packages"

cp -f "$SCRIPT_DIR/install-linux.sh" "$BUNDLE_ROOT/"
cp -f "$SCRIPT_DIR/uninstall-linux.sh" "$BUNDLE_ROOT/"
chmod +x "$BUNDLE_ROOT/install-linux.sh" "$BUNDLE_ROOT/uninstall-linux.sh"

if [[ -f "$ROOT_DIR/packaging/README.md" ]]; then
    cp -f "$ROOT_DIR/packaging/README.md" "$BUNDLE_ROOT/README.md"
fi

copied=0
for f in "$DIST_DIR"/*.flatpak "$DIST_DIR"/*.deb "$DIST_DIR"/obs-inputswitcher-*.tar.gz; do
    [[ -f "$f" ]] || continue
    cp -f "$f" "$BUNDLE_ROOT/packages/"
    copied=$((copied + 1))
done

if [[ "$copied" -eq 0 ]]; then
    echo "Error: no distribution artifacts found in $DIST_DIR" >&2
    exit 1
fi

(
    cd "$BUNDLE_ROOT/packages"
    sha256sum * > SHA256SUMS
)

OUT_TAR="$DIST_DIR/${BUNDLE_NAME}.tar.gz"
tar -C "$STAGE_DIR" -czf "$OUT_TAR" "$BUNDLE_NAME"

(
    cd "$DIST_DIR"
    sha256sum *.flatpak *.deb *.tar.gz 2>/dev/null > SHA256SUMS || true
)

echo "Created unified Linux release bundle: $OUT_TAR ($(du -h "$OUT_TAR" | cut -f1))"
