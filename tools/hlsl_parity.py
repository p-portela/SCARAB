#!/usr/bin/env python3
"""hlsl_parity -- the C++ emitter must produce the Python emitter's exact text.

The Python (`tools/hlsl_emit.py`) is the implementation whose operand layout was
measured and whose interface has been diffed against real containers. The C++
(`components/shader-bridge/src/shader_emit.cpp`) is the port the layer will use.
This runs both over the same containers and fails on any difference, including
the wording of a withheld body: a refusal is part of the output.

    tools/hlsl_parity.py <shaders-dir> --exe <hlsl_emit_test.exe>
                         [--launcher <wine>] [--limit N] [--verbose]

Exit 0 only when something was compared and nothing differed. Part of SCARAB
(GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import glob
import os
import subprocess
import sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))

import hlsl_emit  # noqa: E402
import sigdiff  # noqa: E402

SKIP = 77


def python_emit(path):
    """(text, None) or (None, reason) -- the same contract as the C++ binary."""
    try:
        return hlsl_emit.emit(path, check=True), None
    except (hlsl_emit.EmitterError, sigdiff.ContainerError) as ex:
        return None, str(ex)


def cxx_emit_batch(exe, launcher, files, workdir):
    """{path: (text, None) | (None, reason)} from one process for the whole list.

    One wine start per container costs more than the emit; a corpus run needs the
    batch mode or it takes an afternoon.
    """
    list_path = os.path.join(workdir, "containers.txt")
    out_path = os.path.join(workdir, "emitted.txt")
    with open(list_path, "w") as fh:
        fh.write("\n".join(files) + "\n")
    cmd = ([launcher] if launcher else []) + [exe, "--batch", list_path, out_path]
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=1800)
    except subprocess.TimeoutExpired:
        raise SystemExit("FAIL: the C++ batch run timed out")
    if r.returncode != 0:
        raise SystemExit("FAIL: the C++ batch run exited %d: %s"
                         % (r.returncode, r.stderr.decode("latin1")[-400:]))

    results = {}
    with open(out_path, "rb") as fh:
        raw = fh.read()
    at = 0
    while at < len(raw):
        eol = raw.find(b"\n", at)
        if eol < 0:
            break
        header = raw[at:eol].decode("latin1")
        at = eol + 1
        if not header.startswith("@@ "):
            raise SystemExit("FAIL: bad batch record: %r" % header[:120])
        path, status, count = header[3:].rsplit(" ", 2)
        payload = raw[at:at + int(count)]
        at += int(count) + 1
        if status == "ok":
            results[path] = (payload.decode("latin1"), None)
        else:
            results[path] = (None, payload.decode("latin1"))
    return results


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    root = argv[0]
    exe = argv[argv.index("--exe") + 1] if "--exe" in argv else None
    launcher = argv[argv.index("--launcher") + 1] if "--launcher" in argv else ""
    limit = int(argv[argv.index("--limit") + 1]) if "--limit" in argv else None
    verbose = "--verbose" in argv

    if not exe or not os.path.exists(exe):
        print("SKIP: build hlsl_emit_test first (%s)" % exe, file=sys.stderr)
        return SKIP
    files = sorted(glob.glob(os.path.join(root, "**", "*.dxbc"), recursive=True))
    if not files:
        print("SKIP: no containers under %s" % root, file=sys.stderr)
        return SKIP
    if limit:
        files = files[:limit]

    # The C++ tables are generated from the Python ones; a stale header would make
    # every refusal message differ for a reason nobody wants to debug.
    gen = subprocess.run([sys.executable, os.path.join(HERE, "gen_isa_names.py"), "--check"],
                         capture_output=True, text=True)
    if gen.returncode != 0:
        print("FAIL: the generated ISA tables are stale\n" + gen.stderr, file=sys.stderr)
        return 1

    import tempfile
    identical = 0
    both_refused = 0
    mismatches = []
    withheld = 0
    reasons = Counter()

    with tempfile.TemporaryDirectory() as workdir:
        cxx = cxx_emit_batch(exe, launcher, files, workdir)

    for path in files:
        want, why_py = python_emit(path)
        got, why_cxx = cxx.get(path, (None, "the C++ batch produced no record"))
        if want is not None and got is not None:
            if want == got:
                identical += 1
                if hlsl_emit.WITHHELD in want:
                    withheld += 1
                    reasons[want.split(hlsl_emit.WITHHELD, 1)[1].strip()[:56]] += 1
            else:
                mismatches.append((path, "text differs", want, got))
        elif want is None and got is None:
            both_refused += 1
            reasons["refused: " + why_py[:48]] += 1
        else:
            mismatches.append((path, "python %s / C++ %s"
                               % ("refused" if want is None else "emitted",
                                  "refused" if got is None else "emitted"),
                               want or why_py, got or why_cxx))

    total = identical + both_refused + len(mismatches)
    print("compared %d containers: %d identical, %d refused by both (%d with a "
          "withheld body), %d mismatch(es)"
          % (total, identical, both_refused, withheld, len(mismatches)))
    for path, what, a, b in mismatches[:3]:
        print("\nMISMATCH %s: %s\n--- python ---\n%s\n--- C++ ---\n%s"
              % (os.path.basename(path), what, (a or "")[:1200], (b or "")[:1200]))
    if verbose:
        for r, n in reasons.most_common(12):
            print("  %-56s %d" % (r, n))
    return 0 if total and not mismatches else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
