#!/usr/bin/env python3
"""decode_coverage -- how much of the VOP3/VOP3P stream SCARAB now decodes.

This is the measurement behind the VOP3 fix. The gfx1013 decoder refuses a VOP3
whose native modifier bits are set (unless the opcode is on a short allow-list),
so it decodes almost nothing of the console corpus. gfx10_vop3.py decodes those
fields unconditionally -- which is what the working reference gfx10 -> DXIL
recompiler does -- so the class no longer blocks.

It reports, over a corpus: how many instructions are VOP3/VOP3P, how many decode,
and how many carry a modifier (abs/neg/clamp/omod/opsel). The last number is the
direct answer to "how pervasive is the form the PS5 decoder stops on".

    tools/decode_coverage.py <dir-or-files>...   [--sample N]
    tools/decode_coverage.py --selftest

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
import gfx10_vop3 as vop3  # noqa: E402


def words_of(path):
    data = open(path, "rb").read()
    n = len(data) // 4
    return struct.unpack("<%dI" % n, data[:n * 4])


def scan(words):
    """Per-stream decode census."""
    fams = Counter()
    vop3_total = vop3_decoded = 0
    vop3_modspace = vop3_modified = 0
    vop3_sdst = vop3_sdst_bits = 0
    kinds = Counter()
    for i, _n, fam in rc.walk(words):
        fams[fam] += 1
        if fam not in ("VOP3", "VOP3P"):
            continue
        vop3_total += 1
        inst = vop3.decode(words, i)
        if inst is None:
            continue
        vop3_decoded += 1
        raw = vop3.has_modifier_bits(inst)
        if inst["modifier_role"] == "sdst":
            vop3_sdst += 1
            if raw:
                vop3_sdst_bits += 1
        else:
            vop3_modspace += 1
            if raw:
                vop3_modified += 1
        if inst["abs"]:
            kinds["abs"] += 1
        if inst["neg"]:
            kinds["neg"] += 1
        if inst["omod"]:
            kinds["omod"] += 1
        if inst["clamp"]:
            kinds["clamp"] += 1
        if inst["opsel"]:
            kinds["opsel"] += 1
    return (fams, vop3_total, vop3_decoded, vop3_modspace, vop3_modified,
            vop3_sdst, vop3_sdst_bits, kinds)


def selftest():
    # one VOP3 with a neg modifier must count as decoded, in the modifier space,
    # and modified
    r = scan([(0x35 << 26) | (0x101 << 16), (256 << 0) | (1 << 29)])
    fams, total, dec, modspace, mod, sdst, sdst_bits, kinds = r
    assert fams["VOP3"] == 1 and total == 1 and dec == 1, r
    assert modspace == 1 and mod == 1 and sdst == 0, r
    assert kinds["neg"] == 1, kinds
    # a VOP1-in-VOP3 with bits set is an sdst, not a modifier
    r = scan([(0x35 << 26) | (0x182 << 16) | (86 << 8), 256])
    fams, total, dec, modspace, mod, sdst, sdst_bits, kinds = r
    assert modspace == 0 and mod == 0 and sdst == 1, r
    print("decode_coverage selftest: ok")
    return 0


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    if "--selftest" in argv:
        return selftest()
    sample = 0
    args = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--sample":
            sample = int(argv[i + 1]) if i + 1 < len(argv) else 0
            i += 2
            continue
        if a.startswith("--sample="):
            sample = int(a.split("=", 1)[1])
            i += 1
            continue
        args.append(a)
        i += 1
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
    if sample:
        files = files[::max(1, len(files) // sample)][:sample]

    tot = Counter()
    streams_with_modified = 0
    for f in files:
        fams, total, dec, modspace, mod, sdst, sdst_bits, kinds = scan(words_of(f))
        tot["streams"] += 1
        tot["instr"] += sum(fams.values())
        tot["vop3"] += total
        tot["vop3_decoded"] += dec
        tot["modspace"] += modspace
        tot["vop3_modified"] += mod
        tot["sdst"] += sdst
        tot["sdst_bits"] += sdst_bits
        for k, v in kinds.items():
            tot["kind_" + k] += v
        if mod:
            streams_with_modified += 1
    n = max(1, tot["streams"])
    v = max(1, tot["vop3"])
    print("streams                     : %d" % tot["streams"])
    print("instructions (length-aware) : %d" % tot["instr"])
    print("VOP3/VOP3P instructions     : %d (%.1f%% of instructions)"
          % (tot["vop3"], 100.0 * tot["vop3"] / max(1, tot["instr"])))
    print("  decoded by gfx10_vop3     : %d (%.1f%% of VOP3/VOP3P)"
          % (tot["vop3_decoded"], 100.0 * tot["vop3_decoded"] / v))
    print("  in a modifier-field space : %d (%.1f%%), of which bits set %d (%.1f%%)"
          % (tot["modspace"], 100.0 * tot["modspace"] / v,
             tot["vop3_modified"], 100.0 * tot["vop3_modified"] / v))
    print("  in a scalar-dest space    : %d (%.1f%%), of which bits set %d (%.1f%%)"
          % (tot["sdst"], 100.0 * tot["sdst"] / v,
             tot["sdst_bits"], 100.0 * tot["sdst_bits"] / v))
    print("  modifier kinds            : abs=%d neg=%d omod=%d clamp=%d opsel=%d"
          % (tot["kind_abs"], tot["kind_neg"], tot["kind_omod"],
             tot["kind_clamp"], tot["kind_opsel"]))
    print("streams with >=1 modified VOP3 : %d (%.1f%%)"
          % (streams_with_modified, 100.0 * streams_with_modified / n))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
