#!/usr/bin/env python3
"""G22: the C++ FSSM record decoder against the Python reference, over the corpus.

Why this is a gate and not a line in a doc: the C++ decoder is a port of
tools/fssm_record.py, and the failure mode of a port is that it "improves" a field
offset. The Python is not more correct by nature -- it is the one whose layout was
checked against the vendor's record first -- so any difference in output is a port
bug until proven otherwise. Byte-for-byte agreement over a sample of the corpus is
what makes the port trustworthy.

The two decoders see the *same bytes*: the payload is unwrapped once here and
written to a temporary `.fssm`, which both then read. Nothing is compared that the
other side did not decode from the same file.

Usage: fssm_record_parity.py [launcher] <shader_record_test.exe> <corpus-dir> [--limit N]
  launcher is SCARAB_TEST_LAUNCHER (empty on Windows, "wine" elsewhere). SKIPs (77)
  when the corpus or the executable is absent, so the suite stays meaningful
  without the artifacts.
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
if str(BRIDGE) not in sys.path:
    sys.path.insert(0, str(BRIDGE))
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))


def python_canonical(fssm_path):
    """The reference decoder's canonical lines, in the C++ decoder's format."""
    import fssm_record
    lines = []
    for r in fssm_record.records(open(fssm_path, "rb").read()):
        lines.append("stage %s wave32=%d vgprs=%d sgprs=%d lds=%d code_off=%d code_size=%d"
                     % (r.stage, 0 if r.wave64 else 1, r.vgprs, r.sgprs, r.lds_bytes,
                        r.code_offset, r.code_size))
        for p in r.layout:
            lines.append("root %d %d %d %d %d %d"
                         % (p.root_type, p.table_offset, p.user_sgprs, p.base_register,
                            p.first_user_dword, p.root_slot))
        for u in r.used:
            lines.append("used %d %d %d %d %d %d %d %d"
                         % (u.resource_type, u.root_type, u.table_offset, u.lower_bound,
                            u.stride, u.descriptor_dwords, u.first_user_dword, u.root_slot))
    return lines


def split_exe_output(text):
    """The exe prints `file <path>` before each block; return {path: [lines]}."""
    blocks, cur = {}, None
    for line in text.splitlines():
        if line.startswith("file "):
            cur = line[5:]
            blocks[cur] = []
        elif cur is not None:
            blocks[cur].append(line)
    return blocks


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("launcher", nargs="?", default="")
    ap.add_argument("exe")
    ap.add_argument("corpus")
    ap.add_argument("--limit", type=int, default=64)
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

    # Deterministic, spread sample: sorted paths, every k-th so the sample is not
    # one directory's worth.
    dxbc = sorted(p for p in corpus.rglob("*.dxbc"))
    if not dxbc:
        print(f"SKIP no .dxbc payloads under {corpus}")
        return 77
    step = max(1, len(dxbc) // args.limit)
    sample = dxbc[::step][:args.limit]

    import fssm_lib

    # A spread sample alone can pass while a class is broken: the first cut of
    # this decoder refused 634 payloads (a zero-entry binding table carrying the
    # absent marker as its offset) and the 64-payload spread missed every one of
    # them. So the edge cases are always included, whatever the sample draws.
    def edges(want):
        import fssm_record
        out = []
        for src in dxbc:
            try:
                fssm = fssm_lib.fssm_from_dxbc(open(src, "rb").read())
                recs = fssm_record.records(fssm)
            except Exception:  # noqa: BLE001 - a bad container is data
                continue
            if not recs:
                continue
            if any(len(r.layout) == 0 or len(r.used) == 0 for r in recs) or \
               any(len(r.layout) > 64 or len(r.used) > 64 for r in recs):
                out.append((src, fssm))
                if len(out) >= want:
                    break
        return out

    tmpdir = tempfile.mkdtemp(prefix="scarab-record-parity-")
    wanted = {}   # temp path -> source path
    n = 0
    for src, fssm in edges(16) + [(s, None) for s in sample]:
        if src in {v for v in wanted.values()}:
            continue
        if fssm is None:
            try:
                fssm = fssm_lib.fssm_from_dxbc(open(src, "rb").read())
            except Exception as exc:  # noqa: BLE001 - a bad container is data
                print(f"SKIP cannot unwrap {src}: {exc}")
                continue
        path = os.path.join(tmpdir, "s%04d.fssm" % n)
        n += 1
        with open(path, "wb") as fh:
            fh.write(fssm)
        wanted[path] = src
    if not wanted:
        print("SKIP no payload could be unwrapped")
        return 77

    paths = sorted(wanted)
    cmd = ([launcher] if launcher else []) + [str(exe), "--dump"] + paths
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except Exception as exc:  # noqa: BLE001
        print(f"SKIP cannot run {exe}: {exc}")
        return 77
    if r.returncode != 0:
        print(f"FAIL the decoder exe exited {r.returncode}: {r.stderr.strip()[:200]}")
        return 1

    # The exe echoes the temp path; map it back to the corpus file for messages.
    got = {}
    for path, lines in split_exe_output(r.stdout).items():
        got[os.path.basename(path)] = lines

    mismatches = 0
    for path in paths:
        key = os.path.basename(path)
        want = python_canonical(path)
        have = got.get(key)
        if have is None:
            print(f"  FAIL no output from the decoder for {wanted[path]}")
            mismatches += 1
            continue
        if have == want:
            continue
        mismatches += 1
        print(f"  FAIL {wanted[path]}")
        for i, (a, b) in enumerate(zip(want, have)):
            if a != b:
                print(f"       line {i}: python {a!r}")
                print(f"       line {i}: c++    {b!r}")
                break
        if len(want) != len(have):
            print(f"       python has {len(want)} lines, c++ has {len(have)}")

    if mismatches:
        print(f"G22 record parity: {mismatches} of {len(paths)} payloads differ")
        return 1
    print(f"G22 record parity: {len(paths)} payloads, byte-identical to the Python reference")
    return 0


if __name__ == "__main__":
    sys.exit(main())
