#!/usr/bin/env python3
"""decoder_gap -- what the gfx1013 recompiler decoder cannot decode in the corpus.

ROADMAP section 3 lists "RDNA2 decoder gaps" as a medium risk and item 5 of the
shader ABI notes asks to extend the gfx1013 decoder to full gfx10.3/RDNA2 forms.
This measures the gap by running a decoder over real console streams and
bucketing its failure reasons, so the answer is a number and a reason list.

The decoder is external: it is the upstream recompiler's `rdna2_recompile
--disasm`, built against that tree, and is not vendored here. Point the tool at
it; if it is absent the tool SKIPs (77) rather than guessing.

    tools/decoder_gap.py --decoder <rdna2_recompile> <dir-or-files>...
    tools/decoder_gap.py --selftest

Measured 2026-11 on the full 25,321-stream corpus, in two rounds. Round 1,
before any fix: **0/120** on the first sample, all `VOP3 source modifiers are not
implemented` -- RDNA2 (gfx10.3) added native abs/neg/omod modifiers the gfx1013
(PS5) decoder rejected, so no real console shader decoded at all. Round 2 added
the structural VOP3 literal rule; round 3 relaxed the perm-lane op_sel check
(FETCH_INACTIVE / BOUND_CTRL live in those fields). Final: **25,321 decoded
(100.0%)**, 0 refusals. docs/isa/decoder-gap.md has the detail. The rate is
coverage, not correctness -- tools/sigdiff.py is the correctness oracle.

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import subprocess
import sys
from collections import Counter

SKIP = 77


def gather(args):
    files = []
    for a in args:
        if os.path.isdir(a):
            files += [os.path.join(a, f) for f in sorted(os.listdir(a))
                      if f.endswith(".rdna2")]
        else:
            files.append(a)
    return files


def reason_of(text):
    for line in text.splitlines():
        if "FAIL" in line:
            return line.split("FAIL", 1)[1].strip()
    return None


def normalize_reason(reason):
    """Collapse the varying parts of a failure string so reasons bucket.

    The decoder's messages embed a program counter, a raw word and opcode ids,
    which differ on every shader; keeping them would make every reason unique and
    the distribution useless. The shape is what matters."""
    import re
    r = reason
    r = re.sub(r" at program counter .*$", "", r)
    r = re.sub(r" raw word .*$", "", r)
    r = re.sub(r"\(words .*\)", "(words ..)", r)
    r = re.sub(r"opcode -?\d+", "opcode N", r)
    r = re.sub(r"operand code \d+", "operand code N", r)
    return r


def run_one(decoder, path, timeout=120):
    try:
        r = subprocess.run([decoder, "--disasm", path], capture_output=True,
                           text=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as ex:
        return "invocation failed: %s" % ex
    return reason_of(r.stdout + r.stderr)


def selftest():
    """Offline: the failure-reason parser and the bucketer, no decoder needed."""
    assert reason_of("x FAIL VOP3 source modifiers are not implemented\n") == \
        "VOP3 source modifiers are not implemented"
    assert reason_of("all good\n") is None
    counts = Counter()
    for text in ("FAIL a", "FAIL a", "FAIL b", "ok"):
        r = reason_of(text)
        counts[r or "<decoded>"] += 1
    assert counts["a"] == 2 and counts["b"] == 1 and counts["<decoded>"] == 1
    print("decoder_gap selftest: ok")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    decoder = None
    files_args = []
    i = 0
    while i < len(argv):
        if argv[i] == "--decoder":
            decoder = argv[i + 1]
            i += 2
            continue
        files_args.append(argv[i])
        i += 1
    if not decoder:
        print("decoder_gap: no --decoder given", file=sys.stderr)
        return SKIP
    if not os.path.exists(decoder):
        print("SKIP (decoder not present: %s)" % decoder)
        return SKIP
    files = gather(files_args)
    if not files:
        print(__doc__, file=sys.stderr)
        return 2
    reasons, decoded = Counter(), 0
    for f in files:
        r = run_one(decoder, f)
        if r is None:
            decoded += 1
        else:
            reasons[normalize_reason(r)] += 1
        if r:
            print("  FAIL %-58s %s" % (os.path.basename(f)[:58], r))
    print()
    print("streams            : %d" % len(files))
    print("decoded ok         : %d (%.1f%%)" % (decoded, 100.0 * decoded / len(files)))
    print("failed             : %d" % (len(files) - decoded))
    for r, n in reasons.most_common():
        print("  %5d  %s" % (n, r))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
