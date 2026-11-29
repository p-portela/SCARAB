#!/usr/bin/env python3
"""Find the FIRST instruction boundary where our walk and the vendor disagree.

The vendor boundaries come from xbsc_boundaries (prefix probing). Prints the words
around the divergence with our family/length so the rule can be identified.
"""
import os
import struct
import sys

ROOT = os.path.expanduser("~/Documents/gta6/scarab")
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
import rdna2_classify as rc          # noqa: E402
import xbsc_boundaries as xb         # noqa: E402


def analyse(path):
    raw = open(path, "rb").read()
    words = list(struct.unpack("<%dI" % (len(raw) // 4), raw[:len(raw) // 4 * 4]))
    ours = list(rc.walk(words))
    oset = set(i for i, _l, _f in ours)
    vend = xb.vendor_boundaries(words, "/tmp/bnd-an")
    if oset == vend:
        print("  %s: EXACT (%d)" % (os.path.basename(path)[:40], len(oset)))
        return True
    first = min((oset ^ vend))
    print("  %s: ours %d vendor %d, first divergence at word %d (%s)"
          % (os.path.basename(path)[:40], len(oset), len(vend), first,
             "we split, vendor didn't" if first in oset else "vendor split, we didn't"))
    print("    vendor boundaries near: %s"
          % sorted(b for b in vend if abs(b - first) <= 8))
    print("    word | ours(len,fam)   | value")
    for i in range(max(0, first - 6), min(len(words), first + 8)):
        mark = "<-- " if i == first else "    "
        print("    %4d | %-14s | 0x%08x %s"
              % (i, str(rc.instr_length(words, i)) if i in oset else "-",
                 words[i], mark))
    return False


def main(paths):
    exact = 0
    for p in paths:
        if analyse(p):
            exact += 1
    print("exact: %d/%d" % (exact, len(paths)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
