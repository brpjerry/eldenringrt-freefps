#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Settings and desktop helpers shared by the benchmark scripts.

Every setting is an environment variable. Values that stay the same on one
machine go into <ER_BENCH_ROOT>/bench.env (see bench.env.example); a variable
set in the environment wins over the file.

usage: bench_common.py env [REQUIRED_NAME...]   shell "export" lines for all settings
       bench_common.py save-name <profile>      save file that an ME3 profile uses, if it may be overwritten
       bench_common.py hypr-signature           newest running Hyprland instance
       bench_common.py notice <text>            announce synthetic input, then wait
"""
import functools
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time
import tomllib
from typing import NamedTuple

REPO = Path(__file__).resolve().parents[2]
GAME_CLASS = "steam_app_1245620"  # window class: Elden Ring's Steam app ID
GAME_PROCESS = "eldenring.exe"
NORMAL_SAVE = "ER0000.sl2"

class BenchError(Exception):
    """The measurement can't continue or would be wrong."""

class Setting(NamedTuple):
    help: str
    default: str = ""
    is_path: bool = False  # expand ~, and resolve relative to ER_BENCH_ROOT

SETTINGS = {
    "ER_MOD_DIR": Setting("folder of the mod build under test, with EldenRingRT.dll and RTVegetation.ini", "me3/RT-Batching-dev", True),
    "ER_PROFILE": Setting("ME3 profile that loads the build in ER_MOD_DIR", "me3/er-bench.me3", True),
    "ER_NORT_PROFILE": Setting("the same ME3 profile without EldenRingRT.dll", "me3/er-bench-nort.me3", True),
    "ER_SAVE_DIR": Setting("folder where the game keeps its save files", "", True),
    "ER_WORKSPACE": Setting("Hyprland workspace number the game runs on"),
    "ER_HOME_WORKSPACE": Setting("workspace number to show again after measuring"),
    "ER_OUTPUT": Setting("monitor that shows ER_WORKSPACE, as named by 'hyprctl monitors'"),
    "ER_MENU_FPS": Setting("the title screen runs faster than this, loading screens slower", "150"),
    "ER_ME3": Setting("me3 command", "me3"),
    "ER_LAUNCH_ENV": Setting("optional shell file with extra 'export NAME=value' lines for the game", "", True),
    "ER_NOTICE": Setting("optional command that announces synthetic input; gets the text as its last argument"),
    "ER_PROTON": Setting("'proton' executable that runs the standalone GPU test", "", True),
    "ER_STEAM_DIR": Setting("Steam installation folder", "~/.local/share/Steam", True),
    "ER_XWIN_DIR": Setting("Windows SDK and CRT unpacked by xwin", "~/.cache/cargo-xwin/xwin", True),
}

def read_env_file(path):
    """Read NAME=value lines. Quotes around a value are optional, also when it contains spaces."""
    values = {}
    if not path.is_file():
        return values
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, _, value = line.partition("=")
        name, value = name.strip(), value.strip()
        if name not in SETTINGS:
            raise SystemExit(f"{path}:{number}: unknown setting {name}")
        if len(value) > 1 and value[0] == value[-1] and value[0] in "'\"":
            value = value[1:-1]
        values[name] = value
    return values

def settings(*required, environ=None):
    """All settings that have a value. Exits naming each required one that has none."""
    environ = os.environ if environ is None else environ
    root = Path(os.path.abspath(os.path.expanduser(
        environ.get("ER_BENCH_ROOT") or str(REPO / "artifacts" / "er-bench"))))
    file = root / "bench.env"
    local = read_env_file(file)
    values = {"ER_BENCH_ROOT": str(root)}
    for name, setting in SETTINGS.items():
        value = environ.get(name) or local.get(name) or setting.default
        if value:
            values[name] = str(root / os.path.expanduser(value)) if setting.is_path else value
    missing = [name for name in required if name not in values]
    if missing:
        raise SystemExit("\n".join(
            f"{name} is not set ({SETTINGS[name].help}). Set it in {file} or in the environment."
            for name in missing))
    return values

def save_name(profile):
    """Save file of an ME3 profile. Refuses the normal save, because every launch overwrites the file."""
    if not Path(profile).is_file():
        raise SystemExit(f"ME3 profile not found: {profile}")
    name = tomllib.loads(Path(profile).read_text(encoding="utf-8")).get("savefile", "")
    if not name or name.lower() == NORMAL_SAVE.lower() or name != os.path.basename(name):
        raise SystemExit(f'{profile} needs its own save file, for example savefile = "er-bench.sl2". '
                         "Every launch overwrites it with the baseline, so it must not be a save you play on.")
    return name

def me3_profile_folders():
    """Folders that ME3 lists profiles from: its own, and the one its settings name instead."""
    config = Path(os.environ.get("XDG_CONFIG_HOME") or "~/.config").expanduser() / "me3"
    folders = [config / "profiles"]
    for file in (Path("/etc/me3/me3.toml"), config / "me3.toml"):
        if file.is_file():
            folder = tomllib.loads(file.read_text(encoding="utf-8")).get("profile_dir")
            if folder:
                folders.append(Path(folder))
    return folders

def refuse_shared_save(name, profile):
    """Exit if a profile that isn't one of the benchmark's own uses the save file that every launch overwrites."""
    # er-bench-nort.py puts its profile into ER_PROFILE, so look up the usual one without it.
    usual = settings(environ={key: value for key, value in os.environ.items() if key != "ER_PROFILE"})
    own = {Path(path).resolve() for path in (profile, usual["ER_PROFILE"], usual["ER_NORT_PROFILE"])}
    for folder in me3_profile_folders():
        for other in sorted(folder.glob("*.me3")):
            if other.resolve() in own:
                continue
            try:
                used = tomllib.loads(other.read_text(encoding="utf-8")).get("savefile", "")
            except (OSError, ValueError) as error:
                raise SystemExit(f"Can't tell which save file {other} uses: {error}. Every launch overwrites "
                                 f"{name}, so repair that profile or move it away first.") from None
            if used.lower() == name.lower():  # to a Windows program they are the same file
                raise SystemExit(f"{other} uses the save file {name} too. Every launch overwrites it with the "
                                 "baseline, and the progress made with that profile would be lost. Set another "
                                 f'savefile in {profile}, for example "er-bench.sl2", and rename the files in '
                                 "save-baseline to match.")

def hypr_signature():
    """Newest Hyprland instance; an inherited signature may be from an earlier login."""
    folder = Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}") / "hypr"
    instances = sorted(folder.iterdir(), key=lambda p: p.stat().st_mtime) if folder.is_dir() else []
    if not instances:
        raise SystemExit(f"No running Hyprland instance in {folder}")
    return instances[-1].name

@functools.cache
def desktop_env():
    return {**os.environ, "HYPRLAND_INSTANCE_SIGNATURE": hypr_signature()}

def notice(text):
    """Announce that windows and input are about to be automated. Raises if that fails."""
    command = shlex.split(settings().get("ER_NOTICE", ""))
    if command:
        subprocess.run([*command, text], check=True)
    else:
        subprocess.run(["notify-send", "--app-name=er-bench", "ELDEN RING benchmark", text], check=True)
        time.sleep(2)

def dispatch(call):
    subprocess.run(["hyprctl", "dispatch", call], check=True, env=desktop_env(), stdout=subprocess.DEVNULL)

def show_workspace(number):
    dispatch(f"hl.dsp.focus({{ workspace = {number} }})")

def show_game(workspace):
    show_workspace(workspace)
    dispatch(f'hl.dsp.focus({{ window = "class:{GAME_CLASS}" }})')

def game_window_exists():
    return f"class: {GAME_CLASS}" in subprocess.check_output(["hyprctl", "clients"], env=desktop_env(), text=True)

def game_has_focus():
    window = subprocess.check_output(["hyprctl", "activewindow"], env=desktop_env(), text=True)
    return f"class: {GAME_CLASS}" in (line.strip() for line in window.splitlines())

def press(*codes):
    """Press the keys (Linux input event codes) in order, then release them in reverse.

    The input goes to whatever has the focus, so this refuses if that is not the game."""
    if not game_has_focus():
        raise BenchError("the game does not have the focus, so no key was pressed")
    events = [f"{code}:1" for code in codes] + [f"{code}:0" for code in reversed(codes)]
    subprocess.run(["ydotool", "key", *events], check=True, env=desktop_env())

def game_is_running():
    return subprocess.run(["pgrep", "-x", GAME_PROCESS], stdout=subprocess.DEVNULL).returncode == 0

def screenshot(output, path, scale=None):
    subprocess.run(["grim", "-o", output, *(["-s", str(scale)] if scale else []), str(path)],
                   check=True, env=desktop_env())

def end_game():
    subprocess.run(["pkill", "-x", GAME_PROCESS])

def main(argv):
    match argv:
        case ["env", *required]:
            for name, value in settings(*required).items():
                print(f"export {name}={shlex.quote(value)}")
        case ["save-name", profile]:
            name = save_name(profile)
            refuse_shared_save(name, profile)
            print(name)
        case ["hypr-signature"]:
            print(hypr_signature())
        case ["notice", text]:
            notice(text)
        case _:
            print(__doc__, file=sys.stderr)
            return 64
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
