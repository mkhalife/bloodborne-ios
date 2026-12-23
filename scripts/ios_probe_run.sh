#!/opt/homebrew/bin/bash
set -euo pipefail

# Automated real-iPhone Wi-Fi test harness for bloodborne-ios.
# Uses the opt-in BB_IOS_TEST=1 block in bloodborne-ios/app/app_main.c.
#
# Usage:
#   scripts/ios_probe_run.sh <name> '<env-json>' [grab_title=0|1]
#
# Example:
#   BB_IOS_DEVICE=... BB_IOS_BUNDLE_ID=... \
#     scripts/ios_probe_run.sh release_cold '{"BB_IOS_TEST":"1","BB_IOS_CLEAR_CACHE":"1"}' 1
#
# Required env vars (keep machine values in CLAUDE.local.md, ignored by git):
#   BB_IOS_DEVICE       Target iPhone UDID
#
# Optional env vars:
#   BB_IOS_BUNDLE_ID    Signed app bundle identifier (default org.bloodborne-native.ios)
#   BB_PROBE_OUT_DIR    Directory where run logs and PNGs are written (default: out/probes)
#   BB_TEST_TITLE       Banner title shown on screen
#   BB_TEST_DETAIL      Banner detail shown on screen
#   KEEP_ALIVE=1        Leave the app running at the end to keep the screen awake between runs

# shellcheck source=lib_ios.sh
source "$(dirname "$0")/lib_ios.sh"
ios_init_env
OUT_BASE="${BB_PROBE_OUT_DIR:-$REPO/out/probes}"

NAME="${1:?usage: $0 <name> '<env-json>' [grab_title=0|1]}"
ENV_JSON="${2:?usage: $0 <name> '<env-json>' [grab_title=0|1]}"
GRAB_TITLE="${3:-0}"

# Always pass explicit test switches, English language, and an on-screen test banner unless caller overrides them.
ENV_JSON="$(python3 - "$ENV_JSON" "$NAME" "${BB_TEST_TITLE:-iOS probe: $NAME}" "${BB_TEST_DETAIL:-Automated Wi-Fi probe (English, BB_IOS_TEST=1)}" <<'PY'
import json, sys
env = json.loads(sys.argv[1])
env.setdefault("BB_IOS_TEST", "1")
env.setdefault("BB_IOS_CLEAR_CACHE", "0")
env.setdefault("BB_LANGUAGE", "1")
env.setdefault("BB_UI_LANGUAGE", "en")
env.setdefault("BB_TEST_TITLE", sys.argv[3])
env.setdefault("BB_TEST_DETAIL", sys.argv[4])
print(json.dumps(env))
PY
)"

RUN_DIR="$OUT_BASE/ios_probe_$NAME"
mkdir -p "$RUN_DIR/grab"
LOG="$RUN_DIR/console.log"
rm -f "$LOG" "$RUN_DIR/grab"/* "$RUN_DIR/bb-ios.log"

echo "=== [$NAME] Launching with env: $ENV_JSON ==="
pkill -f "devicectl device process launch --device $UDID" 2>/dev/null || true

(xcrun devicectl device process launch \
    --device "$UDID" \
    --terminate-existing --console \
    --environment-variables "$ENV_JSON" \
    "$APP" -- --play \
    > "$LOG" 2>&1 &)

# Wait up to 90s for first Frame stats (title screen ready)
echo "[$NAME] Waiting for title screen (Frame stats)..."
ios_wait_for_frame_stats "$LOG" "$NAME" 90 3 || {
    rc=$?
    if [[ ${KEEP_ALIVE:-0} != "1" ]]; then ios_terminate_app; fi
    exit "$rc"
}

TMP_TRIG="$RUN_DIR/grab.trigger"

grab_frame() {
    local tag="$1"
    if ios_grab_frame "$RUN_DIR" "$LOG" "$tag" "$TMP_TRIG" 0; then
        echo "$IOS_LAST_PNG"
        echo "[$NAME] Grabbed $tag -> $IOS_LAST_PNG (frame=$IOS_LAST_FRAME)"
    else
        echo "[$NAME] WARNING: No .raw file found for $tag (before=$IOS_LAST_BEFORE after=$IOS_LAST_AFTER)"
    fi
}

if [[ "$GRAB_TITLE" == "1" ]]; then
    sleep 2
    grab_frame "title"
fi

# Press Cross until in-game (draws/frame > 300)
echo "[$NAME] Pressing Cross to enter gameplay..."
in_game=0
end=$((SECONDS + 90))
attempt=0
while (( SECONDS < end )); do
    attempt=$((attempt + 1))
    BB_IOS_DEVICE="$UDID" BB_IOS_APP="$APP" /opt/homebrew/bin/bash "$REPO/scripts/press.sh" cross 0.3 || true
    sleep 5
    last_fs=$(grep -a "Frame stats:" "$LOG" | tail -n 1 || true)
    draws=$(echo "$last_fs" | grep -oE '[0-9]+ draws/frame' | awk '{print $1}' || echo "0")
    echo "[$NAME] attempt $attempt: draws=${draws:-0} | $last_fs"
    if [[ "${draws:-0}" -gt 300 ]]; then
        in_game=1
        break
    fi
    if grep -aq "terminated" "$LOG" 2>/dev/null; then
        echo "[$NAME] App terminated during load!"
        break
    fi
done

if (( in_game == 1 )); then
    echo "[$NAME] In-game! Waiting 6s to settle..."
    sleep 6
    grab_frame "gameplay_1"
    echo "[$NAME] Collecting steady-state Frame stats (18s)..."
    sleep 18
    grab_frame "gameplay_2"
else
    echo "[$NAME] Did not reach in-game (draws>300). Grabbing current screen anyway..."
    grab_frame "fallback"
fi

if [[ "${KEEP_ALIVE:-0}" != "1" ]]; then
    echo "[$NAME] Terminating app..."
    ios_terminate_app
else
    echo "[$NAME] KEEP_ALIVE=1: leaving app running to keep screen awake."
fi

ios_pull_log "$RUN_DIR/bb-ios.log"

echo "=== [$NAME] Summary ==="
grep -aE "iOS test:|Metal binary archive:|cleared |Frame stats:|Metal shadow:|Memory: Metal |terminated|Host fault|Assertion" "$RUN_DIR/bb-ios.log" 2>/dev/null | tail -n 40 || true
echo "=== [$NAME] PNGs ==="
ls -lh "$RUN_DIR"/*.png 2>/dev/null || echo "(none)"
