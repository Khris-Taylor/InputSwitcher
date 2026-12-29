# InputSwitcher Packaging & Distribution Guide (OBS 32–34)

InputSwitcher (`obs-inputswitcher`, plugin ID `com.inputswitcher.obs`, v1.0.0) supports **OBS Studio 32.0+**, including full metadata (`manifest.json`), clean binary hygiene (`CMAKE_SKIP_INSTALL_RPATH=ON`), and native layouts for **OBS 32** and **OBS 33/34**.

## 1. Install Layouts (`OBS_INSTALL_LAYOUT` & Presets)

All layouts are configured centrally in [CMakeLists.txt](../CMakeLists.txt) and [CMakePresets.json](../CMakePresets.json):

| Preset | `OBS_INSTALL_LAYOUT` | Target OBS | Binary Path | Data Path (`manifest.json`, `locale/*.ini`) |
|---|---|---|---|---|
| `linux-flatpak-obs33` | `flatpak-ext-v33` | Flatpak OBS 33/34 (`SDK 26.08`) | `lib/obs-modules/plugins/obs-inputswitcher.so` | `share/obs/obs-modules/plugins/obs-inputswitcher/` |
| `linux-flatpak-obs32` | `flatpak-ext-v32` | Flatpak OBS 32 (`SDK 25.08`) | `lib/obs-plugins/obs-inputswitcher.so` | `share/obs/obs-plugins/obs-inputswitcher/` |
| `linux-native-obs33` | `system-v33` | Linux native OBS 33/34 | `${LIBDIR}/obs-modules/plugins/obs-inputswitcher.so` | `${DATADIR}/obs/obs-modules/plugins/obs-inputswitcher/` |
| `linux-native-obs32` | `system-v32` | Linux native OBS 32.x | `${LIBDIR}/obs-plugins/obs-inputswitcher.so` | `${DATADIR}/obs/obs-plugins/obs-inputswitcher/` |
| `windows-x64-obs33` | `windows-v33` | Windows x64 OBS 33/34 | `obs-inputswitcher.dll` | `data/` |
| *(legacy dev)* | `user-legacy` | User override OBS 32 | `bin/64bit/obs-inputswitcher.so` | `data/` |

## 2. Building Linux Distribution Packages

### A. Official Flatpak Extensions (Recommended for All Linux Distros)
Requires `org.freedesktop.Sdk//26.08` (OBS 33/34) and/or `org.freedesktop.Sdk//25.08` (OBS 32):

```bash
./packaging/flatpak/build-flatpak-extension.sh --target all
```

Generates single-file extension bundles in `dist/`:
- `dist/obs-inputswitcher-1.0.0-flatpak-obs33-x86_64.flatpak`
- `dist/obs-inputswitcher-1.0.0-flatpak-obs32-x86_64.flatpak`

Every `.flatpak` bundle passes a strict `readelf -d` check ensuring zero leaked build `RPATH`/`RUNPATH`.

### B. Native Linux `.deb` & `.tar.gz` via Docker + CPack
Requires `docker`:

```bash
./packaging/linux/build-native-packages.sh
```

Generates native Ubuntu 24.04 LTS packages (`obs-studio (>= 32.0), obs-studio (<< 33.0~)`) in `dist/`.
> **Note on Ubuntu 26.04 (`Dockerfile.ubuntu2604`):** Upstream Ubuntu 26.04 APT currently ships `libobs-dev` `32.1.0`; once `libobs-dev >= 33.0` lands in Ubuntu 26.04 or upstream OBS PPA, set `BUILD_UBUNTU2604=1 ./packaging/linux/build-native-packages.sh`.

### C. Unified Release Tarball
Bundles `install-linux.sh`, `uninstall-linux.sh`, `README.md`, and all generated `dist/` packages into one archive:

```bash
./packaging/linux/build-release-bundle.sh
```

Produces `dist/InputSwitcher-1.0.0-Linux-x86_64.tar.gz` + updated `dist/SHA256SUMS`.

## 3. Triple OBS 32, 33.0 & 33.1-beta Local Testing (Isolated Profiles)

When OBS 32 (`--system stable`), OBS 33.0 (`--user stable`), and OBS 33.1-beta1 (`--user beta` from `flathub-beta`) are all installed on the same machine:
- Note that **OBS 33.0.3** and **OBS 33.1.0-beta1** share the `--user` Flatpak extension `com.obsproject.Studio.Plugin.InputSwitcher` (do **not** copy a second `.so` into `~/.config/obs331-beta-config/obs-studio/plugins/`).
- Launch **OBS 33.1.0-beta1**, **OBS 33.0.3**, or **OBS 32.2.2** with isolated `XDG_CONFIG_HOME` / `XDG_DATA_HOME` / `XDG_CACHE_HOME`:
  ```bash
  # Example: OBS 33.0 (--user stable) — swap com.obsproject.Studio//beta for 33.1-beta
  flatpak run --user --filesystem=/tmp/obs33-test:create --command=sh com.obsproject.Studio \
    -c 'XDG_CONFIG_HOME=/tmp/obs33-test/config XDG_DATA_HOME=/tmp/obs33-test/data XDG_CACHE_HOME=/tmp/obs33-test/cache exec /app/bin/obs'

  # Example: OBS 32.2.2 (--system stable)
  flatpak run --system com.obsproject.Studio
  ```
- For headless/automated smoke testing, use `./scripts/smoke_test_obs.sh --obs 33-beta` (or `./scripts/run_tests.sh --smoke`).

> **Note for Zorin OS / Ubuntu Flatpak 26.08 users (`fontconfig 2.18.3`):** Upstream `fontconfig 2.18.3` in Freedesktop Platform `26.08` can crash in `FcCharSetFindLeafForward` when indexing host `.woff`/`.woff2` web fonts (such as `OpenDyslexic-Bold.woff`). `install-linux.sh` automatically deploys `99-reject-woff.conf` into the Flatpak `fontconfig/conf.d/` directory so Qt6 resolves UI glyphs cleanly to system TTF/OTF fonts (`DejaVuSans.ttf`).

## 4. End-User Installation & Uninstallation

```bash
# Auto-detects OBS Flatpak (--user/--system) and native OBS (32.0+),
# picks matching OBS 32 vs OBS 33/34 package, and optionally cleans legacy copies:
./install-linux.sh

# Non-interactive preview / options:
./install-linux.sh --dry-run
./install-linux.sh --all -y

# Clean uninstall:
./uninstall-linux.sh
```

## 5. Building & Packaging for Windows x64 (OBS 32–34)

### A. 100% Local Cross-Compile on Linux (Recommended — Docker + `clang-cl` + `xwin` + Wine/Inno Setup)
Builds **both** OBS 33 (`33.0.3` ABI) and OBS 32 (`32.2.2` ABI) `obs-inputswitcher.dll` binaries with full MSVC ABI compatibility, creates Portable `.zip`s, and packages `InputSwitcher-1.0.0-Windows-x64-Setup.exe` directly into `dist/` without needing Visual Studio inside the Windows VM:

```bash
./packaging/windows/build-windows-cross.sh
```

Generates in `dist/`:
- `dist/InputSwitcher-1.0.0-Windows-x64-Setup.exe` (via [InputSwitcher.iss](windows/InputSwitcher.iss), auto-detecting OBS version: blocks `< 32.0`, installs OBS 33 flat layout while cleaning legacy `bin\64bit\`, installs `bin\64bit\` on OBS 32, and supports Portable OBS folders)
- `dist/InputSwitcher-1.0.0-Windows-x64-OBS33-Portable.zip`
- `dist/InputSwitcher-1.0.0-Windows-x64-OBS32-Portable.zip`
- `dist/SHA256SUMS-windows.txt`

Toolchain files: [Dockerfile.win64-cross](windows/Dockerfile.win64-cross), [toolchain-clang-cl-xwin.cmake](windows/toolchain-clang-cl-xwin.cmake), [gen-obs-sdk.py](windows/gen-obs-sdk.py), and [qt-wine-tool.py](windows/qt-wine-tool.py).

### B. Native Windows Build & CI (MSVC 2022 / GitHub Actions)
For building natively on Windows (or via [.github/workflows/build-windows.yml](../.github/workflows/build-windows.yml)):

1. **Bootstrap Windows Build & Test Toolchain** (elevated PowerShell):
   ```powershell
   .\packaging\windows\bootstrap-windows-dev.ps1
   ```
   Installs VS 2022 Build Tools (C++), CMake, Ninja, Inno Setup 6, Git, WinFsp (for `virtiofs` share), OBS Studio 33+, `C:\obs-sdk`, and optional `C:\OBS32-Portable`.

2. **Build, Inspect Dependencies & Package**:
   ```powershell
   .\packaging\windows\build-windows.ps1
   ```
   Produces in `build-win64\dist\` (`Portable.zip`, `Setup.exe`, `SHA256SUMS-windows.txt`; set `$env:SIGN_CERT_PFX` and `$env:SIGN_CERT_PASSWORD` for `signtool.exe` code signing).
