#!/usr/bin/env bash
set -euo pipefail

OBS_TARGET="33-beta"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --obs)
            OBS_TARGET="${2:-}"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $(basename "$0") [--obs 33-beta|33|32]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

case "$OBS_TARGET" in
    33-beta)
        SCOPE="--user"
        APP_REF="com.obsproject.Studio//beta"
        ;;
    33)
        SCOPE="--user"
        APP_REF="com.obsproject.Studio//stable"
        ;;
    32)
        SCOPE="--system"
        APP_REF="com.obsproject.Studio//stable"
        ;;
    *)
        echo "Invalid --obs target: $OBS_TARGET (expected 33-beta, 33, or 32)" >&2
        exit 1
        ;;
esac

if pgrep -x obs >/dev/null; then
    echo "OBS is currently running; close OBS before running smoke test."
    exit 2
fi

TMP_ROOT="$(mktemp -d /tmp/ips-smoke.XXXXXX)"
CFG_DIR="$TMP_ROOT/cfg"
DATA_DIR="$TMP_ROOT/data"
CACHE_DIR="$TMP_ROOT/cache"
LOG_FILE="$TMP_ROOT/obs.log"

cleanup() {
    if pgrep -x obs >/dev/null; then
        pkill -TERM -x obs || true
        for _ in $(seq 1 20); do
            pgrep -x obs >/dev/null || break
            sleep 0.5
        done
    fi
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT

mkdir -p "$CFG_DIR/fontconfig/conf.d" "$CFG_DIR/obs-studio/basic/profiles/Smoke" "$CFG_DIR/obs-studio/.sentinel" "$DATA_DIR" "$CACHE_DIR"

# Avoid upstream fontconfig 2.18.3 crash on host .woff/.woff2 fonts in SDK 26.08.
cat > "$CFG_DIR/fontconfig/conf.d/99-reject-woff.conf" <<'EOF'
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

cat > "$CFG_DIR/obs-studio/global.ini" <<EOF
[General]
MaxLogs=5
FirstRun=true
[Locations]
Configuration=$CFG_DIR
SceneCollections=$CFG_DIR
Profiles=$CFG_DIR
PluginManagerSettings=$CFG_DIR
EOF

cat > "$CFG_DIR/obs-studio/user.ini" <<'EOF'
[General]
ConfirmOnExit=false
FirstRun=true
[Basic]
Profile=Smoke
ProfileDir=Smoke
EOF

cat > "$CFG_DIR/obs-studio/basic/profiles/Smoke/basic.ini" <<'EOF'
[General]
Name=Smoke
EOF

# Simulate default unconfigured OBS native streaming service (key empty).
cat > "$CFG_DIR/obs-studio/basic/profiles/Smoke/service.json" <<'EOF'
{"type":"rtmp_common","settings":{"service":"YouTube - RTMPS","protocol":"RTMPS","server":"rtmps://a.rtmps.youtube.com:443/live2","key":""}}
EOF

# For OBS 32, copy locally installed user plugin into isolated XDG_CONFIG_HOME.
if [[ "$OBS_TARGET" == "32" ]]; then
    SRC_PLUGIN="$HOME/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-inputswitcher"
    if [[ ! -f "$SRC_PLUGIN/bin/64bit/obs-inputswitcher.so" ]]; then
        echo "Missing OBS 32 local dev plugin at $SRC_PLUGIN" >&2
        exit 1
    fi
    mkdir -p "$CFG_DIR/obs-studio/plugins"
    cp -r "$SRC_PLUGIN" "$CFG_DIR/obs-studio/plugins/obs-inputswitcher"
fi

echo "=== Starting OBS smoke test ($OBS_TARGET: $SCOPE $APP_REF) ==="
flatpak run "$SCOPE" \
    --filesystem="$CFG_DIR:create" \
    --filesystem="$DATA_DIR:create" \
    --filesystem="$CACHE_DIR:create" \
    --command=sh \
    "$APP_REF" \
    -c '
      export XDG_CONFIG_HOME="$1"
      export XDG_DATA_HOME="$2"
      export XDG_CACHE_HOME="$3"
      shift 3
      exec /app/bin/obs "$@"
    ' _ "$CFG_DIR" "$DATA_DIR" "$CACHE_DIR" --minimize-to-tray --disable-updater >"$LOG_FILE" 2>&1 &
OBS_LAUNCHER_PID=$!

LOADED=0
for _ in $(seq 1 50); do
    if grep -q "Plugin loaded successfully" "$LOG_FILE" 2>/dev/null; then
        LOADED=1
        break
    fi
    sleep 0.5
done

# Let 1s telemetry timer tick ~3 times (exercises GpuMonitor + QStatusBar widget).
sleep 3

pkill -TERM -x obs || true
for _ in $(seq 1 20); do
    pgrep -x obs >/dev/null || break
    sleep 0.5
done
wait "$OBS_LAUNCHER_PID" || true

FAIL=0
if [[ "$LOADED" -ne 1 ]]; then
    echo "[FAIL] InputSwitcher plugin did not log successful load"
    FAIL=1
else
    echo "[PASS] InputSwitcher plugin loaded"
fi

if ! grep -q "\[InputSwitcher\] Plugin unloaded" "$LOG_FILE"; then
    echo "[FAIL] InputSwitcher plugin did not log clean unload"
    FAIL=1
else
    echo "[PASS] InputSwitcher plugin unloaded"
fi

CSS_WARNS="$(grep -cE "Could not parse stylesheet|Unknown property" "$LOG_FILE" || true)"
if [[ "$CSS_WARNS" -ne 0 ]]; then
    echo "[FAIL] Detected $CSS_WARNS Qt stylesheet warnings:"
    grep -E "Could not parse stylesheet|Unknown property" "$LOG_FILE" || true
    FAIL=1
else
    echo "[PASS] Zero Qt stylesheet warnings"
fi

LEAKS="$(sed -nE 's/.*Number of memory leaks: ([0-9]+).*/\1/p' "$LOG_FILE" | tail -n1)"
if [[ -z "$LEAKS" ]]; then
    echo "[FAIL] Could not find 'Number of memory leaks:' line in OBS log"
    FAIL=1
elif [[ "$LEAKS" -ne 0 ]]; then
    echo "[FAIL] Memory leaks detected: $LEAKS"
    FAIL=1
else
    echo "[PASS] Number of memory leaks: 0"
fi

if [[ "$FAIL" -ne 0 ]]; then
    echo "--- Log excerpt ---"
    grep -iE "inputswitcher|qt|css|leak|error|warn" "$LOG_FILE" | tail -n 50 || true
    exit 1
fi

echo "=== Smoke test ($OBS_TARGET) PASSED ==="
