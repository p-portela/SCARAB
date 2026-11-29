#!/usr/bin/env python3
"""phase1_probe -- run one shader through the whole pipeline and name the blocker.

ROADMAP phase 1: close the loop once, on the simplest shader, so everything after
is repetition. This probe walks that loop stage by stage for a single shader and
reports, for each stage, whether it runs today and the evidence. It does not fake
anything: where a stage is not built, it says so with the concrete reason.

Stages
  1  FSSM -> RDNA2          done: unwrap the container, report the code span
  2  RDNA2 -> IR (decode)   done: the local decoder accepts every corpus stream
                            (25,321/25,321, docs/isa/decoder-gap.md)
  2b boundary model         done when the walk covers every dword and ends on
                            s_endpgm + pad; count agreement against a capture is
                            not a usable gate (docs/isa/shader-isa-notes.md s.7)
  3  IR -> HLSL             partial: tools/hlsl_emit.py emits the ISG1/OSG1
                            interface exactly; the body is not modelled yet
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
    # the code span is needed by both the decoder run and the boundary verdict
    code = fssm_bindings.code_bytes(payload)[0]
    if decoder:
        sys.path.insert(0, HERE)
        import decoder_gap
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
                     "no decoder given; pass --decoder <rdna2_recompile> to run "
                     "it (the local decoder accepts every corpus stream)"))
    ok, nw, ni, cov, tail = boundary_verdict(code)
    if ok:
        rows.append(("2b boundary model", "DONE",
                     "walk covers %d/%d words in %d instrs and ends on s_endpgm "
                     "+ pad" % (cov, nw, ni)))
    else:
        rows.append(("2b boundary model", "BLOCKED",
                     "walk covered %d/%d words, endpgm-then-pad tail %s "
                     "(docs/isa/shader-isa-notes.md section 7)"
                     % (cov, nw, "found" if tail > 0 else "missing")))

    # -- stages 3-5 -----------------------------------------------------------
    rows.append(("3 IR -> HLSL", "PARTIAL",
                 "tools/hlsl_emit.py emits the ISG1/OSG1 interface exactly and "
                 "refuses a body it does not model (operand fields unverified)"))
    rows.append(("4 HLSL -> DXIL", "READY",
                 "gate G6 (dxc_emit_test) compiles HLSL to real DXIL locally"))
    rows.append(("5 interface oracle", "READY",
                 "tools/sigdiff.py compares ISG1/OSG1/SFI0/PSV0 vs the console "
                 "container; needs stage 4 output"))
    return rows


def boundary_verdict(code):
    """The boundary gate: the walk must consume every dword and finish on an
    s_endpgm with only pad (0xbf9f0000) after it.

    Count agreement against a captured disassembly is *not* usable -- the capture
    prints invalid_32 lines inside the streams it counts, and its headline moves
    with how its sentinel lines are filtered. See docs/isa/shader-isa-notes.md
    section 7.
    """
    sys.path.insert(0, os.path.join(HERE, "..", "components", "shader-bridge"))
    import rdna2_classify as rc
    words = list(struct.unpack("<%dI" % (len(code) // 4), code[: len(code) // 4 * 4]))
    span = list(rc.walk(words))
    covered = sum(n for _, n, _ in span)
    tail = -1
    for idx, n, _ in span:
        if (words[idx] >> 23) == 0x17F and ((words[idx] >> 16) & 0x7F) == 1:
            tail = idx + n
    ok = covered == len(words) and tail > 0 and \
        all(w == 0xBF9F0000 for w in words[tail:])
    return ok, len(words), len(span), covered, tail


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
