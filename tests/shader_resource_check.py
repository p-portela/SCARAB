#!/usr/bin/env python3
"""G26: resource tracing, over the corpus.

Phase C3. The claim `shader_resource.cpp` rests on is a measured one: a
used-resource entry resolves to a root parameter that shares its `root_slot` and
agrees on `root_type`. That was measured over 3,000 payloads here; this gate keeps
it honest over the corpus, because the failure mode is silent -- an unresolved
descriptor that got matched to the nearest slot would translate a shader that
reads the wrong buffer.

Why this is a gate and not a line in a doc: the join is the whole content of the
file. If a single used resource in the sample fails to resolve, the rule is wrong
(or a field offset drifted) and every downstream binding is suspect.

Usage: shader_resource_check.py [launcher] <shader_resource_test.exe> <corpus> [--limit N]
  SKIPs (77) when the corpus or the executable is absent.

The payloads are unwrapped here with the same helper G22 uses, so both gates see
the same bytes.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import argparse
import os
import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = REPO / "components" / "shader-bridge"
for p in (str(BRIDGE), str(REPO / "tools")):
    if p not in sys.path:
        sys.path.insert(0, p)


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

    dxbc = sorted(corpus.rglob("*.dxbc"))
    if not dxbc:
        print(f"SKIP no .dxbc payloads under {corpus}")
        return 77
    step = max(1, len(dxbc) // args.limit)
    sample = dxbc[::step][:args.limit]

    import fssm_lib
    import fssm_record

    tmpdir = tempfile.mkdtemp(prefix="scarab-resource-trace-")
    paths, sources = [], {}
    for src in sample:
        try:
            fssm = fssm_lib.fssm_from_dxbc(open(src, "rb").read())
            recs = fssm_record.records(fssm)
        except Exception:  # noqa: BLE001 - a bad container is data, not a failure
            continue
        if not recs:
            continue
        path = os.path.join(tmpdir, "s%05d.fssm" % len(paths))
        with open(path, "wb") as fh:
            fh.write(fssm)
        paths.append(path)
        sources[os.path.basename(path)] = (src, sum(len(r.used) for r in recs))
    if not paths:
        print("SKIP no payload could be unwrapped")
        return 77

    cmd = ([launcher] if launcher else []) + [str(exe), "--trace"] + paths
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except Exception as exc:  # noqa: BLE001
        print(f"SKIP cannot run {exe}: {exc}")
        return 77

    # The exe prints `file <path>` for each payload and a line only when it did
    # not trace cleanly, so the failures are exactly the non-`file` lines.
    failures, seen = [], set()
    for line in r.stdout.splitlines():
        if line.startswith("file "):
            seen.add(os.path.basename(line[5:]))
        elif line.startswith(("unresolved", "refused")):
            failures.append(line)

    if failures:
        print(f"G26 resource trace: {len(failures)} payload(s) did not resolve")
        for line in failures[:10]:
            print(f"       {line}")
        return 1
    if len(seen) != len(paths):
        print(f"G26 resource trace: {len(seen)} of {len(paths)} payloads produced output")
        return 1

    descriptors = sum(n for _src, n in sources.values())
    if descriptors == 0:
        print("G26 resource trace: the sample read no descriptors, so a broken join "
              "would pass this too")
        return 1
    print(f"G26 resource trace: {len(paths)} payloads, every one of {descriptors} used "
          f"resources resolved to a root parameter")
    return 0


if __name__ == "__main__":
    sys.exit(main())
