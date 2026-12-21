#!/usr/bin/env python3
"""bloodborne-ios: copies the game folder (a CUSA03173/CUSA00900 dump with update 1.09 merged)
into the app's Documents/game on the iPhone (USB or Wi-Fi).

One `devicectl device copy to` of the whole folder fails partway: the phone runs out of file
handles ("too many open files", POSIX error 24) on the game's ~28,800 files. This copies
directories with at most LIMIT files in one call, and batches flat files in larger directories
using multiple --source flags (BATCH files per call) to avoid thousands of separate connections.

    BB_IOS_DEVICE=<udid> [BB_IOS_BUNDLE_ID=<bundle-id>] scripts/copy-game.py GAME_DIR [BUNDLE_ID] [--state FILE]

--destination is always the full path of what one call creates: a directory job copies the
directory as that path, a one-file batch names the file, and a batch of several files names the
directory that receives them. devicectl creates missing parent directories for each of these (it
refuses an empty source directory, so directories are never created on their own).
"""
import argparse
import os
import subprocess
import sys
import time

LIMIT = 500
BATCH = 400
TRIES = 5
CALL_TIMEOUT = "600"
DEFAULT_BUNDLE_ID = "org.bloodborne-native.ios"  # the launcher's iOS identifier (tauri.ios.conf.json)


def dir_stats(path):
    if not os.path.isdir(path):
        return 1, os.path.getsize(path)
    files_n = 0
    total_b = 0
    for root, _, files in os.walk(path):
        files_n += len(files)
        for name in files:
            total_b += os.path.getsize(os.path.join(root, name))
    return files_n, total_b


def build_jobs(game_root, target_root="Documents/game"):
    """Build list of (key, sources_list, destination, file_count, byte_count)."""
    jobs = []

    def walk(path, target):
        n, b = dir_stats(path)
        if not os.path.isdir(path):
            jobs.append((f"file:{target}", [path], target, 1, b))
            return
        if n == 0:
            return  # devicectl refuses an empty directory, and the game reads no empty directories
        if n <= LIMIT:
            jobs.append((f"dir:{target}", [path], target, n, b))
            return
        entries = sorted(os.listdir(path))
        direct_files = []
        subdirs = []
        for name in entries:
            full = os.path.join(path, name)
            if os.path.isdir(full):
                subdirs.append((name, full))
            elif os.path.isfile(full):
                direct_files.append((name, full))
        for i in range(0, len(direct_files), BATCH):
            chunk = direct_files[i : i + BATCH]
            sources = [full for _, full in chunk]
            chunk_bytes = sum(os.path.getsize(full) for full in sources)
            first_name = chunk[0][0]
            last_name = chunk[-1][0]
            if len(chunk) == 1:
                # Keyed by the file, as its destination names it.
                key, dest = f"file:{target}/{first_name}", f"{target}/{first_name}"
            else:
                key, dest = f"batch:{target}:{i}:{first_name}..{last_name}", target
            jobs.append((key, sources, dest, len(sources), chunk_bytes))
        for name, full in subdirs:
            walk(full, f"{target}/{name}")

    walk(game_root, target_root)
    return jobs


def format_eta(seconds):
    if seconds < 0 or seconds == float("inf"):
        return "?"
    m, s = divmod(int(seconds), 60)
    h, m = divmod(m, 60)
    if h:
        return f"{h}h{m:02d}m{s:02d}s"
    return f"{m}m{s:02d}s"


def main():
    parser = argparse.ArgumentParser(add_help=True)
    parser.add_argument("game_dir")
    parser.add_argument("bundle_id", nargs="?", default=os.environ.get("BB_IOS_BUNDLE_ID") or DEFAULT_BUNDLE_ID)
    parser.add_argument("--state", default=None, help="Checkpoint file for resumable copies")
    parser.add_argument("--dry-run", action="store_true", help="Print planned chunk count and exit")
    args = parser.parse_args()

    device = os.environ.get("BB_IOS_DEVICE")
    if not device and not args.dry_run:
        sys.exit(__doc__)

    game = args.game_dir.rstrip("/")
    bundle = args.bundle_id
    if not os.path.isfile(os.path.join(game, "eboot.bin")):
        sys.exit(f"{game}: no eboot.bin (the game folder, with update 1.09 merged)")

    jobs = build_jobs(game)
    total_files = sum(j[3] for j in jobs)
    total_bytes = sum(j[4] for j in jobs)

    if args.dry_run:
        print(f"Planned {len(jobs)} chunks, {total_files} files, {total_bytes / (1024 ** 3):.2f} GiB")
        return

    done_keys = set()
    if args.state and os.path.isfile(args.state):
        with open(args.state, "r", encoding="utf-8") as f:
            done_keys = {line.strip() for line in f if line.strip()}
        print(f"Resuming: {len(done_keys)} chunks already recorded in {args.state}", flush=True)

    env = dict(os.environ)
    env.setdefault("DEVELOPER_DIR", "/Applications/Xcode.app/Contents/Developer")

    state_fh = None
    if args.state:
        os.makedirs(os.path.dirname(os.path.abspath(args.state)), exist_ok=True)
        state_fh = open(args.state, "a", encoding="utf-8")

    print(
        f"Starting copy to {device} ({bundle}): {len(jobs)} chunks, "
        f"{total_files} files, {total_bytes / (1024 ** 2):.1f} MiB",
        flush=True,
    )

    done_files = 0
    done_bytes = 0
    copied_bytes = 0
    failed_files = 0
    failed_chunks = 0
    start = time.time()

    def copy_job(sources, target):
        cmd = [
            "xcrun", "devicectl", "device", "copy", "to",
            "--device", device,
            "--domain-type", "appDataContainer",
            "--domain-identifier", bundle,
            "--timeout", CALL_TIMEOUT,
        ]
        for src in sources:
            cmd.extend(["--source", src])
        cmd.extend(["--destination", target])
        for attempt in range(TRIES):
            result = subprocess.run(cmd, env=env, capture_output=True, text=True)
            if result.returncode == 0:
                return True
            lines = (result.stderr or result.stdout).strip().splitlines()
            last = lines[-1] if lines else f"exit {result.returncode}"
            wait_s = 5 * (attempt + 1)
            print(f"  retry {attempt + 1}/{TRIES} ({wait_s}s): {target} [{len(sources)} src]: {last}", flush=True)
            if attempt + 1 < TRIES:
                time.sleep(wait_s)
        return False

    try:
        for idx, (key, sources, target, n_files, n_bytes) in enumerate(jobs, 1):
            if key in done_keys:
                done_files += n_files
                done_bytes += n_bytes
                continue
            if copy_job(sources, target):
                done_files += n_files
                done_bytes += n_bytes
                copied_bytes += n_bytes
                if state_fh:
                    state_fh.write(key + "\n")
                    state_fh.flush()
            else:
                failed_files += n_files
                failed_chunks += 1
                print(f"FAILED chunk {idx}/{len(jobs)}: {key} ({n_files} files)", flush=True)
            elapsed = max(time.time() - start, 0.001)
            avg_mbs = (copied_bytes / (1024 * 1024)) / elapsed
            remaining_bytes = max(total_bytes - done_bytes - 0, 0)
            eta = (remaining_bytes / (1024 * 1024)) / avg_mbs if avg_mbs > 0 else float("inf")
            print(
                f"[{idx}/{len(jobs)}] {done_files}/{total_files} files, "
                f"{done_bytes / (1024 * 1024):.1f}/{total_bytes / (1024 * 1024):.1f} MiB, "
                f"{elapsed:.0f}s elapsed, {avg_mbs:.1f} MiB/s avg, ETA {format_eta(eta)} "
                f"({target}, {n_files} files)",
                flush=True,
            )
    finally:
        if state_fh:
            state_fh.close()

    elapsed = time.time() - start
    print(
        f"Finished in {elapsed:.0f} s: {done_files}/{total_files} files copied, "
        f"{failed_files} files failed ({failed_chunks} chunks failed), "
        f"{copied_bytes / (1024 * 1024):.1f} MiB transferred.",
        flush=True,
    )
    sys.exit(1 if failed_chunks else 0)


if __name__ == "__main__":
    main()
