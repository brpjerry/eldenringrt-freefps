# SPDX-License-Identifier: BSD-3-Clause
"""Public package layout and ME3 Manager companion-file contract."""
BINARIES = ("EldenRingRT.dll", "RT-Pass-Probe.addon64")
TEMPLATES = ("README.txt", "ReShade.ini", "RTVegetation.ini", "eldenring-rt-batching.me3")
# Files the runtime loads from beside EldenRingRT.dll. ME3 Manager copies only
# these; documentation, notices and checksums stay in the ZIP.
RUNTIME_COMPANIONS = ("RT-Pass-Probe.addon64", "RTVegetation.ini", "ReShade.ini")

def public_native():
    return {"path": BINARIES[0], "load_early": True, "config": sorted(RUNTIME_COMPANIONS)}

def validate_profile(profile):
    if profile.get("start_online") is not False or profile.get("packages"):
        raise ValueError("Public profile must be standalone and offline.")
    if "savefile" in profile:
        raise ValueError("Public profile must not override the game save filename.")
    if profile.get("natives") != [public_native()]:
        raise ValueError("Public profile must load the runtime DLL early and list only its runtime companion files.")
