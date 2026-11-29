#!/usr/bin/env python3
"""decoder_blockers -- which single opcode blocks the most streams.

The failure *reasons* from decoder_gap.py are bucketed with their numbers
replaced, which hides whether one opcode blocks 3,000 streams (one line to add)
or 3,000 opcodes block one each (a long tail). This keeps the numbers and ranks
by streams blocked, so the decode work has an order.

    tools/decoder_blockers.py [--decoder PATH] [--corpus DIR] [--top 20]

Stdlib only.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import re
import struct
import subprocess
import sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_BIN = os.path.join(ROOT, "artifacts", "build", "rdna2_recompile")
DEFAULT_CORPUS = os.path.join(ROOT, "artifacts", "rdna2", "rdna2")

# program counters and raw words differ per stream; the opcode/family does not
PC = re.compile(r"at pc 0x([0-9a-f]+)")
WORD = re.compile(r"raw word 0x[0-9a-f]+")
ADDR = re.compile(r"0?x[0-9a-f]{4,}")

# The decoder reports "X opcode is not implemented" with no number, and
# "unknown RDNA instruction family" with no family. Both are read back from the
# word at the reported pc, so the blocker names the thing to implement.
OPCODE_OF = {
    "VOP2": lambda w: (w >> 25) & 0x3F,
    "VOPC": lambda w: (w >> 17) & 0x7F,
    "VOP1": lambda w: (w >> 9) & 0xFF,
    "VOP3": lambda w: (w >> 16) & 0x3FF,
    "VOP3P": lambda w: (w >> 16) & 0x3FF,
    "SOP1": lambda w: (w >> 8) & 0xFF,
    "SOP2": lambda w: (w >> 23) & 0x7F,
    "SOPC": lambda w: (w >> 16) & 0x7F,
    "SOPK": lambda w: (w >> 23) & 0x1F,
    "SMEM": lambda w: (w >> 18) & 0x7F,
    "MUBUF": lambda w: (w >> 18) & 0x7F,
    "MTBUF": lambda w: (w >> 18) & 0x7F,
    "MIMG": lambda w: ((w >> 18) & 0x7F) | ((w & 1) << 7),
    "FLAT": lambda w: (w >> 18) & 0x7F,
    "DS": lambda w: (w >> 17) & 0xFF,
    "VINTRP": lambda w: (w >> 16) & 0x3,
}


def name_blocker(reason, words):
    """Append the opcode/family read from the word at the reported pc, or from
    the raw word the message already carries."""
    if "unknown RDNA instruction family" in reason:
        m = re.search(r"raw word 0x([0-9a-f]+)", reason)
        if m:
            return "%s family=0x%02x" % (reason, (int(m.group(1), 16) >> 26) & 0x3F)
        return reason
    m = PC.search(reason)
    if not m:
        return reason
    idx = int(m.group(1), 16) // 4
    if idx >= len(words):
        return reason
    w = words[idx]
    fam = reason.split()[0]
    if fam in OPCODE_OF:
        return "%s opcode=0x%02x" % (reason, OPCODE_OF[fam](w))
    return reason


def reason_of(text, words):
    for line in text.splitlines():
        if "FAIL" in line:
            r = name_blocker(line.split("FAIL", 1)[1].strip(), words)
            r = WORD.sub("", r)
            # the reported pc is per-stream noise; the tag already names the thing
            r = re.sub(r"\s*at (?:program counter|pc) 0x[0-9a-f]+", "", r)
            return ADDR.sub("0x..", r).strip()
    return None


def main(argv):
    def opt(name, default):
        return argv[argv.index(name) + 1] if name in argv else default
    binary = opt("--decoder", DEFAULT_BIN)
    corpus = opt("--corpus", DEFAULT_CORPUS)
    top = int(opt("--top", "20"))
    files = sorted(os.path.join(corpus, f) for f in os.listdir(corpus)
                   if f.endswith(".rdna2"))
    blocked = Counter()
    ok = 0
    for f in files:
        raw = open(f, "rb").read()
        words = struct.unpack("<%dI" % (len(raw) // 4), raw[:len(raw) // 4 * 4])
        r = subprocess.run([binary, f, "--disasm"], capture_output=True, text=True)
        reason = reason_of(r.stdout + r.stderr, words)
        if reason is None and r.returncode == 0:
            ok += 1
        elif reason is not None:
            blocked[reason] += 1
    print("streams %d   decoded %d   blocked %d" % (len(files), ok, len(files) - ok))
    print("%-62s %s" % ("blocker (numbers kept)", "streams"))
    for reason, n in blocked.most_common(top):
        print("%-62s %d" % (reason[:62], n))
    print("distinct blockers: %d" % len(blocked))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
