#!/opt/homebrew/bin/bash
set -euo pipefail

# Interactive Wi-Fi playtest helper for Bloodborne on iPhone.
# Drives the live game via Documents/pad (BB_PAD_FILE), grabs screenshots via
# Documents/grab.trigger, and reads real-time Frame stats from console.log.
#
# Required env vars (keep machine values in CLAUDE.local.md, ignored by git):
#   BB_IOS_DEVICE        Target iPhone UDID
#
# Optional env vars:
#   BB_IOS_BUNDLE_ID     Signed app bundle identifier (default org.bloodborne-native.ios)
#   BB_PLAY_OUT_DIR      Directory where logs and PNGs are written (default: out/probes)
#   BB_TEST_TITLE        Banner title shown on screen
#   BB_TEST_DETAIL       Banner detail shown on screen
#
# Subcommands:
#   start [name]         Launch app with BB_IOS_TEST=1, wait for title Frame stats
#   act "<tokens>" [s]   Hold pad tokens for [s] seconds (default 0.35), then release
#   hold "<tokens>"      Write pad tokens without releasing (for multi-second runs/pans)
#   release              Clear Documents/pad (release all buttons and sticks)
#   grab <tag>           Trigger frame dump, pull PNG, print latest Frame stats
#   stats [n]            Show last [n] (default 25) telemetry lines from console.log
#   stop                 Release pad, terminate app, pull bb-ios.log, print summary

# shellcheck source=lib_ios.sh
source "$(dirname "$0")/lib_ios.sh"
ios_init_env
OUT_BASE="${BB_PLAY_OUT_DIR:-$REPO/out/probes}"
STATE_FILE="$OUT_BASE/.active_play_dir"

put_pad() {
    local tmp
    tmp=$(mktemp)
    printf '%s\n' "$1" > "$tmp"
    xcrun devicectl device copy to --device "$UDID" \
        --domain-type appDataContainer --domain-identifier "$APP" \
        --source "$tmp" --destination Documents/pad >/dev/null 2>&1 || true
    rm -f "$tmp"
}

active_dir() {
    if [[ ! -f "$STATE_FILE" ]]; then
        echo "No active playtest session. Run: $0 start [name]" >&2
        exit 1
    fi
    cat "$STATE_FILE"
}

cmd="${1:-}"
shift || true

case "$cmd" in
    start)
        name="${1:-live}"
        run_dir="$OUT_BASE/play_$name"
        mkdir -p "$run_dir" "$OUT_BASE"
        printf '%s\n' "$run_dir" > "$STATE_FILE"
        log="$run_dir/console.log"
        rm -f "$log" "$run_dir/bb-ios.log" "$run_dir"/*.png "$run_dir"/*.raw
        printf '0\n' > "$run_dir/grab_idx"
        touch "$run_dir/grab.trigger"

        title="${BB_TEST_TITLE:-iOS playtest: $name}"
        detail="${BB_TEST_DETAIL:-Interactive Wi-Fi playtest (English, BB_IOS_TEST=1)}"
        pkill -f "devicectl device process launch --device $UDID" 2>/dev/null || true
        echo "=== [$name] Launching $APP on $UDID ==="
        python3 - "$log" "$UDID" "$APP" "$run_dir/launch.pid" "$title" "$detail" <<'PY'
import json, subprocess, sys
log_path, udid, app, pid_path, title, detail = sys.argv[1:7]
env_json = json.dumps({
    "BB_IOS_TEST": "1",
    "BB_IOS_CLEAR_CACHE": "0",
    "BB_LANGUAGE": "1",
    "BB_UI_LANGUAGE": "en",
    "BB_TEST_TITLE": title,
    "BB_TEST_DETAIL": detail,
})
f = open(log_path, "wb")
p = subprocess.Popen(
    [
        "xcrun", "devicectl", "device", "process", "launch",
        "--device", udid,
        "--terminate-existing", "--console",
        "--environment-variables", env_json,
        app, "--", "--play",
    ],
    stdin=subprocess.DEVNULL,
    stdout=f,
    stderr=subprocess.STDOUT,
    start_new_session=True,
    close_fds=True,
)
with open(pid_path, "w") as pf:
    pf.write(str(p.pid) + "\n")
PY

        ios_wait_for_frame_stats "$log" "$name" 90 4 || {
            rc=$?
            ios_terminate_app
            exit "$rc"
        }
        echo "[$name] Ready! ($run_dir)"
        grep -a "Frame stats:" "$log" | tail -n 1 || true
        ;;

    act)
        tokens="${1:-}"
        dur="${2:-0.35}"
        put_pad "$tokens"
        sleep "$dur"
        put_pad ""
        ;;

    hold)
        tokens="${1:-}"
        put_pad "$tokens"
        ;;

    release)
        put_pad ""
        ;;

    grab)
        tag="${1:-frame}"
        run_dir="$(active_dir)"
        log="$run_dir/console.log"
        if ios_grab_frame "$run_dir" "$log" "$tag" "$run_dir/grab.trigger" 1; then
            echo "PNG: $IOS_LAST_PNG (frame=$IOS_LAST_FRAME, scale=$IOS_LAST_SCALE)"
        else
            echo "WARNING: No .raw file found for $tag (before=$IOS_LAST_BEFORE after=$IOS_LAST_AFTER)"
        fi
        grep -aE "Frame stats:|Metal binary archive:|long |Long " "$log" 2>/dev/null | tail -n 4 || true
        ;;

    stats)
        n="${1:-25}"
        run_dir="$(active_dir)"
        log="$run_dir/console.log"
        grep -aE "Frame stats:|Metal binary archive:|Memory: Metal |long |Long " "$log" 2>/dev/null | tail -n "$n" || true
        ;;

    stop)
        run_dir="$(active_dir)"
        put_pad ""
        ios_terminate_app
        ios_pull_log "$run_dir/bb-ios.log"
        echo "=== Playtest Log Summary ($run_dir/bb-ios.log) ==="
        python3 - "$run_dir/bb-ios.log" <<'PY'
import re, sys
path = sys.argv[1]
try:
    text = open(path, errors="replace").read()
except OSError as e:
    print("Could not read log:", e); sys.exit(0)
pat = re.compile(
    r"Frame stats: ([\d.]+) FPS, worst frame ([\d.]+) ms.*?; "
    r"(\d+) shader/pipeline compiles, ([\d.]+) ms;.*?"
    r"(\d+) draws/frame, idle ([\d.]+)%; "
    r"blocked: recorder ([\d.]+)%, host copies ([\d.]+)%"
)
rows = [(float(m[1]), float(m[2]), int(m[3]), float(m[4]), int(m[5]), float(m[6]), float(m[7]), float(m[8]))
        for m in pat.finditer(text)]
gp = [r for r in rows if r[4] > 300]
print(f"Total Frame stats lines: {len(rows)} (in-game >300 draws: {len(gp)})")
if gp:
    fps = [r[0] for r in gp]
    worst = [r[1] for r in gp]
    draws = [r[4] for r in gp]
    idle = [r[5] for r in gp]
    comp_total = sum(r[2] for r in gp)
    comp_ms = sum(r[3] for r in gp)
    no_comp = [r for r in gp if r[2] == 0]
    hc_max = max(r[7] for r in gp)
    print(f"In-game FPS: min={min(fps):.1f} avg={sum(fps)/len(fps):.1f} max={max(fps):.1f}")
    print(f"In-game draws/frame: min={min(draws)} avg={sum(draws)/len(draws):.0f} max={max(draws)}")
    print(f"In-game GPU idle %: min={min(idle):.1f} avg={sum(idle)/len(idle):.1f} max={max(idle):.1f}")
    print(f"In-game worst frame ms: max={max(worst):.1f} | shader compiles: {comp_total} ({comp_ms:.1f} ms)")
    if no_comp:
        nc_w = [r[1] for r in no_comp]
        nc_f = [r[0] for r in no_comp]
        print(f"Zero-compile samples ({len(no_comp)}): FPS min={min(nc_f):.1f} avg={sum(nc_f)/len(nc_f):.1f} | worst frame max={max(nc_w):.1f} avg={sum(nc_w)/len(nc_w):.1f} ms")
    print(f"Max blocked host copies: {hc_max:.1f}%")
mem = re.findall(r"Memory: Metal (\d+) MiB allocated of a (\d+) MiB", text)
if mem:
    peak = max(int(a) for a, _ in mem)
    print(f"Peak Metal allocated: {peak} / {mem[-1][1]} MiB")
for line in text.splitlines():
    if "Metal binary archive:" in line or "Mods:" in line:
        print("  " + line)
PY
        ;;

    *)
        echo "Usage: $0 {start [name]|act \"<tokens>\" [s]|hold \"<tokens>\"|release|grab <tag>|stats [n]|stop}" >&2
        exit 1
        ;;
esac
