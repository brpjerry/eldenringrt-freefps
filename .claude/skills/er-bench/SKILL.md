---
name: er-bench
description: Measure the FPS or GPU-time effect of a change to this mod in the running game on Linux (Proton, Hyprland), as an A/B benchmark. Use when asked to benchmark a build or an RTVegetation.ini setting, compare two builds, read a GPU timestamp capture, or before proposing a new GPU optimization (it lists the ones already rejected).
---

# A/B benchmarks in the game

The scripts are in `tools/bench/`. They restore the same save, start the game through ME3 on its own
Hyprland workspace, load the save, measure FPS from the add-on's frame counter while the character
stands still, and end the game. Results from different scenes, weather or mods are not comparable.

**The scripts take over the desktop for minutes and close the game.** Get the user's go-ahead for a
time first, and run `pgrep -x eldenring.exe` to make sure they aren't playing.

## Before proposing an optimization

These were measured or ruled out already. Don't retry one without a new angle; details are in
`docs/VALIDATION.md`.

| Idea | Result |
| --- | --- |
| Overlap animation dispatches by holding transitions, dropping UAV barriers, or enhanced barriers with `SyncBefore = VERTEX\|PIXEL\|RAYTRACING\|AS_BUILD` | 96.5 vs 95.2 FPS, within noise. The version that works (`SyncBefore = NONE`) already ships as `AnimOverlap=2` |
| `PREFER_FAST_TRACE` for refitted BLAS | 86.4 vs 95.3 FPS (−9%): refits cost two to three times more |
| `PREFER_FAST_TRACE` for static BLAS | Nothing to change, the game already does it |
| `CoalesceSubmits=2` as the default | Merges about 0.06 submits per frame, no gain |
| Deferring `CopyBufferRegion` or barriers of other compute work | No measurable gain, risks ordering bugs |
| Compacting refitted BLAS | Not allowed by D3D12 |

## Set up once

Everything local lives in `ER_BENCH_ROOT`, by default `artifacts/er-bench/`, which Git ignores. In a
second checkout or worktree, export `ER_BENCH_ROOT` with the absolute path of the existing folder.
Skip this section if `bench.env` is already there.

1. Commands: `command -v python3 hyprctl ydotool grim mangohud me3 notify-send gh` must print a path for
   each (`gh` is only for CI builds). `ydotoold` must run. The scripts use the dispatcher calls of
   Hyprland's Lua configuration (`hl.dsp.focus(...)`).
2. Settings: copy `tools/bench/bench.env.example` to `<ER_BENCH_ROOT>/bench.env` and fill in the
   required values; the comments say where to find them. A script that misses one names it.
3. Mod folder: extract the portable ZIP of a release and put the content of its `RT-Batching` folder
   into `<ER_BENCH_ROOT>/me3/RT-Batching-dev/`.
4. Profile: copy `tools/bench/er-bench.me3.example` to `<ER_BENCH_ROOT>/me3/er-bench.me3`. Add an FPS
   unlocker with a cap well above 150 FPS: the game's own cap is 60, and the scripts recognize the
   title screen by its high frame rate (`ER_MENU_FPS`).
5. Baseline save: the user does this part.
   - In `ER_SAVE_DIR`, copy the save they play on (normally `ER0000.sl2`) to `er-bench.sl2`.
   - Run `me3 launch -g eldenring -p <ER_BENCH_ROOT>/me3/er-bench.me3`, load a character, stand at the
     test view with ray tracing at the quality to test, and quit to the desktop.
   - Copy `er-bench.sl2`, and `er-bench.sl2.bak` if it exists, from `ER_SAVE_DIR` to
     `<ER_BENCH_ROOT>/save-baseline/`. From now on `CONTINUE` on the title screen loads this view.

**Every launch overwrites the profile's save with the baseline.** Never give the profile the name of a
save someone plays on. The scripts refuse `ER0000.sl2`, but they can't know about other names.

## Before every benchmark

- **No other load.** Stop if anything else uses the CPU or GPU, such as a compiler, a video, or another
  agent session. It has skewed results before. Check right before starting:
  ```sh
  uptime                                    # 1-minute load average below 1
  top -b -n2 -d2 -o %CPU | awk '/^top/{n++} n==2' | head -12    # no process above a few percent
  nvidia-smi --query-gpu=utilization.gpu,memory.used --format=csv    # NVIDIA only: close to idle
  ```
  Don't build, run tests or start agents until the benchmark is done.
- **The build under test is in `ER_MOD_DIR`**, one of:
  - `tools/bench/er-bench-fetch <run-id>`: the MSVC build of a CI run (`gh run list`). It runs the
    standalone GPU test first and installs only if that passes. Use this for numbers you publish.
  - `.venv/bin/python tools/bench/build_local.py --install`: a clang-cl build of the working tree for
    quick experiments. Needs `scripts/prepare.py`, `requirements-build.txt` in the venv, `clang-cl`,
    `lld-link`, `llvm-rc`, `ninja`, and the Windows SDK from `xwin` (`ER_XWIN_DIR`).
- **`RTVegetation.ini` in `ER_MOD_DIR`** holds the values you want for everything you don't compare.

## Run

Compare a launch-time setting, two launches per value (A, B, A, B), about two to three minutes each:

```sh
tools/bench/er-bench-ab overlap AnimOverlap 2 0        # <tag> <Key> <A> <B> [rounds=2] [segments=2,2,2]
```

Afterwards the setting is back at the first value, whatever it was before. Tags may contain letters,
digits, `-` and `_`; keep them short, because the add-on rejects capture labels of 64 characters or more.

Compare something that can change while the game runs in one launch, which avoids launch noise. A
segment is a batch mode, optionally with add-on commands (`animation`, `barrieropt`, `coalesce`,
`animoverlap`, `compact`, `asyncblas`, `interval`). A command stays in effect until another segment
changes it, so name it in every segment:

```sh
tools/bench/er-bench-launch modes &
until tools/bench/ercmd status --timeout 2; do sleep 1; done
tools/bench/er-bench-session modes --segments 2:animation=1,2:animation=0,2:animation=1,2:animation=0
```

`BatchMode` can only be compared this way (`--segments 2,0,2,0`), because each segment sets it.

Compare two builds with the first command's procedure by hand: install build A, run
`er-bench-launch` and `er-bench-session` as above with `--segments 2,2,2`, then the same for build B,
then A and B again. Use a new tag each time.

Measure the stock game without the mod: `tools/bench/er-bench-nort.py`. It needs
`me3/er-bench-nort.me3`, a copy of the profile without the `EldenRingRT.dll` entry, and uses fixed waits.

While a benchmark runs:

- The game's workspace is on screen only while measuring, because a hidden game runs at about 2 FPS.
  Don't cover it, switch workspaces, or run anything that needs the user's approval in that time: the
  prompt may be on the workspace that is hidden.
- Never edit a script in `tools/bench/` that is running. `sh` reads its file bit by bit and continues in
  the edited text.
- To stop early, press Ctrl+C, or send TERM to the whole process group. This ends the game and shows
  `ER_HOME_WORKSPACE` again.

## Read the results

1. Open `<ER_BENCH_ROOT>/logs/<run>/view.png` of every run. All must show the same view, without a
   menu or loading screen. Discard a run that doesn't, or that has an `ERROR` line.
2. `er-bench-ab` prints a `mode 2: fps …  mean …` line per launch, below the name of the run. The same
   lines are in `logs/<run>/session.txt`, all numbers in `segments.json`.
3. Average the means of each value over its launches, and also compare each A with the B after it.
   **The same build differs by about ±1 FPS from launch to launch.** A difference counts only if it is
   larger than that and has the same sign in every pair. Otherwise add rounds, or report "within noise".
4. To see where the time went, compare the captures of two runs by pass:
   ```sh
   cd <ER_MOD_DIR>/captures
   <repo>/tools/bench/gpuprof.py gpuprofile_overlap-r1-AnimOverlap2-2.csv gpuprofile_overlap-r1-AnimOverlap0-2.csv
   ```
   The columns are GPU milliseconds and passes per frame. A lower time in one pass that doesn't show up
   in the FPS is not an improvement.

Report the platform (GPU, driver, Proton, game version, resolution, RT quality), the setting or builds
compared, every per-launch mean, and whether the difference exceeds the noise. Add accepted and rejected
results to `docs/VALIDATION.md`, and rejected ones also to the table above. Don't commit logs, captures,
saves or `bench.env`, and run `python3 scripts/check_repo.py` before committing.
