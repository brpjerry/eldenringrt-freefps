# SPDX-License-Identifier: BSD-3-Clause
"""Check the benchmark tools in tools/bench with made-up timings and stub commands."""
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from unittest import mock

BENCH = Path(__file__).resolve().parents[1] / "tools" / "bench"
sys.path.insert(0, str(BENCH))
import bench_common

def load_script(name):
    """Import a script whose file name is not a valid module name."""
    module_name = re.sub(r"\W", "_", name)
    spec = spec_from_loader(module_name, SourceFileLoader(module_name, str(BENCH / name)))
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

gpuprof = load_script("gpuprof.py")
nort = load_script("er-bench-nort.py")
session = load_script("er-bench-session")

class TempFolder(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

class SettingsTests(TempFolder):
    def load(self, *required, **environ):
        return bench_common.settings(*required, environ={"ER_BENCH_ROOT": str(self.root), **environ})

    # Bugs caught: 0, False positives: 0
    def test_environment_wins_over_file_and_file_over_default(self):
        self.write("bench.env", '# comment\nER_WORKSPACE=7\nER_OUTPUT="Some Output"\nER_ME3=from-file\n')
        values = self.load(ER_ME3="from-environment")
        self.assertEqual(values["ER_ME3"], "from-environment")
        self.assertEqual((values["ER_WORKSPACE"], values["ER_OUTPUT"]), ("7", "Some Output"))
        self.assertEqual(Path(values["ER_MOD_DIR"]), self.root / "me3" / "RT-Batching-dev")

    # Bugs caught: 0, False positives: 0
    def test_missing_setting_is_named_with_the_file_to_fix(self):
        self.write("bench.env", "ER_SAVE_DIR=\n")
        with self.assertRaises(SystemExit) as error:
            self.load("ER_SAVE_DIR", "ER_ME3")
        self.assertIn("ER_SAVE_DIR is not set", str(error.exception))
        self.assertIn(str(self.root / "bench.env"), str(error.exception))
        self.assertNotIn("ER_ME3", str(error.exception))

    # Bugs caught: 0, False positives: 0
    def test_misspelled_setting_is_rejected(self):
        self.write("bench.env", "\nER_SAVEDIR=somewhere\n")
        with self.assertRaisesRegex(SystemExit, ":2: unknown setting ER_SAVEDIR"):
            self.load()

    # Bugs caught: 0, False positives: 0
    def test_example_lists_every_setting_and_no_values_for_required_ones(self):
        text = (BENCH / "bench.env.example").read_text(encoding="utf-8")
        listed = dict(re.findall(r"^#?(ER_\w+)=(.*)$", text, re.MULTILINE))
        self.assertEqual({name: s.default for name, s in bench_common.SETTINGS.items()}, listed)

    # Bugs caught: 0, False positives: 0
    def test_profile_must_not_use_the_normal_save(self):
        for line in ("", 'savefile = "ER0000.sl2"', 'savefile = "er0000.sl2"', 'savefile = "../other.sl2"'):
            with self.subTest(line=line), self.assertRaisesRegex(SystemExit, "own save file"):
                bench_common.save_name(self.write("profile.me3", line + "\n"))
        self.assertEqual(bench_common.save_name(BENCH / "er-bench.me3.example"), "er-bench.sl2")
        profile = tomllib.loads((BENCH / "er-bench.me3.example").read_text(encoding="utf-8"))
        self.assertIs(profile["start_online"], False)

class TimingTests(TempFolder):
    # Bugs caught: 0, False positives: 0
    def test_gpu_time_is_averaged_per_frame_and_class(self):
        path = self.write("gpuprofile_x.csv", "frame,list,segment,label,draws,start_us,us\n"
            "10,1,0,CS SpeedTree_Animation [8x1x1],1,0,100\n"
            "10,1,1,BLAS update flags=6 after SpeedTree_Animation,1,100,300\n"
            "10,1,2,DispatchRays 64x64x1,1,500,2000\n"
            "11,2,0,CS SpeedTree_Animation [16x1x1],1,9000,300\n"
            "11,2,1,DispatchRays 64x64x1,1,9300,1000\n")
        time_us, count, span, frames = gpuprof.load(path)
        self.assertEqual(time_us, {"CS animation (veg)": 200, "BLAS update (veg)": 150, "DispatchRays": 1500})
        self.assertEqual(count, {"CS animation (veg)": 1, "BLAS update (veg)": 0.5, "DispatchRays": 1})
        self.assertEqual((span, frames), ((2500 + 1300) / 2, 2))

    # Bugs caught: 0, False positives: 0
    def test_gpu_labels_are_grouped_by_what_was_animated(self):
        for label, expected in {
            "SKIPPED BLAS update flags=6 after Grass_Animation": "BLAS update (veg)",
            "BLAS update flags=6 after Body_Skin_Animation": "BLAS update (skin)",
            "BLAS build flags=4": "BLAS build (none)",
            "CS Body_Skin_Animation [4x1x1]": "CS animation (skin)",
            "CS Blur [8x8x1]": "CS other",
            "Graphics GBuffer": "Graphics",
        }.items():
            with self.subTest(label=label):
                self.assertEqual(gpuprof.classify(label), expected)

    # Bugs caught: 0, False positives: 0
    def test_stock_fps_is_frames_over_time(self):
        log = self.write("log.csv", "os,cpu\nexample,example\nfps,frametime,cpu_load\n100,10,1\n25,40,1\n")
        frames, frame_time = nort.frame_time_average(log)
        # Two frames in 50 ms are 40 FPS; the mean of the fps column would say 62.5.
        self.assertEqual((frames, 1000 / frame_time), (2, 40))
        self.assertIsNone(nort.frame_time_average(self.write("summary.csv", "Average FPS\n40\n")))

    # Bugs caught: 0, False positives: 0
    def test_segment_averages_come_from_counter_differences(self):
        counters = ("frame", "updates", "vegetation", "builds", "uav_barriers", "rays")
        before = dict(zip(counters, (1000, 5000, 4000, 10, 0, 2000)))
        after = dict(zip(counters, (3000, 505000, 474000, 10, 4000, 6000)))
        row = session.segment_row("2", 50.0, before, 70.0, after)
        self.assertEqual((row["frames"], row["fps"]), (2000, 100))
        self.assertEqual((row["updates_per_frame"], row["veg_per_frame"], row["rays_per_frame"]), (250, 235, 2))
        rows = [{"mode": "2", "fps": 100.0}, {"mode": "0", "fps": 60.0}, {"mode": "2", "fps": 101.0}]
        self.assertEqual(session.summary(rows), ["mode 0: fps 60.0  mean 60.0", "mode 2: fps 100.0, 101.0  mean 100.5"])

    # Bugs caught: 0, False positives: 0
    def test_segment_settings_become_addon_commands(self):
        self.assertEqual(session.segment_commands("0"), [("batch", "0")])
        self.assertEqual(session.segment_commands("2:animation=1+asyncblas=0"),
                         [("batch", "2"), ("animation", "1"), ("asyncblas", "0")])
        # The add-on accepts only these characters in capture labels.
        self.assertRegex(session.segment_label("2:animation=1+asyncblas=0"), r"^[A-Za-z0-9_-]+$")

STUBS = {
    # The game: records the save it starts with, plays on it, and answers commands until it is killed.
    "me3": '''echo "me3 $* save=$(cat "$ER_SAVE_DIR/er-bench.sl2")" >> "$CALLS"
echo progress > "$ER_SAVE_DIR/er-bench.sl2"; : > "$GAME"
while [ -e "$GAME" ]; do
    if [ -f "$ER_MOD_DIR/command.txt" ]; then rm "$ER_MOD_DIR/command.txt"; echo frame=1 > "$ER_MOD_DIR/command.done"; fi
    sleep 1
done''',
    "pgrep": '[ -e "$GAME" ]',
    "pkill": 'echo "pkill $*" >> "$CALLS"; rm -f "$GAME"',
    "hyprctl": '''echo "hyprctl $*" >> "$CALLS"
case $1 in clients) echo "class: steam_app_1245620";; activewindow) echo "class: ${FOCUSED:-steam_app_1245620}";; esac''',
    "ydotool": 'echo "ydotool $*" >> "$CALLS"',
    "gh": 'echo "gh $*" >> "$CALLS"; echo "$OWN_RUN"',
    "announce": 'echo "announce $*" >> "$CALLS"',
    "sleep": f'exec {shutil.which("sleep")} 0.02',
    "python3": f'exec {sys.executable} "$@"',
}
REAL_COMMANDS = ("cat", "cp", "date", "dirname", "env", "grep", "mkdir", "rm", "sed", "sh", "tail")

@unittest.skipUnless(sys.platform.startswith("linux"), "the benchmark scripts need Linux")
class DryRunTests(TempFolder):
    """Run the scripts with nothing on PATH but stubs, so that no real window, game or input is touched."""
    def setUp(self):
        super().setUp()
        self.bin = self.root / "tools"
        shutil.copytree(BENCH, self.bin, ignore=shutil.ignore_patterns("__pycache__"))
        for name, body in STUBS.items():
            self.write(f"path/{name}", f"#!/bin/sh\n{body}\n").chmod(0o755)
        for name in REAL_COMMANDS:
            (self.root / "path" / name).symlink_to(shutil.which(name))
        self.write("data/me3/er-bench.me3", 'savefile = "er-bench.sl2"\n')
        self.write("data/save-baseline/er-bench.sl2", "baseline")
        self.ini = self.write("data/me3/RT-Batching-dev/RTVegetation.ini", "[Settings]\nAnimOverlap=2\nAsyncBLAS=1")
        self.normal_save = self.write("saves/ER0000.sl2", "precious")
        self.save = self.root / "saves" / "er-bench.sl2"
        self.save.symlink_to(self.normal_save)  # restoring the baseline must not write through a link
        (self.root / "runtime" / "hypr" / "instance").mkdir(parents=True)
        self.calls = self.write("calls.txt", "")
        self.environ = {
            "PATH": str(self.root / "path"), "HOME": str(self.root), "XDG_RUNTIME_DIR": str(self.root / "runtime"),
            "ER_BENCH_ROOT": str(self.root / "data"), "ER_SAVE_DIR": str(self.root / "saves"),
            "FAIL_AT": "nothing", "ER_WORKSPACE": "8", "ER_HOME_WORKSPACE": "3", "ER_OUTPUT": "OUTPUT-1", "ER_NOTICE": "announce",
            "CALLS": str(self.calls), "GAME": str(self.root / "game-is-running"),
        }

    def run_script(self, name, *args, **environ):
        return subprocess.run([str(self.bin / name), *args], env={**self.environ, **environ},
                              capture_output=True, text=True, timeout=60)

    def stub_session(self):
        """Replace the measuring part, which takes minutes, with one that records the setting under test."""
        (self.bin / "er-bench-session").write_text(
            '#!/bin/sh\necho "session $* $(grep "^$KEY=" "$ER_MOD_DIR/RTVegetation.ini")" >> "$CALLS"\n'
            '! grep -qx "$FAIL_AT" "$ER_MOD_DIR/RTVegetation.ini" || exit 1\nrm "$GAME"\n')

    # Bugs caught: 0, False positives: 0
    def test_launch_names_the_missing_setting_and_starts_nothing(self):
        result = self.run_script("er-bench-launch", "t", ER_SAVE_DIR="")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ER_SAVE_DIR is not set", result.stderr)
        self.assertEqual((self.calls.read_text(), self.save.read_text()), ("", "precious"))

    def stub_short_game(self):
        """Replace the game with one that ends at once and never shows a window."""
        self.write("path/me3", '#!/bin/sh\necho "me3 $*" >> "$CALLS"\necho progress > "$ER_SAVE_DIR/er-bench.sl2"\n')
        self.write("path/hyprctl", "#!/bin/sh\n")

    # Bugs caught: 0, False positives: 0
    def test_launch_stops_when_another_profile_uses_its_save(self):
        self.stub_short_game()
        settings = self.write(".config/me3/me3.toml", f"profile_dir = '{self.root}/other-folder'\n")
        for name, text in (
            (".config/me3/profiles/everyday.me3", 'savefile = "er-bench.sl2"\n'),
            (".config/me3/profiles/everyday.me3", 'savefile = "ER-Bench.SL2"\n'),  # the same file for the game
            ("other-folder/everyday.me3", 'savefile = "er-bench.sl2"\n'),
            (".config/me3/profiles/everyday.me3", "savefile = "),  # broken, so it may be the same
            (".config/me3/me3.toml", "profile_dir = "),
        ):
            with self.subTest(name=name, text=text):
                named = self.write(name, text)
                result = self.run_script("er-bench-launch", "t")
                if named != settings:
                    named.unlink()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(str(named), result.stderr)
                self.assertIn("er-bench.sl2", result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertEqual((self.calls.read_text(), self.save.read_text()), ("", "precious"))

    # Bugs caught: 0, False positives: 0
    def test_profiles_with_and_without_the_mod_may_share_their_save(self):
        self.stub_short_game()
        folder = self.root / ".config/me3/profiles"
        self.write(folder / "everyday.me3", 'savefile = "everyday.sl2"\n')
        self.write(folder / "normal-save.me3", "")
        modded = self.write(folder / "modded.me3", 'savefile = "er-bench.sl2"\n')
        stock = self.write(folder / "stock.me3", 'savefile = "er-bench.sl2"\n')
        for script, launched in (("er-bench-launch", modded), ("er-bench-nort.py", stock)):
            with self.subTest(script):
                self.calls.write_text("")
                result = self.run_script(script, "t", ER_PROFILE=str(modded), ER_NORT_PROFILE=str(stock))
                self.assertIn(f"me3 launch -g eldenring -p {launched}\n", self.calls.read_text(), result.stderr)

    # Bugs caught: 0, False positives: 0
    def test_running_game_and_its_save_are_left_alone(self):
        self.write("game-is-running", "")
        settings = self.ini.read_text()
        for script, *args in (("er-bench-launch",), ("er-bench-run",), ("er-bench-nort.py",), ("er-bench-ab", "AnimOverlap", "1", "0")):
            with self.subTest(script=script):
                result = self.run_script(script, "t", *args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("already running", result.stderr)
                self.assertEqual((self.calls.read_text(), self.save.read_text()), ("", "precious"))
                self.assertEqual(self.ini.read_text(), settings)

    # Bugs caught: 0, False positives: 0
    def test_ab_alternates_values_from_the_same_save_and_restores_the_first(self):
        self.stub_session()
        for key, a, b in (("AnimOverlap", "2", "0"), ("NewSetting", "0", "1")):
            with self.subTest(key=key):
                self.calls.write_text("")
                result = self.run_script("er-bench-ab", "tag", key, a, b, "2", "2,2", KEY=key)
                self.assertEqual(result.returncode, 0, result.stderr)
                calls = self.calls.read_text()
                runs = [f"tag-r{n}-{key}{value} --segments 2,2 --captures 2 {key}={value}" for n in (1, 2) for value in (a, b)]
                self.assertEqual(re.findall(r"^session (.*)$", calls, re.MULTILINE), runs)
                launch = f"me3 launch -g eldenring -p {self.root}/data/me3/er-bench.me3 save=baseline"
                self.assertEqual(re.findall(r"^me3 .*$", calls, re.MULTILINE), [launch] * 4)
                self.assertEqual(calls.count("workspace = 8, follow = false"), 4)
                self.assertEqual(self.ini.read_text().splitlines()[:3], ["[Settings]", "AnimOverlap=2", "AsyncBLAS=1"])
                self.assertIn(f"{key}={a}", self.ini.read_text().splitlines())
        self.assertEqual(self.normal_save.read_text(), "precious")

    # Bugs caught: 0, False positives: 0
    def test_ab_stops_and_restores_when_the_game_does_not_start(self):
        self.write("path/me3", '#!/bin/sh\necho "me3 failed"\nexit 1\n')
        result = self.run_script("er-bench-ab", "tag", "AsyncBLAS", "1", "0")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("launch failed for tag-r1-AsyncBLAS1", result.stderr)
        self.assertIn("workspace = 3", self.calls.read_text())
        self.assertIn("AsyncBLAS=1", self.ini.read_text().splitlines())

    # Bugs caught: 0, False positives: 0
    def test_ab_stops_and_restores_when_a_measurement_fails(self):
        self.stub_session()
        result = self.run_script("er-bench-ab", "tag", "AsyncBLAS", "1", "0", KEY="AsyncBLAS", FAIL_AT="AsyncBLAS=0")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.calls.read_text().count("me3 launch"), 2)
        self.assertIn("pkill -x eldenring.exe", self.calls.read_text())  # the failed session left the game running
        self.assertIn("workspace = 3", self.calls.read_text())
        self.assertIn("AsyncBLAS=1", self.ini.read_text().splitlines())

    # Bugs caught: 0, False positives: 0
    def test_ab_refuses_what_a_segment_would_override(self):
        for args in (("BatchMode", "2", "0"), ("batchmode", "2", "0"), ("AnimOverlap", "2", "0", "2", "2:animoverlap=1")):
            with self.subTest(args):
                result = self.run_script("er-bench-ab", "tag", *args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("er-bench-run", result.stderr)
                self.assertEqual(self.calls.read_text(), "")

    # Bugs caught: 0, False positives: 0
    def test_ab_changes_the_entry_that_the_game_reads(self):
        # Windows ignores case and spaces around "=" and uses the first match, so a second entry has no effect.
        self.stub_session()
        self.ini.write_text("[Settings]\nAnimOverlap = 2\nAsyncBLAS=1\n")
        result = self.run_script("er-bench-ab", "tag", "animoverlap", "2", "0", "1", KEY="animoverlap")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(re.findall(r"animoverlap=\d$", self.calls.read_text(), re.MULTILINE), ["animoverlap=2", "animoverlap=0"])
        self.assertEqual(self.ini.read_text(), "[Settings]\nanimoverlap=2\nAsyncBLAS=1\n")

    # Bugs caught: 0, False positives: 0
    def test_session_restores_the_desktop_when_it_cannot_measure(self):
        closed = io.StringIO()
        closed.write = mock.Mock(side_effect=BrokenPipeError)  # Ctrl+C also stops a program that reads the output
        for name, output in (("world never loads", io.StringIO()), ("output closed", closed)):
            shown = []
            with self.subTest(name), mock.patch.dict(os.environ, self.environ, clear=True), \
                 mock.patch.object(sys, "argv", ["er-bench-session", "t"]), \
                 mock.patch.object(session.signal, "signal"), mock.patch.object(session.time, "sleep"), \
                 mock.patch.object(session, "load_save", return_value=False), \
                 mock.patch.multiple(bench_common, notice=mock.DEFAULT, show_game=shown.append,
                                     show_workspace=shown.append, end_game=lambda: shown.append("game ended")), \
                 contextlib.redirect_stdout(output):
                self.assertEqual(session.main(), 1)
                self.assertEqual(shown, ["8", "3", "game ended"])
        self.assertEqual((self.root / "data/logs/t/session.txt").read_text().count("never reached the world"), 2)

    # Bugs caught: 0, False positives: 0
    def test_refused_setting_stops_the_measurement(self):
        reply = self.root / "reply"
        with mock.patch.object(session, "ERCMD", str(self.write("path/ercmd", f'#!/bin/sh\ncat "{reply}"\n'))):
            (self.root / "path" / "ercmd").chmod(0o755)
            reply.write_text("1.000 Batch mode=2")
            self.assertEqual(session.cmd("batch", "2"), "1.000 Batch mode=2")
            for refusal in ("1.000 Compact rejected", "1.000 Unknown command"):
                reply.write_text(refusal)
                with self.subTest(refusal), self.assertRaisesRegex(bench_common.BenchError, "compact 1: "):
                    session.cmd("compact", "1")

    # Bugs caught: 0, False positives: 0
    def test_keys_are_pressed_only_in_the_game(self):
        self.addCleanup(bench_common.desktop_env.cache_clear)
        for focused, presses in (("terminal", 0), ("steam_app_1245620", 1)):
            bench_common.desktop_env.cache_clear()
            with self.subTest(focused), mock.patch.dict(os.environ, {**self.environ, "FOCUSED": focused}, clear=True):
                with contextlib.nullcontext() if presses else self.assertRaises(bench_common.BenchError):
                    bench_common.press(28)
                self.assertEqual(self.calls.read_text().count("ydotool key 28:1 28:0"), presses)

    # Bugs caught: 0, False positives: 0
    def test_fetch_runs_nothing_from_another_repository(self):
        for run_id, own in (("123", "false"), ("../123", "true")):
            with self.subTest(run_id):
                result = self.run_script("er-bench-fetch", run_id, OWN_RUN=own, ER_PROTON="proton")
                self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("gh run download", self.calls.read_text())

if __name__ == "__main__":
    unittest.main()
