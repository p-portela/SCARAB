#!/usr/bin/env python3
"""mesh_classify -- measure the mesh / amplification surface of the corpus.

ROADMAP phase 2 places mesh + amplification coverage next to RT: 8,894 payloads
(SM 6.5) that a PC target must accept, and the upstream recompiler's mesh path is
sized for PS5 push-constants, not D3D12's DispatchMesh. This measures how big the
surface is and what the ISA side of it looks like, so the coverage work has
numbers.

Counts are structural and alignment-tolerant where it matters: the stage comes
from the shader name prefix, and the ISA facts are the presence of families whose
encodings are unambiguous -- `s_barrier` (SOPP opcode 10), `s_sendmsg` (SOPP 16),
and LDS traffic (`DS` family). The walker's exact instruction *counts* are not
trustworthy yet (docs/isa/shader-isa-notes.md sections 4-5) but the presence of a
family is, so only presence is reported.

    tools/mesh_classify.py <dir-or-files>...     # stage + ISA surface report
    tools/mesh_classify.py --selftest

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import struct
import sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
import rdna2_classify as rc  # noqa: E402

MESH_PREFIXES = ("MS", "MSNC", "MSR", "AMS", "AMSNC", "APS", "MST", "MSTS", "MSND")
SOPP_BARRIER = 10
SOPP_SENDMSG = 16


def stage_of(name):
    return name.split("_")[0]


def words_of(path):
    data = open(path, "rb").read()
    n = len(data) // 4
    return struct.unpack("<%dI" % n, data[:n * 4])


def scan(words):
    """Presence counts of the mesh-relevant ISA surface in one stream."""
    out = {"barriers": 0, "sendmsg": 0, "lds": 0, "sendmsg_imm": Counter()}
    for i, _n, fam in rc.walk(words):
        if fam == "SOPP":
            op = rc.sopp_opcode(words[i])
            if op == SOPP_BARRIER:
                out["barriers"] += 1
            elif op == SOPP_SENDMSG:
                out["sendmsg"] += 1
                out["sendmsg_imm"][words[i] & 0xFFFF] += 1
        elif fam == "DS":
            out["lds"] += 1
    return out


def selftest():
    # MS_ name, one barrier, one sendmsg (imm 0x9), one DS op
    w = [0xBF8A0000, 0xBF900009, 0x36 << 26, 0x0, 0xBF810000]
    r = scan(w)
    assert r["barriers"] == 1 and r["sendmsg"] == 1 and r["lds"] == 1, r
    assert r["sendmsg_imm"][0x9] == 1, r
    assert stage_of("MSNC_VS_Thing_1_Wrapped.abc.rdna2") == "MSNC"
    print("mesh_classify selftest: ok")
    return 0


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    if "--selftest" in argv:
        return selftest()
    files = []
    for a in args:
        if os.path.isdir(a):
            files += [os.path.join(a, f) for f in sorted(os.listdir(a))
                      if f.endswith(".rdna2")]
        else:
            files.append(a)
    if not files:
        print(__doc__, file=sys.stderr)
        return 2
    stages = Counter()
    mesh = 0
    tot = Counter()
    imm = Counter()
    for f in files:
        st = stage_of(os.path.basename(f))
        stages[st] += 1
        if st in MESH_PREFIXES:
            mesh += 1
            r = scan(words_of(f))
            tot["barriers"] += r["barriers"]
            tot["sendmsg"] += r["sendmsg"]
            tot["lds"] += r["lds"]
            tot["streams_with_barrier"] += 1 if r["barriers"] else 0
            tot["streams_with_lds"] += 1 if r["lds"] else 0
            imm.update(r["sendmsg_imm"])
    print("streams: %d" % len(files))
    print("mesh/AS (MS*/AMS*/APS): %d (%.1f%%)" % (mesh, 100.0 * mesh / max(1, len(files))))
    print("stage histogram (top 16):", dict(stages.most_common(16)))
    print()
    print("mesh/AS ISA surface (presence):")
    print("  s_barrier            : %d across %d streams" % (tot["barriers"], tot["streams_with_barrier"]))
    print("  LDS (DS family) ops  : %d across %d streams"
          % (tot["lds"], tot["streams_with_lds"]))
    print("  s_sendmsg            : %d" % tot["sendmsg"])
    print("  s_sendmsg imm16 (raw, semantics NOT claimed): %s"
          % [hex(k) for k, _ in imm.most_common(8)])
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
