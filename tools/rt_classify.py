#!/usr/bin/env python3
"""rt_classify -- how much of the shader corpus actually uses the ray engine.

ROADMAP section 3 flags "XDXR ray-tracing shaders may use console-only
intrinsics with no DXIL equivalent -- could make 1,017 shaders untranslatable"
as a *high* risk, to be answered early. This tool answers it by measuring, not
by reading names.

The RDNA2 ray surface is exactly two instructions -- `image_bvh_intersect_ray`
and `image_bvh64_intersect_ray` (confirmed against the console compiler's own
ISA docs, docs/isa/xbsc-isa-mnemonics.txt). Both are MIMG-family ops, so their
opcode is `((w >> 18) & 0x7f) | ((w & 1) << 7)` on a word whose top bits are
`0x3C` (RdnaImageOpDecoder). There is no separate ray-register file or message
in the ISA, so "does this shader ray-trace" is exactly "does it contain one of
those two ops".

    tools/rt_classify.py <dir-or-files>...     # per-file + aggregate report
    tools/rt_classify.py --selftest

Two independent detectors run and must agree: the length-aware walk
(rdna2_classify.walk) and a flat 4-byte-aligned scan of every word. Agreement is
the point -- a walker misalignment can hide an instruction, a raw scan cannot,
so if the two disagree the length model is suspect on that stream.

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

MIMG_TOP = 0x3C
BVH32_OPCODE = 0xE6   # image_bvh_intersect_ray
BVH64_OPCODE = 0xE7   # image_bvh64_intersect_ray
RAY_OPCODES = {BVH32_OPCODE: "image_bvh_intersect_ray",
               BVH64_OPCODE: "image_bvh64_intersect_ray"}


def mimg_opcode(word):
    return ((word >> 18) & 0x7F) | ((word & 1) << 7)


def mimg_sampler(word1):
    """The sampler field of an MIMG instruction (SGPR base * 4). A ray query does
    not sample, so a real image_bvh_*_intersect_ray carries sampler 0; the vendor
    decoder's own field check rejects sampler > 104 outright. A word that matches
    the family+opcode bits but has a non-zero sampler is not a ray instruction --
    it is a literal constant or a misdecoded word that happens to share the bit
    pattern. Verified on the corpus: every CS_RT*/Raytrace* shader has sampler 0,
    and the only files with a non-zero 'hit' are graphics shaders with no RT.
    """
    return ((word1 >> 21) & 31) * 4


def encode_mimg(opcode):
    """Inverse of mimg_opcode, for synthetic tests: low 7 opcode bits at [24:18],
    opcode bit 7 at bit 0, family bits in the top."""
    return (MIMG_TOP << 26) | ((opcode & 0x7F) << 18) | ((opcode >> 7) & 1)


def words_of(path):
    data = open(path, "rb").read()
    n = len(data) // 4
    return struct.unpack("<%dI" % n, data[:n * 4])


def scan_walk(words):
    """Ray opcodes found by the length-aware walk. Returns (all, confirmed)
    Counters; `confirmed` keeps only hits whose sampler field is 0 (a real ray
    query -- see mimg_sampler)."""
    all_hits, confirmed = Counter(), Counter()
    for i, _n, fam in rc.walk(words):
        if fam != "MIMG":
            continue
        op = mimg_opcode(words[i])
        if op in RAY_OPCODES:
            name = RAY_OPCODES[op]
            all_hits[name] += 1
            w1 = words[i + 1] if i + 1 < len(words) else 0
            if mimg_sampler(w1) == 0:
                confirmed[name] += 1
    return all_hits, confirmed


def scan_raw(words):
    """Ray opcodes found by a flat scan of every aligned word. Returns
    (all, confirmed), same shape as scan_walk."""
    all_hits, confirmed = Counter(), Counter()
    for i, w in enumerate(words):
        if (w >> 26) != MIMG_TOP:
            continue
        op = mimg_opcode(w)
        if op in RAY_OPCODES:
            name = RAY_OPCODES[op]
            all_hits[name] += 1
            w1 = words[i + 1] if i + 1 < len(words) else 0
            if mimg_sampler(w1) == 0:
                confirmed[name] += 1
    return all_hits, confirmed


def classify(path):
    w = words_of(path)
    walk_all, walk_conf = scan_walk(w)
    raw_all, raw_conf = scan_raw(w)
    return {"path": path, "words": len(w),
            "walk": walk_all, "raw": raw_all, "confirmed": raw_conf,
            "uses_ray": sum(raw_conf.values()) > 0,
            "coincidental": sum(raw_all.values()) - sum(raw_conf.values()),
            "agree": dict(walk_conf) == dict(raw_conf)}


def selftest():
    # one image_bvh_intersect_ray (opcode 0xE6), sampler field 0 -> confirmed
    op = encode_mimg(BVH32_OPCODE)
    w = [0xBF810000, op, 0, 0xBF9F0000]
    assert mimg_opcode(op) == BVH32_OPCODE
    assert scan_walk(w)[0]["image_bvh_intersect_ray"] == 1
    assert scan_walk(w)[1]["image_bvh_intersect_ray"] == 1
    assert scan_raw(w)[1]["image_bvh_intersect_ray"] == 1
    # the 64-bit variant
    op64 = encode_mimg(BVH64_OPCODE)
    assert scan_raw([op64, 0])[1]["image_bvh64_intersect_ray"] == 1
    # a non-MIMG word must not be counted at all
    assert sum(scan_raw([0xBF810000, 0x00000000])[0].values()) == 0
    # a matching opcode with a non-zero sampler is a coincidence, not a ray op
    coincident = [encode_mimg(BVH32_OPCODE), (116 // 4) << 21]
    assert scan_raw(coincident)[0]["image_bvh_intersect_ray"] == 1
    assert not scan_raw(coincident)[1]
    print("rt_classify selftest: ok")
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

    total = Counter()
    with_ray = 0
    disagree = 0
    coincidental_files = 0
    for f in files:
        r = classify(f)
        total["streams"] += 1
        total["confirmed"] += sum(r["confirmed"].values())
        total["coincidental"] += r["coincidental"]
        if not r["agree"]:
            disagree += 1
        if r["uses_ray"]:
            with_ray += 1
        elif r["coincidental"]:
            coincidental_files += 1
        if r["uses_ray"]:
            names = ", ".join("%s x%d" % (k, v) for k, v in sorted(r["confirmed"].items()))
            print("  RT %-62s %s" % (os.path.basename(f)[:62], names))
    print()
    print("streams scanned                : %d" % total["streams"])
    print("streams using ray ISA          : %d (%.2f%% of corpus)"
          % (with_ray, 100.0 * with_ray / max(1, total["streams"])))
    print("ray instructions (confirmed)   : %d" % total["confirmed"])
    print("opcode matches with sampler!=0 : %d across %d files (coincidental, not ray)"
          % (total["coincidental"], coincidental_files))
    print("walk/raw disagreements          : %d" % disagree)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
