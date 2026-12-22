#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Summarize RT Pass Probe gpuprofile CSVs: per-frame GPU time by label class.

usage: gpuprof.py <gpuprofile_A.csv> [<gpuprofile_B.csv> ...]
"""
import collections
import csv
import re
import sys

def vegetation(label):
    # "Vesitation" is how the game's shader names spell it.
    return any(name in label for name in ("SpeedTree", "Vesitation", "Grass"))

def classify(label):
    label = re.sub(r" \[\d+x\d+x\d+\]", "", label).removeprefix("SKIPPED ")
    m = re.match(r"(BLAS update|BLAS build|TLAS build) flags=\d+( after (.*))?", label)
    if m:
        after = m.group(3) or ""
        kind = "veg" if vegetation(after) else "skin" if "_Skin" in after else "anim-other" if after else "none"
        return f"{m.group(1)} ({kind})"
    if label.startswith("CS ") and "_Animation" in label:
        return f"CS animation ({'skin' if '_Skin' in label else 'veg' if vegetation(label) else 'other'})"
    if label.startswith("DispatchRays"):
        return "DispatchRays"
    if label.startswith("CS "):
        return "CS other"
    if label.startswith("Graphics"):
        return "Graphics"
    return label[:40]

def load(path):
    """({class: us/frame}, {class: segments/frame}, mean first-to-last span in us, frames)"""
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise SystemExit(f"{path}: no GPU timings")
    time_us, count, span = collections.Counter(), collections.Counter(), {}
    for r in rows:
        name = classify(r["label"])
        start, us = float(r["start_us"]), float(r["us"])
        time_us[name] += us
        count[name] += 1
        low, high = span.get(r["frame"], (start, start + us))
        span[r["frame"]] = (min(low, start), max(high, start + us))
    n = len(span)
    return ({k: v / n for k, v in time_us.items()}, {k: v / n for k, v in count.items()},
            sum(high - low for low, high in span.values()) / n, n)

def main(paths):
    if not paths:
        print(__doc__, file=sys.stderr)
        return 64
    res = [load(p) for p in paths]
    keys = sorted(set().union(*[r[0] for r in res]), key=lambda k: -max(r[0].get(k, 0) for r in res))
    print(f"{'class':34}" + "".join(f"{'ms/frame':>10}{'n/frame':>9}" for _ in res))
    for k in keys:
        print(f"{k:34}" + "".join(f"{r[0].get(k, 0) / 1000:10.3f}{r[1].get(k, 0):9.1f}" for r in res))
    print(f"{'SUM of segments':34}" + "".join(f"{sum(r[0].values()) / 1000:10.3f}{'':9}" for r in res))
    print(f"{'span, first to last (and frames)':34}" + "".join(f"{r[2] / 1000:10.3f}{r[3]:9d}" for r in res))
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
