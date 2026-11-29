#!/usr/bin/env python3
"""phase1_probe -- run one shader through the whole pipeline and name the blocker.

ROADMAP phase 1: close the loop once, on the simplest shader, so everything after
is repetition. This probe walks that loop stage by stage for a single shader and
reports, for each stage, whether it runs today and the evidence. It does not fake
anything: where a stage is not built, it says so with the concrete reason.

Stages
  1  FSSM -> RDNA2          done: unwrap the container, report the code span
  2  RDNA2 -> IR (decode)   blocked: the gfx1013 decoder rejects RDNA2 VOP3 source
                            modifiers in ~every shader (docs/isa/decoder-gap.md),
                            and the boundary model is unfitted
                            (docs/isa/shader-isa-notes.md sections 4-5)
  3  IR -> HLSL             not built: no emitter (needs stage 2)
  4  HLSL -> DXIL (DXC)     ready: proven by gate G6 (dxc_emit_test)
  5  interface oracle       ready: tools/sigdiff.py compares ISG1/OSG1/SFI0/PSV0
                            against the console container (needs stage 4 output)

    tools/phase1_probe.py <container.dxbc>
    tools/phase1_probe.py --decoder <rdna2_recompile> <container.dxbc>
    tools/phase1_probe.py --selftest

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
import fssm_bindings  # noqa: E402


def stage_from_name(name):
    tok = name.split("_", 1)[0]
    mesh = {"MS", "MSNC", "MSR", "MST", "MSTS"}
    asm = {"APS", "AMS", "AMSNC"}
    if tok in mesh:
        return "ms"
    if tok in asm:
        return "as"
    return {"VS": "vs", "PS": "ps", "GS": "gs", "HS": "hs", "DS": "ds",
            "CS": "cs"}.get(tok, "unknown")


def probe(container, decoder=None):
    rows = []
    # -- stage 1: FSSM -> RDNA2 ------------------------------------------------
    payload = fssm_bindings.load_payload(container)
    r = fssm_bindings.parse(payload)
    rows.append(("1 FSSM -> RDNA2", "DONE",
                 "%d code words, version 0x%x, stage %s, name %s"
                 % (r["codeWords"], r["fssmVersion"],
                    stage_from_name(r["name"]), r["name"])))

    # -- stage 2: RDNA2 -> IR --------------------------------------------------
    if decoder:
        sys.path.insert(0, HERE)
        import decoder_gap
        code = payload[struct.unpack_from("<Q", payload, 0xC0)[0] + 0x10:
                       struct.unpack_from("<Q", payload, 0xC0)[0] + 0x10 +
                       (struct.unpack_from("<Q", payload, 0xC8)[0] - 0x10)]
        with tempfile.NamedTemporaryFile(suffix=".rdna2", delete=False) as fh:
            fh.write(code)
            tmp = fh.name
        reason = decoder_gap.run_one(decoder, tmp)
        os.unlink(tmp)
        if reason is None:
            rows.append(("2 RDNA2 -> IR", "DONE", "decoder accepted the stream"))
        else:
            rows.append(("2 RDNA2 -> IR", "BLOCKED", reason))
    else:
        rows.append(("2 RDNA2 -> IR", "BLOCKED",
                     "gfx1013 decoder rejects RDNA2 VOP3 source modifiers "
                     "(docs/isa/decoder-gap.md); pass --decoder to observe it"))
    rows.append(("2b boundary model", "BLOCKED",
                 "walker instruction lengths unfitted: 6.4% count agreement on a "
                 "fair sample (docs/isa/shader-isa-notes.md section 5)"))

    # -- stages 3-5 -----------------------------------------------------------
    rows.append(("3 IR -> HLSL", "NOT BUILT", "no emitter; depends on stage 2"))
    rows.append(("4 HLSL -> DXIL", "READY",
                 "gate G6 (dxc_emit_test) compiles HLSL to real DXIL locally"))
    rows.append(("5 interface oracle", "READY",
                 "tools/sigdiff.py compares ISG1/OSG1/SFI0/PSV0 vs the console "
                 "container; needs stage 4 output"))
    return rows


def selftest():
    assert stage_from_name("MSNC_VS_x_Wrapped") == "ms"
    assert stage_from_name("APS_Mirror_Wrapped") == "as"
    assert stage_from_name("PS_Clear_Wrapped") == "ps"
    assert stage_from_name("ptfx_x_Wrapped") == "unknown"
    print("phase1_probe selftest: ok")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    decoder = None
    args = []
    i = 0
    while i < len(argv):
        if argv[i] == "--decoder":
            decoder = argv[i + 1]
            i += 2
            continue
        args.append(argv[i])
        i += 1
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        rows = probe(args[0], decoder)
    except (fssm_bindings.FormatError, OSError, ValueError) as ex:
        print("probe failed: %s" % ex, file=sys.stderr)
        return 2
    print("phase-1 probe: %s" % args[0])
    print()
    for name, state, detail in rows:
        print("  %-18s %-10s %s" % (name, state, detail))
    print()
    blocker = next((n for n, s, _ in rows if s == "BLOCKED"), None)
    print("verdict: %s" % ("blocked at %s" % blocker if blocker else "loop closes"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
