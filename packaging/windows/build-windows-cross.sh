#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
DIST_DIR="${REPO_ROOT}/dist"
IMAGE_TAG="inputswitcher-win64-cross:1.0.0"

mkdir -p "${DIST_DIR}"

if ! command -v docker >/dev/null 2>&1; then
    echo "ERROR: docker is required to build Windows x64 packages locally." >&2
    exit 1
fi

echo "=== Building/checking Docker cross-compile toolchain (${IMAGE_TAG}) ==="
docker build \
    -f "${SCRIPT_DIR}/Dockerfile.win64-cross" \
    -t "${IMAGE_TAG}" \
    "${REPO_ROOT}"

HOST_UID="$(id -u)"
HOST_GID="$(id -g)"

echo "=== Cross-compiling Windows x64 DLLs (OBS 33 & OBS 32) and building Setup.exe ==="
docker run --rm \
    -v "${REPO_ROOT}:/src:ro" \
    -v "${DIST_DIR}:/out" \
    -e "HOST_UID=${HOST_UID}" \
    -e "HOST_GID=${HOST_GID}" \
    "${IMAGE_TAG}" \
    bash -ceu '
        JOBS="$(nproc)"
        rm -rf /work
        mkdir -p /work/build-v33 /work/stage-v33 /work/build-v32 /work/stage-v32

        build_variant() {
            local name="$1"
            local sdk_root="$2"
            local bdir="$3"
            local sdir="$4"
            echo "--- Configuring ${name} ---"
            cmake -S /src -B "${bdir}" -G Ninja \
                -DCMAKE_BUILD_TYPE=Release \
                -DCMAKE_TOOLCHAIN_FILE=/src/packaging/windows/toolchain-clang-cl-xwin.cmake \
                -DCMAKE_PREFIX_PATH="${sdk_root};${sdk_root}/deps" \
                -DOBS_INSTALL_LAYOUT=windows-v33
            echo "--- Building ${name} (${JOBS} jobs) ---"
            cmake --build "${bdir}" --parallel "${JOBS}"
            echo "--- Installing ${name} -> ${sdir} ---"
            cmake --install "${bdir}" --config Release --prefix "${sdir}"
        }

        build_variant "OBS 33 (33.0.3 ABI)" /opt/obs-sdk-v33 /work/build-v33 /work/stage-v33
        build_variant "OBS 32 (32.2.2 ABI)" /opt/obs-sdk-v32 /work/build-v32 /work/stage-v32

        inspect_dll() {
            local label="$1"
            local dll="$2"
            test -f "${dll}"
            echo "--- Verifying PE exports (${label}): ${dll} ---"
            local exports
            exports="$(llvm-readobj --coff-exports "${dll}")"
            for sym in obs_module_load obs_module_unload obs_module_ver obs_module_author; do
                if ! echo "${exports}" | grep -q "Name: ${sym}"; then
                    echo "ERROR: Missing expected export ${sym} in ${dll}" >&2
                    exit 1
                fi
            done
            echo "Required OBS exports OK: obs_module_load, obs_module_unload, obs_module_ver, obs_module_author"

            echo "--- Checking PE imports (${label}) ---"
            local imports
            imports="$(llvm-readobj --coff-imports "${dll}" | grep -E "^\s*Name:" | sort -u)"
            echo "${imports}"
            if echo "${imports}" | grep -qiE "libstdc\+\+|libgcc|mingw|msys"; then
                echo "ERROR: Unexpected MinGW/GNU runtime dependency in ${dll}" >&2
                exit 1
            fi
        }

        inspect_dll "OBS 33" /work/stage-v33/obs-inputswitcher.dll
        inspect_dll "OBS 32" /work/stage-v32/obs-inputswitcher.dll

        VERSION="$(sed -nE "s/^project\\(obs-inputswitcher VERSION ([0-9]+\\.[0-9]+\\.[0-9]+).*/\\1/p" /src/CMakeLists.txt | head -n1)"
        VERSION="${VERSION:-1.0.0}"

        # Create Portable ZIPs
        mkdir -p /work/zip33/obs-inputswitcher /work/zip32/obs-inputswitcher/bin/64bit
        cp -a /work/stage-v33/* /work/zip33/obs-inputswitcher/
        (cd /work/zip33 && zip -qr "/out/InputSwitcher-${VERSION}-Windows-x64-OBS33-Portable.zip" obs-inputswitcher)

        cp -f /work/stage-v32/obs-inputswitcher.dll /work/zip32/obs-inputswitcher/bin/64bit/obs-inputswitcher.dll
        cp -a /work/stage-v32/data /work/zip32/obs-inputswitcher/data
        (cd /work/zip32 && zip -qr "/out/InputSwitcher-${VERSION}-Windows-x64-OBS32-Portable.zip" obs-inputswitcher)

        # Build Inno Setup .exe installer via Wine
        echo "--- Packaging Inno Setup EXE ---"
        export XDG_RUNTIME_DIR=/tmp/wine-rt
        mkdir -p "${XDG_RUNTIME_DIR}"
        chmod 700 "${XDG_RUNTIME_DIR}"
        WINEDEBUG=-all wine /opt/innosetup/ISCC.exe \
            "/DMyAppVersion=${VERSION}" \
            "/DStageDir=Z:\\work\\stage-v33" \
            "/DStageDirV32=Z:\\work\\stage-v32" \
            "/DOutputDir=Z:\\out" \
            "Z:\\src\\packaging\\windows\\InputSwitcher.iss" | tee /work/iscc.log

        SETUP_EXE="/out/InputSwitcher-${VERSION}-Windows-x64-Setup.exe"
        test -s "${SETUP_EXE}"

        echo "--- Verifying installer payload from ISCC compilation log ---"
        for expected in "obs-inputswitcher.dll" "manifest.json" "en-US.ini" "pt-BR.ini"; do
            if ! grep -q "${expected}" /work/iscc.log; then
                echo "ERROR: Expected file ${expected} missing from ISCC compilation log" >&2
                exit 1
            fi
        done
        if ! grep -q "stage-v32" /work/iscc.log; then
            echo "ERROR: Expected OBS 32 staging path missing from ISCC compilation log" >&2
            exit 1
        fi

        # Generate SHA256SUMS-windows.txt
        (
            cd /out
            sha256sum \
                "InputSwitcher-${VERSION}-Windows-x64-Setup.exe" \
                "InputSwitcher-${VERSION}-Windows-x64-OBS33-Portable.zip" \
                "InputSwitcher-${VERSION}-Windows-x64-OBS32-Portable.zip" \
                > SHA256SUMS-windows.txt
        )

        chown "${HOST_UID}:${HOST_GID}" \
            "/out/InputSwitcher-${VERSION}-Windows-x64-Setup.exe" \
            "/out/InputSwitcher-${VERSION}-Windows-x64-OBS33-Portable.zip" \
            "/out/InputSwitcher-${VERSION}-Windows-x64-OBS32-Portable.zip" \
            /out/SHA256SUMS-windows.txt
    '

echo ""
echo "=== Windows x64 cross-compile & packaging complete ==="
ls -lh "${DIST_DIR}"/InputSwitcher-*-Windows-* "${DIST_DIR}"/SHA256SUMS-windows.txt
