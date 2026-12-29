#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
DIST_DIR="$ROOT_DIR/dist"
BUILD_UBUNTU2604="${BUILD_UBUNTU2604:-0}"

mkdir -p "$DIST_DIR"

extract_from_dockerfile() {
    local dockerfile="$1"
    local tag="$2"

    echo "=== Building native Linux packages with $dockerfile ==="
    docker build -f "$dockerfile" -t "$tag" "$ROOT_DIR"

    local cid
    cid="$(docker create "$tag")"
    trap 'docker rm -f "$cid" >/dev/null 2>&1 || true' RETURN
    docker cp "$cid:/out/." "$DIST_DIR/"
    docker rm -f "$cid" >/dev/null 2>&1 || true
    trap - RETURN
}

extract_from_dockerfile "$SCRIPT_DIR/Dockerfile.ubuntu2404" "inputswitcher-ubuntu2404:1.0.0"

if [[ "$BUILD_UBUNTU2604" -eq 1 ]]; then
    extract_from_dockerfile "$SCRIPT_DIR/Dockerfile.ubuntu2604" "inputswitcher-ubuntu2604:1.0.0"
else
    echo "Skipping Dockerfile.ubuntu2604 template (upstream Ubuntu 26.04 APT still ships libobs-dev 32.1.0; set BUILD_UBUNTU2604=1 to build anyway)."
fi

echo ""
echo "=== Verifying generated .deb packages ==="
for deb in "$DIST_DIR"/*.deb; do
    [[ -f "$deb" ]] || continue
    echo "--- $deb ---"
    dpkg-deb -I "$deb" | grep -E "Package:|Version:|Architecture:|Depends:" || true
    dpkg-deb -c "$deb"
done

(
    cd "$DIST_DIR"
    rm -f SHA256SUMS
    sha256sum *.flatpak *.deb *.tar.gz 2>/dev/null > SHA256SUMS || true
)
echo "Generated checksums in $DIST_DIR/SHA256SUMS"
