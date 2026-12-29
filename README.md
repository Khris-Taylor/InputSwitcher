<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-horizontal-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/logo-horizontal-light.svg" />
  <img alt="InputSwitcher for OBS Studio" src="docs/assets/logo-horizontal-dark.svg" width="480" />
</picture>

### Input-Centered Broadcast Production Switcher for OBS Studio 32.0+

Turn OBS Studio into a fast, live-production **Preview/Program switcher** with live input cards, native **Vertical PGM (`9:16`)**, 4 independent Downstream Keyers, multi-layer compositing, 6-bus physical audio routing (with native OBS 33.1+ ASIO output), up to 16 dynamic video/SRT/NDI outputs with **Clean Feed**, integrated **16:9 + 9:16 RTMP multistreaming**, chained automation triggers, bidirectional MIDI controller feedback, and real-time **GPU telemetry** — **100% reversible back to Classic OBS Mode at any time**.

[![Version](https://img.shields.io/badge/Version-1.0.0-2ecc71?style=flat-square)](https://github.com/Khris-Taylor/InputSwitcher/releases)
[![OBS Studio](https://img.shields.io/badge/OBS%20Studio-32.0%2B%20%7C%2033%2F34-302E31?style=flat-square&logo=obsstudio)](https://obsproject.com/)
[![Platforms](https://img.shields.io/badge/Platforms-Linux%20%28Wayland%2FX11%2FFlatpak%29%20%7C%20Windows%20x64-0f172a?style=flat-square)](#compatibility)
[![Languages](https://img.shields.io/badge/i18n-EN--US%20%7C%20PT--BR-38bdf8?style=flat-square)](#11-localization--themes)
[![License](https://img.shields.io/badge/License-GPL--2.0-e53935?style=flat-square)](LICENSE)

[Website](https://inputswitcher.app) ·
[Manual / Docs](https://inputswitcher.app/docs/) ·
[Why InputSwitcher?](#why-inputswitcher) ·
[Features](#core-features) ·
[Free vs. Pro](#trial--licensing-free-vs-pro) ·
[Compatibility](#compatibility) ·
[Installation](#installation) ·
[Building](#building-from-source) ·
[QA & Security](#development--quality-assurance) ·
[License](#support--license)

<p><img src="docs/assets/screenshot-main.webp" alt="InputSwitcher for OBS Studio — Preview/Program, Vertical PGM 9:16, Input Grid & 6-Bus Audio Mixer" width="100%" /></p>

</div>

---

## Why InputSwitcher?

Standard OBS Studio is built around stacked **Scene Lists + Source Trees**, which makes rapid live switching, multi-bus audio routing, auxiliary video/SRT feeds, and physical hardware control cumbersome during live broadcasts. **InputSwitcher** (`obs-inputswitcher`, plugin ID `com.inputswitcher.obs`) is a native C++20/Qt6 plugin that restructures the workspace into an **Input-Centered Production Environment** directly inside OBS without altering or breaking your existing scenes.

> **100% Reversible Workflow:** Switch between **InputSwitcher Mode** and **Classic OBS Mode** in one click from the bottom bar or `Tools` menu. Your scene collection, sources, and OBS settings remain completely intact.

### InputSwitcher vs. Classic OBS Studio

| Capability | Classic OBS Studio | InputSwitcher (`v1.0.0`) |
|---|---|---|
| **Switching Surface** | Text list of scenes & nested source trees | **Visual Input Grid** with live GPU thumbnails (`70%–160%` zoom), categories, tag colors, drag-and-drop reordering, compact vertical card collapse, **tabbed floating panel grouping** (with Wayland resize borders), and **third-party OBS dock preservation** |
| **Preview / Program & Transitions** | Basic Studio Mode with `Transition` button & slider | **Dedicated Center Panel** (`CUT`, `FADE`, animated GPU **`MERGE`** across shared layers, **dynamic per-transition buttons** for `Slide`/`Swipe`/`Stinger`/`Luma Wipe`/plugins with individual config & `+ Transition`, interactive **`T-Bar`**, duration spinbox, and **`FTB`** Fade to Black) |
| **Preview Framing & Adjustments** | Right-click menu inside Studio Mode canvas (unclear active layer in busy scenes) | Dedicated **Preview Selection & Transform Bar** (`PVW: <Input>` badge, top-to-bottom `[L1]..[L10]` dropdown picking hidden layers, `👁` / `🔒` toggles, classic **Transform / Order / Properties / Filters / Interact**, plus **Scale Filtering, Blending Mode, Show/Hide Transitions & Filter Copy/Paste**) |
| **Downstream Keyers (DSK)** | Requires plugins or manual global source hacks | **4 native DSK slots (`1..4`)** above Program with independent `Cut`/`Fade` per card |
| **Multi-Layer Compositing** | Manual scene item math per scene | **MultiView / Layer Editor (`1..10`)** per Input with 1-click PiP/Split templates, real-time crop/transform sliders, sub-layer audio rules, and an **All Scene Sources** tab |
| **Playlists & Playout** | `VLC` / `Media Source` lacks mixed-type controls & item UI | **Mixed Video + Audio + Image Playlists** with per-item duration, `Cut`/`Fade` crossfade, `Autoplay`, `Auto-advance`, `Loop`, and PGM exit stop/restart |
| **Audio Mixer & Bus Routing** | Single monitoring bus; no native `A/B/C/D/E` hardware routing | **Vertical Mixer with 6 Buses (`M, A, B, C, D, E`)**, responsive multi-row fader stacking, Drag & Drop reordering, resizable Inputs/Outputs splitter, native **OBS Audio Filters (`⚙`) on Channels & Output Buses** (with Copy/Paste, Mono, Sync Offset & Pan), lock-free physical routing (**PipeWire/PulseAudio**, **WASAPI**, and native **OBS 33.1+ ASIO Output**), continuous off-air router, true **`Solo` (AFL)** vs **`MON` (PFL)**, `AFV`, sub-bus summing (`A..E → M`), and **Auto-Ducking** |
| **Video & Network Outputs** | 1 Fullscreen/Window Projector per click; 1 Virtual Cam | **Up to 16 configurable outputs + Dedicated Virtual Camera** (`Program + selective DSK`, `Preview`, `MultiView`, `Vertical 9:16` with **Clean Feed**, `Specific Input` → Fullscreen, Window, **DeckLink/AJA**, **NDI**, or native **SRT** `Listener`/`Caller`/`Rendezvous`) |
| **Multistreaming (RTMP/RTMPS)** | Single RTMP stream target | **Unified `Stream` Button** managing editable OBS Main Stream + up to **8 RTMP/RTMPS targets** (`16:9` or `9:16` with separate H/V shared pools), 3 encoder modes, live total upload meter, and native OBS encoder properties |
| **Vertical PGM (`9:16`)** | Separate plugin or second OBS instance | **Native Private `9:16` Canvas** (zero audio double-mix, zero cost when hidden), dockable/tab-groupable or preview-only UI, **OBS-style Edit Mode** (Main + DSK `1..4` + Overlay `9:16` with snap, scroll zoom `0.25x–3.0x` & `Alt+edge` crop), safe zone guides (`Reels`/`TikTok`/`Shorts` + `3×3 Grid`), per-Input overrides / alternate `9:16` scene, **1:1 native portrait bypass**, **Vertical Recording & Clean Feed**, **9:16 Multistream**, **Video Output 9:16**, and **Shortcuts/MIDI/Triggers** |
| **Automation, Control & Telemetry** | Basic linear Hotkeys; CPU/FPS only on status bar | **Chained `AND`/`OR` Triggers** (PGM/PVW/media/cue/audio dB/vertical events, delays, loop guard), **Global/Project Shortcut Matrix**, **Bidirectional MIDI** (`CC`/14-bit `Pitch Bend`/LED tally feedback), and **real-time GPU/NVENC/VRAM telemetry** on OBS's native status bar |

---

## Core Features

### 1. Input-Centered Switcher & Live Preview Selection Bar
- **Live Video Thumbnail Grid:** Every OBS Scene/Input renders in a visual card with live tally borders (`Green = Preview`, `Red = Program`), real-time VU meter, playhead scrubber/countdown on controllable media, `Cut`/`Fade`/Mute/`AFV`/`Solo`/`MON`/`DSK 1..4` action buttons, dynamic **Categories** filter bar, **Tag Colors**, manual **Drag & Drop** ordering, **Duplicate Input**, **Virtual Inputs** (alternate crop/layer variants without duplicating media), quick card context actions (**Copy/Paste Filters**, **Browser Cache Refresh**, **Source Screenshot**, **Windowed Projector**), and proportional card zoom (`70%–160%`, presets `S/M/L`, `Ctrl+Scroll`, plus a `60px` collapsed vertical strip mode).
- **Preview Selection & Transform Bar (`PreviewSelectionBar`):** Attached directly beneath the **Preview (PVW)** monitor in Switcher Mode:
  - Displays the active `PVW: <Input>` badge and a stacked **`Selected:`** dropdown listing `<Input> (Main)` plus layers `[L1]..[L10]` so you can pick layers hidden behind others or multi-select layers cleanly.
  - One-click **`👁` (Visibility)** and **`🔒` (Lock)** buttons plus a full **`Adjustments ▾`** popup menu bringing classic OBS **Transform** (`Edit Transform`, `Copy/Paste Transform` across different Inputs, `Reset`, `Rotate 90° CW/CCW/180°`, `Flip H/V`, `Fit/Stretch/Center Screen/V/H`), **Order** (`Up/Down/Top/Bottom`), **Scale Filtering**, **Blending Mode**, **Show/Hide Transitions**, **Copy/Paste Filters**, and native **`Properties` / `Filters` / `Interact`** directly to Switcher Mode.
- **Flexible Workspace & Quick Controls:** Detachable panels can be **grouped as tabs inside a single floating window** (with crisp resize cursors/edges on Wayland, X11, and Windows), **third-party OBS docks** remain visible in Switcher Mode, the **Record** button right-click menu provides **Pause** (with frozen timer & amber indicator), **Split File**, **Chapter Markers**, **Screenshot**, and a shortcut to **Recording Settings**, the **Replay Buffer** button offers a Start/Save/Stop context menu, and right-clicking **Settings** opens an **OBS Quick Menu** (Scene Collections, Profiles, Save, Screenshot, Windowed Multiview, and Telemetry/Stats dialog).

### 2. Transitions, Downstream Keyers (`DSK 1..4`) & MultiView Layers (`1..10`)
- **Center Transition Panel:** `CUT`, `FADE` (always runs Fade while preserving T-Bar selection), **`MERGE`** (animated GPU interpolation between inputs sharing common sources/layers for seamless camera-to-PiP transitions), **dynamic per-transition buttons** created automatically for every configurable OBS transition (`Slide`, `Swipe`, `Stinger`, `Luma Wipe`, `Fade to Color`, third-party plugins) with individual **`⚙`** config menus (*Properties*, *Use in T-Bar*, *Remove*) and a **`+ Transition`** button, smooth hardware-friendly **`T-Bar`**, configurable duration (`ms`), and **`FTB` (Fade to Black)**.
- **4 Independent DSK Channels (`1..4`):** Overlay lower thirds, bugs, clocks, or scoreboards on top of Program across all transitions, assignable directly from any Input Card, Shortcuts, MIDI, or Triggers.
- **Per-Input Layer Editor (`1..10`):** Turn any Input into a 10-layer MultiView composition with 1-click split/PiP presets, per-layer crop/position/scale sliders, independent sub-layer audio policy, Scale/Blend/Show-Hide Transition controls, and an **All Scene Sources** tab for inspecting every item inside the scene.

### 3. Broadcast Playlists
- Build mixed-media playlists combining **Video, Audio, and Images** inside a single Input.
- Configure individual display durations for images, **`Cut` or `Fade`** transitions between items, **Autoplay**, **Auto-advance**, **Loop**, **Stop on Program Exit**, **Restart on Program Exit**, item enable/disable toggles, and real-time progress/countdown feedback on both the Input Card and Dockable Playlist Editor.

### 4. Vertical Audio Mixer, 6 Buses (`M, A, B, C, D, E`) & Physical Audio Routing
- **6 Independent Stereo Buses:** Main Mix **`M`** (feeds OBS recording/stream Track 1) + Auxiliary Buses **`A, B, C, D, E`** (OBS Tracks `2..6`) + sub-bus summing (`A..E → M`).
- **Ergonomic Mixer Layout & Native Filters:** Responsive multi-row fader stacking with clamped min/max height, **Drag & Drop fader reordering**, a **resizable Inputs / Outputs splitter** (persisted width), and per-channel / per-bus **`⚙` menus** providing **native OBS Audio Filters** (including on output Buses `M..E` via `inputswitcher_bus_fx_host`), **Copy/Paste Filters**, **Downmix to Mono**, **Sync Offset (ms)**, and **Stereo Balance/Pan**.
- **Lock-Free SPSC Physical Output Router & ASIO (`OBS 33.1+`):** Route each Bus (`M..E`) to any physical audio device via **PipeWire/PulseAudio** on Linux or **WASAPI** on Windows, plus **native OBS 33.1+ ASIO Output** (`asio_output`, automatically displayed only when ASIO drivers are installed — zero proprietary Steinberg SDK required) and parallel mirror routing for Video Outputs (e.g., sending Bus audio straight to an HDMI/TV display without polluting mixer output settings).
- **True Broadcast Monitoring (`Solo` vs `MON`):**
  - **`Solo` (AFL):** Exclusive post-fader listening (follows fader & mute) across Channels and Buses.
  - **`MON` (PFL):** Additive pre-fader listening (bypasses fader & mute) with live **`PFL:`** peak readout in the VU meter.
- **Continuous Off-Air Audio Router & `AFV`:** Keeps non-AFV channels seamlessly active inside and outside Program on internal output channels (`31`/`32`) with zero transition glitches, while `AFV` follows Program tally automatically.
- **Auto-Ducking:** Side-chain any channel or microphone to automatically duck selected music/VT channels or buses with smooth fader synchronization.

### 5. Dynamic Video & Network Outputs (`1..16` + Dedicated Virtual Camera)
Configure up to **16 simultaneous video outputs** plus a **Dedicated Virtual Camera** slot:
- **Feed Sources:** `Program + selective DSK 1..4` toggles, `Preview (PVW)`, `MultiView` (live grid), **`Vertical PGM (9:16)`** (with selective Clean Feed for `DSK 1..4` + `Overlay` and automatic `9:16` auxiliary window sizing), or `Specific Input`.
- **Targets:**
  - **Fullscreen Display** (multi-monitor aware on Windows, Wayland, and X11) & **Auxiliary Window**.
  - **Hardware / Capture & Playback Cards** (Blackmagic DeckLink, AJA).
  - **NDI** output discovery & clean routing (compatible with DistroAV).
  - **Native SRT** (`Listener`, `Caller`, `Rendezvous`) with configurable port, AES **Passphrase**, **Stream ID**, per-output Audio Bus (`M..E`), resilient silent re-listen recovery, and **native OBS Encoder Properties**.

### 6. Unified Stream & Multistream (RTMP / RTMPS)
- **Single `Stream` Control Bar Button:** Left-click opens the unified **Stream & Multistream** hub with an editable card for **OBS Main Stream** alongside up to **8 additional RTMP/RTMPS targets** (each selectable as **`16:9` horizontal** or **`9:16` vertical**), live aggregate upload bitrate meter, quick destination duplication, and platform presets (*YouTube, Twitch, Facebook, Instagram, Kick, Custom*). Right-click opens a fast Start/Stop context menu.
- **3 Explicit Encoder Modes per Target:**
  1. **Shared Encoder:** Runs separate **Horizontal (`16:9`)** and **Vertical (`9:16`)** shared multistream pool encoders shared across multiple targets with no extra GPU load per target (reusable by Vertical Recording).
  2. **Copy from Main Stream:** Reuses the primary OBS Main Stream encoder directly.
  3. **Custom / Dedicated:** Independent resolution/encoder/bitrate/keyframe settings, **per-target Audio Bus (`M..E`)**, and full access to **native OBS Advanced Encoder Properties** (`NVENC`, `x264`, `HEVC`, `AV1`, etc.).
- **Strict Secret Hygiene:** Stream Keys and SRT Passphrases are stored exclusively in local `QSettings` and are **never** written to OBS logs or exported scene collections.

### 7. Chained Conditional Triggers (`AND` / `OR`)
- Visual 4-section rule editor (`When` → `Do` → `Timing/Count` → `Conditions`) with 1-line color-coded rule cards, drag-and-drop reordering, loop detection guard, execution limits (`1x`, `Nx`, `∞`), and a live execution log.
- **Events:** `OnProgramIn`, `OnProgramOut`, `OnPreviewIn`, `OnTransitionStart`, `OnMediaEnded` (per-playlist item), `OnMediaTimeRemaining`, Cue Points, `OnProgramDuration`, and `OnAudioAboveDb` / `OnAudioBelowDb`.
- **Actions & Conditions:** Control Inputs, DSKs, Audio Channels/Buses, Playlists (smart-filtered to playlist inputs), Recording/Streaming/Multistream, Video Outputs, and **Vertical PGM (`9:16`)** (recording, overlay, framing, and source mode) — gated by chained **`AND` / `OR` conditional blocks** (including Vertical recording/overlay state conditions) and optional delays (`Cancel if leaving PGM`).

### 8. Shortcuts Matrix & Bidirectional MIDI Control
- **Keyboard Matrix:** Scoped **Global** (persists across all projects) and **Project** (saved per OBS Scene Collection, overriding Global automatically), with ABNT2/`Shift+1..9` key normalization, reserved OS shortcut guards, 1-click presets, press-to-locate search, and **dynamic `Custom Transition` shortcuts (`PVW → PGM`)** that appear automatically when transitions are added, track renames, and auto-delete when transitions are removed.
- **Native MIDI Engine (ALSA Sequencer on Linux · WinMM on Windows):**
  - Multi-controller hotplug support, **`MIDI Learn`** differentiating `Note On`/`Note Off` and `CC` edges, **7-bit `CC`** and **14-bit `Pitch Bend`** continuous control for Audio Faders, Transition Duration, and **`T-Bar`** (`Absolute`, `Soft Takeover / Pickup`, and `Relative` encoders).
  - **Bidirectional LED Feedback:** Per-rule state palettes (`PVW Only`, `PGM Only`, `Combined`, presets for Akai APC Mini, Launchpad, Generic, Mono+Blink, or Custom) plus automatic LED shutoff on OBS exit.

### 9. Vertical PGM (`9:16`)
- **Private Native Vertical Canvas (`obs_canvas_t`):** Separate layers (`0` = clean stage, `1..4` = Vertical DSKs 1–4, `5` = independent Overlay `9:16`), zero duplicate audio (`MIX_AUDIO` disabled), on-demand video consumer refcounting, Follows Program or a Fixed Input (`CropFill`, `FitBlur`, `FitSolid`, zoom `0.25x–3.0x`), per-Input framing overrides and Alternate `9:16` Scenes, **DSKs 1–4** sync (mirror horizontal or linked `9:16` input), and **automatic 1:1 native portrait bypass** for single-source portrait inputs (no `16:9` downscale/upscale loss).
- **Dockable / Preview-Only UI & Safe Zone Guides:** Slim hideable header and controls, hover-only `⋮` menu in Preview-Only Mode, full-frame `9:16` border + centerlines, symmetrical **`3×3 Grid`**, and labeled **`Reels` / `TikTok` / `Shorts`** safe zones.
- **OBS-Style Interactive Edit Mode (`✎`):** Safely locked off by default during live; click to select Main Video, DSK `1..4`, or Overlay `9:16` with magnetic snap (`Ctrl` disables), proportional corner/scroll resize, **`Alt + edge` crop** (green dashed edges), arrow-key nudging, `Esc` deselect, and double-click transform reset.
- **Vertical Recording, Multistream, Video Outputs & Clean Feed:** Dedicated or shared-pool vertical recording (`Hybrid MP4` / `MKV` / `MP4`, Bus `M..E`, optional sync with OBS recording, and **per-layer Clean Feed** excluding chosen DSKs/Overlay), **9:16 Multistream** destinations with a separate **Vertical Shared Pool**, **`PGM Vertical (9:16)`** in Video Outputs (auto-sized `9:16` window + per-output Clean Feed), and full **Shortcuts / MIDI LED / Triggers** automation.

### 10. Real-Time GPU Telemetry
- Zero-dependency dynamic-load `GpuMonitor` supporting **NVIDIA NVML** (`libnvidia-ml.so.1` / `nvml.dll`), **Linux AMD/DRM sysfs**, and **Windows PDH** fallback.
- Permanent clickable **GPU %** indicator embedded directly in **OBS Studio's native bottom status bar** next to CPU/FPS (active in both Switcher and Classic modes, rich tooltip with GPU/NVENC/VRAM/FPS/CPU/RAM, alert highlight at `≥ 90%`, opens the Telemetry & Stats dialog on click).

### 11. Localization & Themes
- Full **`en-US`** and **`pt-BR`** interface (`1,588` keys in strict 1:1 parity).
- Native adaptation to **Light & Dark OBS themes**, preserving crisp broadcast tally, VU, DSK, LIVE, and REC indicators.

---

## Trial & Licensing (Free vs. Pro)

InputSwitcher includes a **14-day full-featured offline trial** on first run — no account or internet connection required.

When the 14-day trial ends, **saved configurations are never deleted**, active streams/recordings are **never interrupted** (live-broadcast grace period keeps all Pro features unlocked until the live session stops), and core broadcast features remain **Free Forever**:

| Feature / Quota | Free Forever (Post-Trial) | Pro (`Single Machine` or `Portable`) |
|---|---|---|
| **Switcher Grid, Cut/Fade/Merge/T-Bar/FTB & Preview Bar** | **Unlimited** | **Unlimited** |
| **Keyboard Shortcuts Matrix (Global & Project)** | **Unlimited** | **Unlimited** |
| **Virtual Camera** | **Free** | **Free + up to 16 outputs** |
| **Downstream Keyers (DSK)** | **2** slots (`DSK 1–2`) | **4** slots (`DSK 1–4`) |
| **Playlists** | **1** Playlist Input | **Unlimited** Playlists |
| **Audio Mixer Buses** | **2** Buses (`M + A`) | **6** Buses (`M, A, B, C, D, E`) |
| **Multistream (RTMP/RTMPS)** | **Main Stream + 1** target (`H` or `V`, `2` total) | **Main Stream + 8** targets (`H` or `V`, `9` total) |
| **Vertical PGM (`9:16`)** | **Preview, Framing, Safe Zones & DSK 1–2** | **Vertical Recording, Overlay 9:16, DSK 3–4, Per-Input Overrides & Clean Feed** |
| **Configurable Video Outputs** | **2** (`Window` / `Fullscreen` + free Virtual Cam) | **16** (`Window`, `Fullscreen`, **`SRT`**, **`NDI`**, **`Hardware`** + Clean Feed) |
| **Automation Triggers** | **3** simple rules (no `AND`/`OR` conditionals) | **Unlimited** rules + **`AND`/`OR` conditional blocks** |
| **MIDI Controllers (`MIDI Learn`, `CC`/`PitchBend`, LEDs)** | Locked | **Full Bidirectional MIDI + LED Feedback** |

- **100% Offline Verification:** Uses RFC 8032 **Ed25519** cryptography ([Monocypher](src/third_party/monocypher/LICENCE.md)) with zero telemetry or phone-home servers.
- **Format-Surviving Hardware ID (`Single Machine`):** Binds to immutable physical hardware anchors (SMBIOS motherboard UUID/serial, permanent PCI NIC MAC EEPROM, and internal NVMe/SATA disk serials) instead of OS reinstall IDs — keeping your license valid after formatting Windows/Linux or updating BIOS/storage, and includes **1 self-service PC transfer** via the recovery portal (`https://api.inputswitcher.app/recuperar`).
- **Portable License (`Portable`):** Machine-independent nominal license for moving seamlessly across workstations.

> **Open Source & Sustainable Development:** InputSwitcher is **100% open source under the GNU GPL v2.0** — the full source code is publicly available for transparency, security auditing, and community contributions. Purchasing an affordable offline **Pro** license directly funds ongoing development, multi-platform QA, and official pre-built installers for Linux and Windows.

---

## Compatibility

| Platform | OBS Studio 32.x | OBS Studio 33 / 34 |
|---|---|---|
| **Linux (Flatpak)** | `obs-inputswitcher-*-flatpak-obs32-x86_64.flatpak` | `obs-inputswitcher-*-flatpak-obs33-x86_64.flatpak` |
| **Linux (Ubuntu 24.04 Native)** | `.deb` / `.tar.gz` (`obs-studio >= 32.0, << 33.0~`) | Build from source (`system-v33` layout) |
| **Windows x64** | `Setup.exe` / `OBS32-Portable.zip` | `Setup.exe` / `OBS33-Portable.zip` |

---

## Installation

Download the latest release package for your platform from **[Releases](https://github.com/Khris-Taylor/InputSwitcher/releases)**:

- **Windows x64:** Run `InputSwitcher-*-Windows-x64-Setup.exe` (automatically detects OBS 32 vs OBS 33+ and supports Portable OBS folders), or extract `OBS33-Portable.zip` / `OBS32-Portable.zip` directly into your OBS plugins directory.
- **Linux (All Distros / Flatpak / Ubuntu):** Extract `InputSwitcher-*-Linux-x86_64.tar.gz` and run `./install-linux.sh` (auto-detects `--user` / `--system` Flatpak OBS 32/33+ and native OBS installations; run `./uninstall-linux.sh` to remove cleanly).

---

## Building from Source

See [packaging/README.md](packaging/README.md) for all CMake presets, Docker cross-compilation (Linux → Windows x64), Flatpak extension packaging, and `.deb` generation.

```bash
# Build Linux Flatpak Extensions (OBS 33 & OBS 32)
./packaging/flatpak/build-flatpak-extension.sh --target all

# Build Ubuntu 24.04 native .deb & .tar.gz via Docker
./packaging/linux/build-native-packages.sh

# Build unified Linux release bundle (.tar.gz + installer + SHA256SUMS)
./packaging/linux/build-release-bundle.sh

# Cross-compile Windows x64 (OBS 33 & OBS 32 DLLs + Portable ZIPs + Setup.exe) on Linux
./packaging/windows/build-windows-cross.sh
```

---

## Development & Quality Assurance

This project was engineered using **AI-assisted development tools under continuous human direction, code review, and real-world validation**. Every release candidate undergoes:

- **Static & Security Auditing (`scripts/audit_static.py`):** 1:1 localization parity (`1,588 / 1,588` keys in `en-US` / `pt-BR`), placeholder and QSS `.arg()` validation across all UI sources, hardened compiler/linker flags (`RELRO`, `BIND_NOW`, `_FORTIFY_SOURCE=2`, `-fstack-protector-strong`, `--check-elf`), C-ABI exception shields, zero `Qt::UniqueConnection` lambdas, and strict secret-hygiene scans ensuring stream keys and SRT passphrases never leak into logs or scene collections.
- **4-Layer Automated Test Suite (`scripts/run_tests.sh`):**
  1. Static/i18n/QSS/ELF audit (`scripts/audit_static.py`).
  2. CTest C++20 unit tests (`tests/test_core_unit.cpp` covering validation, `GpuMonitor`, Ed25519/`LicenseGate`, Clean Feed & aspect math) + headless Qt 6 offscreen UI tests (`tests/test_ui_headless.cpp` failing on any Qt warning).
  3. Isolated OBS smoke test (`scripts/smoke_test_obs.sh`) verifying load, unload, `0` CSS warnings, and `Number of memory leaks: 0`.
  4. Full 8-block E2E stress battery (`scripts/stress_test_auto.py`) covering rapid transitions, 6-track Bus `M..E` MKV recording, **Vertical `9:16` Clean Feed MKV**, SRT cycles, dual horizontal + vertical RTMP live streaming, and zero leaked secrets.
- **Memory & Concurrency Sanitizers:** C++20 standalone test suites compiled with `AddressSanitizer` and `UndefinedBehaviorSanitizer` (`ASan`/`UBSan`) covering input validation, Ed25519 signature verification, hardware-anchor matching, trial anti-rollback, and lock-free SPSC audio ring buffers.
- **Multi-Platform Validation:** Verified across **OBS Studio 32.x, 33.0.x, and 33.1-beta** on **Linux Wayland, Linux X11, and physical Windows 10 x64** (`NVENC` + `ffprobe` multi-track MKV verification), plus hands-on testing with physical MIDI controllers, multi-monitor DisplayPort/HDMI outputs, audio interfaces, and live streaming platforms.

---

## Support & License

- **Official Website:** [inputswitcher.app](https://inputswitcher.app)
- **Operator Manual (EN / PT-BR):** [inputswitcher.app/docs](https://inputswitcher.app/docs/) — interactive 8-chapter guide with live search (Installation, Switcher, DSK/Layers/Playlists, Vertical PGM `9:16`, 6-Bus Audio Mixer, Video/SRT/NDI & Multistream, Triggers/MIDI, and Offline Licensing)
- **Contact & Licensing Support:** `support@inputswitcher.app`
- **License:** Licensed under the **GNU General Public License v2.0 (GPL-2.0)** — see [LICENSE](LICENSE) for full terms.

<div align="center">
  <img src="docs/assets/logo.svg" alt="InputSwitcher Icon" width="48" />
</div>
