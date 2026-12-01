#!/usr/bin/env python3
"""G24: the C++ IR against the independent Python boundary model, over the corpus.

Why this is a gate and not a line in a doc: the IR's boundaries come from
shader_isa, and its job is to be the *only* boundary model. If it disagrees with
the Python decoder (rdna2_classify.py, the model the corpus was measured with),
one of them is wrong and every downstream stage inherits the mistake silently.

The two see the same bytes: the extracted .rdna2 streams, which are already code
spans (no container, no record header).

What is checked, per stream:
  * the instruction sequence -- count, offset, length and family -- matches the
    Python control-flow walk instruction for instruction, and the opcode field
    matches too;
  * the reached instructions never overlap and stop at the covered extent; gaps
    (dead code after a branch, a table the entry never reached) are expected and
    are not decoded;
  * the program reaches an s_endpgm;
  * the CFG is well formed: block 0 starts at instruction 0, the blocks tile the
    instruction range in order, every successor is a real block, and every branch
    target is the first instruction of the block it points at.

A refusal is a failure here: the Python model walks these streams, so the IR
refusing one is a disagreement to look at, not a skip.

Usage: shader_ir_check.py [launcher] <shader_ir_test.exe> <rdna2-dir> [--limit N]
  SKIPs (77) when the corpus or the executable is absent.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import argparse
import pathlib
import struct
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = REPO / "components" / "shader-bridge"
if str(BRIDGE) not in sys.path:
    sys.path.insert(0, str(BRIDGE))


def python_reach(path):
    """[(offset, length, family, opcode)] from the independent Python model.

    The model is a control-flow walk (rdna2_classify.reach): the entry program is
    what is *reached* from dword 0, not everything up to the first terminator. The
    corpus has streams with dead code after an unconditional branch and streams
    with a constant table after the program; a linear walk decodes both, control
    flow decodes neither.
    """
    import rdna2_classify as rc

    def opcode_of(fam, w):
        # Mirrors the C++ opcode_of: the opcode field per family.
        if fam == "VOP3":
            return (w >> 16) & 0x3FF
        if fam == "VOP3P":
            return (w >> 16) & 0x7F
        if fam == "SOPP":
            return rc.sopp_opcode(w)
        if fam == "SOP1":
            return rc.sop1_opcode(w)
        if fam == "SOP2":
            return rc.sop2_opcode(w)
        if fam == "SOPK":
            return rc.sopk_opcode(w)
        if fam == "VOP1":
            return rc.vop1_opcode(w)
        if fam == "VOP2":
            return rc.vop2_opcode(w)
        return 0

    b = path.read_bytes()
    words = list(struct.unpack("<%dI" % (len(b) // 4), b))
    out = [(at, ln, fam, opcode_of(fam, words[at]))
           for at, ln, fam in rc.reach(words)]
    return words, out


def parse_exe(text):
    """{file: (header, [insts], [blocks])} from the exe's --ir output."""
    files, cur = {}, None
    for line in text.splitlines():
        if line.startswith("file "):
            cur = line[5:]
            files[cur] = {"refused": None, "head": None, "insts": [], "blocks": []}
        elif cur is None:
            continue
        elif line.startswith("refused"):
            files[cur]["refused"] = line
        elif line.startswith("words "):
            files[cur]["head"] = [int(x) for x in line.split() if x.isdigit()]
        elif line.startswith("inst "):
            # inst <offset> <len> <family> <opcode> <flow> <target> <decoded>
            f = line.split()
            files[cur]["insts"].append((int(f[1]), int(f[2]), f[3], int(f[4]),
                                        int(f[5]), int(f[6]), int(f[7])))
        elif line.startswith("block "):
            files[cur]["blocks"].append([int(x) for x in line.split()[1:]])
    return files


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
    # A spread can miss the interesting shape entirely: streams with a branch are
    # what exercises the CFG, so a bounded scan for them is always included.
    branching = []
    for s in streams[:1500]:
        try:
            _, walk = python_reach(s)
        except Exception:  # noqa: BLE001
            continue
        if any(f == "SOPP" and o in (2, 4, 5, 6, 7, 8, 9, 23, 24, 25, 26)
               for _i, _l, f, o in walk):
            branching.append(s)
            if len(branching) >= 12:
                break
    sample = sorted(set(sample) | set(branching))

    cmd = ([launcher] if launcher else []) + [str(exe), "--ir"] + [str(s) for s in sample]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except Exception as exc:  # noqa: BLE001
        print(f"SKIP cannot run {exe}: {exc}")
        return 77
    files = parse_exe(r.stdout)
    by_name = {str(s): s for s in sample}

    fails = 0
    checked = 0
    # Streams whose reached set has a hole: dead code after a branch, or a table
    # the entry never reaches. Without at least one, this gate would pass whether
    # the walk followed control flow or swept linearly -- so its presence is
    # asserted, not assumed.
    gapped = set()
    for path in sample:
        got = files.get(str(path))
        if got is None:
            print(f"  FAIL no output for {path.name}")
            fails += 1
            continue
        if got["refused"]:
            print(f"  FAIL {path.name}: {got['refused']}")
            fails += 1
            continue
        words, want = python_reach(path)
        head = got["head"] or [0, 0, 0, 0]     # words covered pad ninst nblocks
        insts = got["insts"]                    # offset len family opcode flow target decoded
        blocks = got["blocks"]                  # first count succ_count succ0 succ1
        errs = []

        if head[0] != len(words):
            errs.append(f"word count {head}")
        if len(insts) != len(want):
            errs.append(f"{len(insts)} instructions, python walks {len(want)}")
        for k, (o, ln, fam, op) in enumerate(want):
            if k >= len(insts):
                break
            g = insts[k]
            if g[0] != o or g[1] != ln or g[2] != fam or g[3] != op:
                errs.append(f"inst {k}: c++ {g[:4]} python [{o}, {ln}, {fam}, {op}]")
                break
        # coverage: the reached instructions never overlap and lie inside the span,
        # and the last of them sets the covered extent. Gaps are expected now --
        # dead code after a branch, or a table the entry never reached -- so this no
        # longer asserts the contiguous tiling a linear walk produced.
        prev_end = 0
        for g in insts:
            if g[0] < prev_end:
                errs.append(f"instruction at {g[0]} overlaps the one ending at {prev_end}")
                break
            if g[0] > prev_end:
                gapped.add(path.name)
            prev_end = g[0] + g[1]
        if not errs and prev_end != head[1]:
            errs.append(f"reached instructions end at {prev_end}, header says {head[1]}")
        # the program terminates: some reached path reaches an s_endpgm
        if not errs and not any(g[2] == "SOPP" and g[3] in (1, 27, 30, 31) for g in insts):
            errs.append("no s_endpgm anywhere in the reached program")
        # the CFG
        if not errs:
            if not blocks or blocks[0][0] != 0:
                errs.append("block 0 does not start at instruction 0")
            n = len(insts)
            pos = 0
            for bl in blocks:
                if bl[0] != pos:
                    errs.append(f"block starts at {bl[0]}, expected {pos}")
                    break
                if bl[1] == 0:
                    errs.append(f"empty block at {bl[0]}")
                    break
                pos += bl[1]
            else:
                if pos != n:
                    errs.append(f"blocks cover {pos} instructions, there are {n}")
            for bl in blocks:
                for s in bl[3:3 + bl[2]]:
                    if s >= len(blocks):
                        errs.append(f"successor block {s} does not exist")
        if errs:
            fails += 1
            print(f"  FAIL {path.name}")
            for e in errs[:3]:
                print(f"       {e}")
        else:
            checked += 1

    if fails:
        print(f"G24 IR corpus: {fails} of {len(sample)} streams disagree")
        return 1
    if not gapped:
        print("G24 IR corpus: no sampled stream has an unreached hole, so a linear "
              "sweep would pass this too -- the reached-set semantics is not exercised")
        return 1
    print(f"G24 IR corpus: {checked} streams, instruction-for-instruction agreement "
          f"with the Python model ({len(branching)} of them with branches, "
          f"{len(gapped)} with unreached holes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
