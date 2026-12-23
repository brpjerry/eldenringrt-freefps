#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Measure the stock game: launch it without EldenRingRT.dll and log frame times with MangoHud.

Without the add-on there is no frame counter or menu detection, so this uses
fixed waits. Check view.png in the log folder: it must show the test view.

usage: er-bench-nort.py [tag=nort-baseline] [--seconds 15] [--title-wait 12] [--load-wait 20]
"""
import argparse
import csv
import glob
import os
import shutil
import signal
import subprocess
import sys
import time

import bench_common as bench

BIN = os.path.dirname(os.path.realpath(__file__))
KEY_ENTER, KEY_LEFTSHIFT, KEY_F2 = 28, 42, 60

def frame_time_average(path):
    """(frames, mean frame time in ms) of a MangoHud log, or None if the file is not one.

    A log starts with two lines about the system, then a header line that begins with "fps,"."""
    with open(path, newline="") as f:
        lines = f.read().splitlines()
    start = next((i for i, line in enumerate(lines) if line.startswith("fps,")), None)
    if start is None:
        return None
    times = [float(row["frametime"]) for row in csv.DictReader(lines[start:]) if row["frametime"]]
    return (len(times), sum(times) / len(times)) if times else None

def main():
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))  # run the cleanup when stopped
    ap = argparse.ArgumentParser()
    ap.add_argument("tag", nargs="?", default="nort-baseline")
    ap.add_argument("--seconds", type=int, default=15)
    ap.add_argument("--title-wait", type=float, default=12, help="seconds from window to title screen")
    ap.add_argument("--load-wait", type=float, default=20, help="seconds from CONTINUE to a settled view")
    a = ap.parse_args()
    env = bench.settings("ER_SAVE_DIR", "ER_WORKSPACE", "ER_HOME_WORKSPACE", "ER_OUTPUT")
    workspace, home = env["ER_WORKSPACE"], env["ER_HOME_WORKSPACE"]
    logs = os.path.join(env["ER_BENCH_ROOT"], "logs", a.tag)
    earlier = set(glob.glob(os.path.join(logs, "*.csv")))
    if bench.game_is_running():
        print("ERROR: game already running", file=sys.stderr)
        return 1

    launcher = subprocess.Popen(
        [os.path.join(BIN, "er-bench-launch"), a.tag, f"log_duration={a.seconds},toggle_logging=Shift_L+F2"],
        env={**os.environ, "ER_PROFILE": env["ER_NORT_PROFILE"]})
    game_seen = False
    try:
        for _ in range(300):
            if launcher.poll() is not None:
                print("ERROR: launch failed", file=sys.stderr)
                return 1
            if bench.game_window_exists():
                game_seen = True
                break
            time.sleep(0.2)
        else:
            print("ERROR: game window never appeared", file=sys.stderr)
            return 1
        print(f"Window appeared; waiting {a.title_wait:.0f}s for title screen", flush=True)
        time.sleep(a.title_wait)
        if launcher.poll() is not None:
            raise bench.BenchError("the game ended before the title screen")
        bench.notice(f"Benchmarking the stock game on workspace {workspace} for about a minute; "
                     f"workspace {home} comes back after")
        bench.show_game(workspace)
        time.sleep(2)
        for _ in range(4):  # Press any button -> CONTINUE, with spares for a slow title screen
            bench.press(KEY_ENTER)
            time.sleep(4)
        print(f"Waiting {a.load_wait:.0f}s for world load and settle", flush=True)
        time.sleep(a.load_wait)
        bench.screenshot(env["ER_OUTPUT"], os.path.join(logs, "view.png"), 0.33)
        print(f"Starting {a.seconds}s MangoHud capture", flush=True)
        bench.press(KEY_LEFTSHIFT, KEY_F2)
        time.sleep(a.seconds + 2)
        if shutil.which("nvidia-smi"):
            subprocess.run(["nvidia-smi", "--query-gpu=utilization.gpu,utilization.memory,power.draw", "--format=csv"])
    except bench.BenchError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1
    finally:
        try:
            bench.show_workspace(home)
        finally:
            if game_seen or launcher.poll() is None:  # TERM to the group ends the launcher first
                bench.end_game()
                try:
                    launcher.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    launcher.terminate()

    measured = 0
    for path in sorted(set(glob.glob(os.path.join(logs, "*.csv"))) - earlier):
        average = frame_time_average(path)
        if average:
            measured += 1
            print(f"{os.path.basename(path)}: frames={average[0]} fps={1000 / average[1]:.2f} frame_time={average[1]:.3f}ms")
    if not measured:
        print(f"ERROR: MangoHud wrote no frame times to {logs}", file=sys.stderr)
        return 1
    return 0

if __name__ == "__main__":
    sys.exit(main())
