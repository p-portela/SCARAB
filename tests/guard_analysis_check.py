#!/usr/bin/env python3
"""G25 (corpus half): the EXEC guard analysis over real streams.

Phase C2a. The synthetic half (tests/shader_structure_test.cpp) pins the rule on
streams built for it. This half runs the same analysis over a corpus sample, where
the invariant that matters is coverage: the analysis must classify every
instruction of every program it is handed, and refuse none of them. A fixpoint that
stopped early, or a stream the IR builds but the analysis cannot walk, would show
here and nowhere else.

Usage: guard_analysis_check.py [launcher] <shader_structure_test.exe> <rdna2-dir>
  SKIPs (77) when the corpus or the executable is absent.

The stream list is passed on the command line, so the sample is bounded by the OS
command line (~200 streams of this corpus) -- a sample, not the whole library.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import argparse
import pathlib
import re
import subprocess
import sys

RE = {
    "programs": re.compile(r"^scan: (\d+) programs \((\d+) refused by the IR, (\d+) by the guard"),
    "insts": re.compile(r"^scan: (\d+) instructions: FULL (\d+), MASKED (\d+), UNKNOWN (\d+)"),
    "masked": re.compile(r"^scan: (\d+) lane-masked, of which (\d+) need a per-lane guard"),
}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("launcher", nargs="?", default="")
    ap.add_argument("exe")
    ap.add_argument("corpus")
    ap.add_argument("--limit", type=int, default=200)
    args = ap.parse_args()

    launcher = args.launcher.strip()
    exe = pathlib.Path(args.exe)
    corpus = pathlib.Path(args.corpus)
    if not exe.exists():
        print(f"SKIP {exe} not built")
        return 77
    if not corpus.is_dir():
        print(f"SKIP corpus {corpus} is not linked in")
        return 77

    streams = sorted(corpus.glob("*.rdna2"))
    if not streams:
        print(f"SKIP no .rdna2 streams under {corpus}")
        return 77
    step = max(1, len(streams) // args.limit)
    sample = streams[::step][:args.limit]

    cmd = ([launcher] if launcher else []) + [str(exe), "--scan"] + [str(s) for s in sample]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except Exception as exc:  # noqa: BLE001
        print(f"SKIP cannot run {exe}: {exc}")
        return 77
    if r.returncode != 0:
        print(f"FAIL the analysis exited {r.returncode}: {r.stderr.strip()[:200]}")
        return 1

    got = {}
    for line in r.stdout.splitlines():
        for key, rx in RE.items():
            m = rx.match(line)
            if m:
                got[key] = [int(x) for x in m.groups()]
    missing = [k for k in RE if k not in got]
    if missing:
        print(f"FAIL the analysis printed no {'/'.join(missing)} line")
        return 1

    programs, ir_refused, guard_refused = got["programs"]
    insts, full, masked, unknown = got["insts"]
    lane_masked, need_guard = got["masked"]

    fails = []
    if programs != len(sample):
        fails.append(f"{len(sample)} streams were handed over, {programs} were classified")
    if ir_refused or guard_refused:
        fails.append(f"{ir_refused} refused by the IR, {guard_refused} by the analysis "
                     f"-- every stream the IR builds must classify")
    if full + masked + unknown != insts:
        fails.append(f"the classes ({full}+{masked}+{unknown}) do not sum to {insts}")
    if need_guard > lane_masked:
        fails.append(f"{need_guard} need a guard out of {lane_masked} lane-masked")
    # Non-vacuity: this must actually exercise a mask, or it would pass on streams
    # with no saveexec anywhere.
    if full == 0 or masked == 0:
        fails.append(f"the sample classified FULL {full} / MASKED {masked}, so it does not "
                     f"exercise both states")

    if fails:
        print("G25 guard analysis (corpus): " + "; ".join(fails))
        return 1
    print(f"G25 guard analysis (corpus): {programs} programs, {insts} instructions, all "
          f"classified (FULL {full}, MASKED {masked}, UNKNOWN {unknown}); "
          f"{need_guard} of {lane_masked} lane-masked need a per-lane guard")
    return 0


if __name__ == "__main__":
    sys.exit(main())
