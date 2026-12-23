#!/opt/homebrew/bin/bash
# Shared device plumbing for scripts/ios_probe_run.sh and scripts/ios_play.sh.
# Requires BB_IOS_DEVICE; BB_IOS_BUNDLE_ID defaults to the launcher's org.bloodborne-native.ios.

ios_init_env() {
    export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
    UDID="${BB_IOS_DEVICE:?Set BB_IOS_DEVICE to the target iPhone UDID (see CLAUDE.local.md)}"
    APP="${BB_IOS_BUNDLE_ID:-org.bloodborne-native.ios}"
    REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
}

# Removes a local grab staging directory without rm -rf on a variable path.
ios_clear_grab_pull() {
    local dir="$1"
    if [[ -d "$dir" ]]; then
        find "$dir" -type f -exec rm -f {} +
        find "$dir" -depth -type d -exec rmdir {} + 2>/dev/null || true
    fi
}

# Waits for the first "Frame stats:" line in <log>.
# Returns 2 on locked/unreachable device, 3 on early termination, <timeout_exit> (default 3) on timeout.
ios_wait_for_frame_stats() {
    local log="$1"
    local name="$2"
    local timeout_s="${3:-90}"
    local timeout_exit="${4:-3}"
    local end=$((SECONDS + timeout_s))
    while (( SECONDS < end )); do
        if grep -aq "Frame stats:" "$log" 2>/dev/null; then
            return 0
        fi
        if grep -aqE "FBSOpenApplicationErrorDomain.*Locked|error 7: Locked|CoreDeviceError|Unable to launch" "$log" 2>/dev/null; then
            echo "[$name] Launch failed (device locked or unreachable):"
            tail -n 20 "$log" 2>/dev/null || true
            return 2
        fi
        if grep -aq "terminated" "$log" 2>/dev/null; then
            echo "[$name] App terminated early!"
            tail -n 20 "$log" 2>/dev/null || true
            return 3
        fi
        sleep 2
    done
    echo "[$name] Timed out waiting for Frame stats:"
    tail -n 30 "$log" 2>/dev/null || true
    return "$timeout_exit"
}

# Triggers a presented-frame dump, pulls the raw file, converts it to PNG, and cleans up.
# Populates IOS_LAST_PNG, IOS_LAST_FRAME, IOS_LAST_SCALE, IOS_LAST_BEFORE, IOS_LAST_AFTER.
ios_grab_frame() {
    local run_dir="$1"
    local log="$2"
    local tag="$3"
    local trigger_file="$4"
    local auto_scale="${5:-0}"
    local before after frame_num pat newest base dst scale

    IOS_LAST_PNG=""
    IOS_LAST_FRAME="?"
    IOS_LAST_SCALE=1
    IOS_LAST_BEFORE=0
    IOS_LAST_AFTER=0

    before=$(grep -ac "Dump: frame " "$log" 2>/dev/null || true)
    before=${before:-0}
    touch "$trigger_file"
    local copy_out
    # A running game consumes the trigger at once, so after a good copy devicectl's stat of it can
    # fail with "Failed to retrieve the file node for Documents/grab.trigger"; the dump count below
    # is the real check.
    if ! copy_out=$(xcrun devicectl device copy to --device "$UDID" \
        --domain-type appDataContainer --domain-identifier "$APP" \
        --source "$trigger_file" --destination Documents/grab.trigger 2>&1) &&
        ! grep -q "Failed to retrieve the file node for Documents/grab.trigger" <<< "$copy_out"; then
        echo "[$tag] ERROR: failed to copy grab trigger to device" >&2
        printf '%s\n' "$copy_out" >&2
        return 1
    fi

    after="$before"
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do
        sleep 0.5
        after=$(grep -ac "Dump: frame " "$log" 2>/dev/null || true)
        after=${after:-0}
        if (( after > before )); then break; fi
    done

    IOS_LAST_BEFORE="$before"
    IOS_LAST_AFTER="$after"
    if (( after <= before )); then
        echo "[$tag] ERROR: no new frame dump logged (before=$before after=$after)" >&2
        return 1
    fi

    frame_num=$(grep -a "Dump: frame " "$log" | tail -n 1 | grep -oE 'frame [0-9]+' | awk '{print $2}' || echo "")
    IOS_LAST_FRAME="${frame_num:-?}"
    newest=""
    # Retry briefly in case the detached dump writer hasn't finished renaming .tmp -> .raw yet.
    for _ in 1 2 3 4 5; do
        sleep 1.0
        ios_clear_grab_pull "$run_dir/grab_pull"
        mkdir -p "$run_dir/grab_pull"
        xcrun devicectl device copy from --device "$UDID" \
            --domain-type appDataContainer --domain-identifier "$APP" \
            --source Documents/grab --destination "$run_dir/grab_pull" >/dev/null 2>&1 || true
        if [[ -n "$frame_num" ]]; then
            printf -v pat "f%03d_present_*_bgra.raw" "$frame_num"
            newest=$(find "$run_dir/grab_pull" -name "$pat" -type f -exec ls -t {} + 2>/dev/null | head -n 1 || true)
            if [[ -n "$newest" ]]; then break; fi
        else
            break
        fi
    done

    if [[ -n "$newest" ]]; then
        base="$(basename "$newest")"
        dst="$run_dir/${tag}_${base}"
        cp -f "$newest" "$dst"
        scale=1
        if [[ "$auto_scale" == "1" && ( "$base" == *2669x1876* || "$base" == *1920x1080* ) ]]; then
            scale=2
        fi
        local png="${dst%.raw}.png"
        if ! SCALE="$scale" python3 "$REPO/runtime/tools/raw2png.py" "$dst" >/dev/null || [[ ! -s "$png" ]]; then
            echo "[$tag] ERROR: raw2png.py failed for $dst" >&2
            ios_clear_grab_pull "$run_dir/grab_pull"
            return 1
        fi
        rm -f "$dst"
        ios_clear_grab_pull "$run_dir/grab_pull"
        IOS_LAST_PNG="$png"
        IOS_LAST_SCALE="$scale"
        return 0
    fi

    ios_clear_grab_pull "$run_dir/grab_pull"
    return 1
}

ios_terminate_app() {
    local pid
    pid=$(xcrun devicectl device info processes --device "$UDID" 2>/dev/null | grep -E '/Bloodborne\.app/Bloodborne( |$)' | awk '{print $1}' | head -n 1 || true)
    if [[ -n "$pid" ]]; then
        xcrun devicectl device process terminate --device "$UDID" --pid "$pid" >/dev/null 2>&1 || true
    fi
    pkill -f "devicectl device process launch --device $UDID" 2>/dev/null || true
    sleep 2
}

ios_pull_log() {
    local dst="$1"
    xcrun devicectl device copy from --device "$UDID" \
        --domain-type appDataContainer --domain-identifier "$APP" \
        --source Documents/bb-ios.log --destination "$dst" >/dev/null 2>&1 || true
}
