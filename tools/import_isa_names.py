#!/usr/bin/env python3
"""import_isa_names -- rewrite the ISA name tables from the reference decoder.

The tables in `rdna2_classify.py` were transcribed by hand, and hand-transcribed
tables are wrong: SOP1 was shifted by three (so `s_mov_b64` decoded as
`s_not_b32` and was emitted as a bitwise NOT), and the whole VOP2 space was
misnamed. Nothing caught it, because the C++ emitter's tables are *generated*
from the Python ones -- two copies of the same mistake agree perfectly.

So the tables are parsed out of the reference decoder (VIctory, GPL-3.0, the
sibling project that runs real RDNA2 shaders) exactly like SOP2/SOPK already
were, and the parse is repeatable:

    tools/import_isa_names.py           # rewrite the tables in rdna2_classify.py
    tools/import_isa_names.py --check   # fail if they drift from the reference

Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
REFERENCE = os.path.join(os.path.dirname(ROOT), "VIctory", "crates", "victory-shader",
                         "src", "gfx10", "opcodes.rs")
TARGET = os.path.join(ROOT, "components", "shader-bridge", "rdna2_classify.py")

# family -> (Python table name, comment describing what it holds)
FAMILIES = (
    ("SOPP", "SOPP_NAMES", "scalar program control"),
    ("SOP1", "SOP1_NAMES", "scalar one-source"),
    ("SOP2", "SOP2_NAMES", "scalar two-source"),
    ("SOPC", "SOPC_NAMES", "scalar compare (writes SCC only)"),
    ("SOPK", "SOPK_NAMES", "scalar with a 16-bit immediate"),
    ("VOP1", "VOP1_NAMES", "vector one-source"),
    ("VOP2", "VOP2_NAMES", "vector two-source"),
    ("VOPC", "VOPC_NAMES", "vector compare (writes a lane mask)"),
    ("VOP3", "VOP3_NAMES", "vector, three-source encoding"),
    ("VOP3P", "VOP3P_NAMES", "vector, packed"),
    ("SMEM", "SMEM_NAMES", "scalar memory"),
)


def parse_reference(path=REFERENCE):
    """{family: {opcode: NAME}} straight from the reference's tables."""
    text = open(path).read()
    out = {}
    for name, body in re.findall(r"const (\w+): &\[\(u16, &str\)\] = &\[(.*?)\n\];",
                                 text, re.S):
        out[name] = {int(op, 16): nm.upper()
                     for op, nm in re.findall(r'\(0x([0-9a-fA-F]+),\s*"([^"]+)"\)', body)}
    missing = [fam for fam, _, _ in FAMILIES if fam not in out]
    if missing:
        raise SystemExit("reference has no table for: %s" % ", ".join(missing))
    return out


def render(tables):
    """The text of each table, keyed by Python name, laid out one line per four."""
    blocks = {}
    for fam, pyname, what in FAMILIES:
        table = tables[fam]
        lines = ["# %s (%s): %d opcodes, parsed from the reference decoder." % (pyname, what, len(table)),
                 "%s = {" % pyname]
        keys = sorted(table)
        for i in range(0, len(keys), 4):
            row = ", ".join('%d: "%s"' % (k, table[k]) for k in keys[i:i + 4])
            lines.append("    %s," % row)
        lines.append("}")
        blocks[pyname] = "\n".join(lines)
    return blocks


def main(argv):
    tables = parse_reference()
    blocks = render(tables)
    text = open(TARGET).read()
    for pyname, block in blocks.items():
        # the block owns the comment line above it too, or every run adds one more
        pattern = re.compile(r"^(?:# %s \([^\n]*\n)?%s = \{.*?^\}\n?" % (pyname, pyname),
                             re.S | re.M)
        if pattern.search(text):
            text = pattern.sub(lambda _m, b=block: b + "\n", text)
        else:
            text += "\n\n" + block + "\n"
    if "--check" in argv:
        current = open(TARGET).read()
        if current != text:
            print("STALE: the name tables in rdna2_classify.py do not match the "
                  "reference (run tools/import_isa_names.py)", file=sys.stderr)
            return 1
        print("import_isa_names: up to date")
        return 0
    open(TARGET, "w").write(text)
    print("rewrote %d tables in %s (%d opcodes)"
          % (len(blocks), TARGET, sum(len(t) for t in tables.values())))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
