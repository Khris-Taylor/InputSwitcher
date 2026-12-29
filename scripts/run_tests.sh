#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

MODE="fast"
if [[ $# -gt 0 ]]; then
    case "$1" in
        --fast|--smoke|--stress|--all)
            MODE="${1#--}"
            shift
            ;;
        -h|--help)
            cat <<EOF
Usage: $(basename "$0") [--fast|--smoke|--stress|--all] [extra args for --stress]

  --fast    Static QA + CTest core unit & headless Qt6 UI tests (default)
  --smoke   --fast + isolated OBS 33-beta smoke test (requires OBS closed)
  --stress  --fast + full E2E stress battery (RTMP loopback, SRT, MIDI, 6-track MKV, Vertical Clean Feed)
  --all     --fast + Flatpak builds (obs33 + obs32) + ELF check + OBS 33-beta smoke test
EOF
            exit 0
            ;;
    esac
fi

run_fast() {
    echo "=== [1/2] Static QA audit ==="
    python3 "$ROOT_DIR/scripts/audit_static.py" --check-elf

    echo "=== [2/2] CTest (core_unit + ui_headless) via SDK 26.08 ==="
    local obs33_prefix="$HOME/.local/share/flatpak/app/com.obsproject.Studio/current/active/files"
    if [[ ! -d "$obs33_prefix/lib/cmake/libobs" ]]; then
        echo "Error: OBS 33 SDK headers not found at $obs33_prefix" >&2
        exit 1
    fi
    flatpak run --filesystem=host --filesystem="$obs33_prefix:ro" --command=sh org.freedesktop.Sdk//26.08 -c "
        set -euo pipefail
        cd \"$ROOT_DIR\"
        cmake -S . -B build-tests -G Ninja \
            -DCMAKE_PREFIX_PATH=\"$obs33_prefix\" \
            -DCMAKE_BUILD_TYPE=RelWithDebInfo \
            -DINPUTSWITCHER_BUILD_TESTS=ON
        cmake --build build-tests --target test_core_unit test_ui_headless -j\"\$(nproc)\"
        ctest --test-dir build-tests --output-on-failure
    "
}

case "$MODE" in
    fast)
        run_fast
        ;;
    smoke)
        run_fast
        bash "$ROOT_DIR/scripts/smoke_test_obs.sh" --obs 33-beta
        ;;
    stress)
        run_fast
        python3 "$ROOT_DIR/scripts/stress_test_auto.py" "$@"
        ;;
    all)
        run_fast
        bash "$ROOT_DIR/packaging/flatpak/build-flatpak-extension.sh" --target all
        python3 "$ROOT_DIR/scripts/audit_static.py" --check-elf
        bash "$ROOT_DIR/scripts/smoke_test_obs.sh" --obs 33-beta
        ;;
esac
