"""Which opcode would buy the most shaders, and how far do we get?

A refusal now carries its position ("... at instruction 412/620"), so this can
report two things the withheld count cannot:

  depth      how far into each shader the emitter reaches before refusing --
             the only signal that moves while coverage is still incomplete;
  blockers   the shaders that are one opcode away from emitting. "Add this k
             opcodes and these N shaders translate" is the roadmap, ranked.

  tools/emit_depth.py [--exe <hlsl_emit_test.exe>] [--launcher <wine>] [--top 15]
"""
import os
import re
import subprocess
import sys
import tempfile
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
EXE = os.path.join(ROOT, "build", "tests", "hlsl_emit_test.exe")
SHADERS = os.path.join(ROOT, "artifacts", "shaders")
POS = re.compile(r" at instruction (\d+)/(\d+)")


def emit_all(exe, launcher, workdir):
    files = []
    for dirpath, _dirs, names in os.walk(SHADERS):
        files += [os.path.join(dirpath, n) for n in names if n.endswith(".dxbc")]
    files.sort()
    lst = os.path.join(workdir, "list.txt")
    out = os.path.join(workdir, "out.txt")
    open(lst, "w").write("\n".join(files) + "\n")
    cmd = ([launcher] if launcher else []) + [exe, "--batch", lst, out]
    subprocess.run(cmd, check=True, capture_output=True)
    records = {}
    raw = open(out, "rb").read()
    at = 0
    while at < len(raw):
        eol = raw.find(b"\n", at)
        header = raw[at:eol].decode("latin1")
        at = eol + 1
        path, status, count = header[3:].rsplit(" ", 2)
        payload = raw[at:at + int(count)].decode("latin1")
        at += int(count) + 1
        records[path] = (status, payload)
    return records


def main(argv):
    launcher = argv[argv.index("--launcher") + 1] if "--launcher" in argv else ""
    exe = argv[argv.index("--exe") + 1] if "--exe" in argv else EXE
    top = int(argv[argv.index("--top") + 1]) if "--top" in argv else 15
    if not os.path.exists(exe):
        print("build hlsl_emit_test first (%s)" % exe, file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory() as workdir:
        records = emit_all(exe, launcher, workdir)

    emitted = sum(1 for s, t in records.values()
                  if s == "ok" and "entry point withheld" not in t)
    withheld = [p for p, (s, t) in records.items() if "entry point withheld" in t]
    depths = []
    blockers = Counter()
    for p in withheld:
        body = records[p][1]
        reason = body.split("entry point withheld:", 1)[1].strip()
        m = POS.search(reason)
        if m:
            depths.append((int(m.group(1)), int(m.group(2))))
        # the blocker is the reason with its position and trailing word stripped
        key = re.sub(r" at instruction \d+/\d+", "", reason)
        key = re.sub(r": word 0x[0-9a-f]+$", "", key)
        blockers[key[:70]] += 1

    print("containers %d: %d translated, %d withheld" % (len(records), emitted, len(withheld)))
    if depths:
        frac = [d / t for d, t in depths if t]
        frac.sort()
        mean = sum(frac) / len(frac)
        pct = lambda q: frac[min(len(frac) - 1, int(q * len(frac)))] * 100
        print("refusal depth (share of the body reached): mean %.0f%%, median %.0f%%, "
              "p10 %.0f%%, max %.0f%%" % (mean * 100, pct(0.5), pct(0.1), pct(1.0)))
        last = sum(1 for d, t in depths if t and d == t)
        print("refused on the final instruction: %d (these are one opcode from emitting)"
              % (last))
    print("\nranked blockers (shaders whose *first* unmodelled instruction is this):")
    for reason, n in blockers.most_common(top):
        print("  %-66s %d" % (reason, n))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
