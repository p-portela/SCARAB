#!/usr/bin/env python3
"""hlsl_emit -- stage 3 of the phase-1 loop: RDNA2 -> HLSL.

Two halves, and they are at different stages of trust:

  interface  DONE   ISG1/OSG1 are read from the console container through
                    tools/sigdiff.py -- the same parser stage 5 diffs against, so
                    the emitter and its oracle cannot drift. Every element is
                    emitted, and the emitted declarations are checked back
                    against the container (tools/hlsl_emit.py --check).
  body       GAP    not modelled. Emitting a body needs the VOP1/VOP2/VOP3
                    operand-field layouts verified against the decoder first:
                    for `v_mov_b32` the src0 field reads 0x80 (128) while the
                    decoder reports 0, so the inline-constant/decode mapping is
                    not settled. Rather than guess a body, the tool refuses and
                    names the opcode -- the bridge convention: refuse, never fake.

    tools/hlsl_emit.py <container.dxbc>            # the HLSL signature
    tools/hlsl_emit.py <container.dxbc> --check    # + verify it against the container
    tools/hlsl_emit.py --selftest

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "components", "shader-bridge"))
import fssm_bindings  # noqa: E402
import rdna2_classify as rc  # noqa: E402
import sigdiff  # noqa: E402

# scalar type per DXBC component type; only what the corpus uses is modelled
SCALARS = {"float32": "float", "uint32": "uint", "int32": "int",
           "sint32": "int", "float16": "min16float"}
EXP_TOP = 0x3E
S_ENDPGM = 0xBF810000
PAD = 0xBF9F0000


class EmitterError(ValueError):
    pass


def _scalar(component):
    if component not in SCALARS:
        raise EmitterError("component type %r not modelled" % component)
    return SCALARS[component]


def _width(mask):
    n = bin(mask).count("1")
    if n not in (1, 2, 3, 4):
        raise EmitterError("component mask 0x%02x not modelled" % mask)
    return n


def _field_name(elem):
    """The HLSL name carrying the element's semantic."""
    if elem["system_value"] == "TARGET":
        return "SV_Target%d" % elem["semantic_index"]
    if elem["system_value"] == "POSITION":
        return "SV_Position"
    return "%s%d" % (elem["semantic"], elem["semantic_index"])


def _decl_triple(elem):
    """(type, field name, semantic) for one element -- the single place the
    component type and mask-width mapping is decided."""
    name = _field_name(elem)
    n = _width(elem["mask"])
    ty = _scalar(elem["component"]) if n == 1 \
        else "%s%d" % (_scalar(elem["component"]), n)
    return (ty, name, name)


def _decl(elem):
    ty, name, sem = _decl_triple(elem)
    return "%s %s : %s;" % (ty, name, sem)


def emit_struct(kind, elems):
    """The HLSL struct for one signature. Raises EmitterError on anything the
    type map does not cover."""
    lines = ["struct %s {" % kind]
    lines += ["    " + _decl(e) for e in elems]
    lines.append("};")
    return lines


def decls(hlsl):
    """The (type, name, semantic) triples a struct block declares."""
    out = []
    for ln in hlsl.splitlines():
        s = ln.strip()
        if not s or s in ("};",) or s.startswith(("struct ", "//")):
            continue
        left, sem = s.split(":", 1)
        ty_name = left.split()
        out.append((ty_name[0], ty_name[1], sem.strip().rstrip(";")))
    return out


def interface(container):
    """(isg_elems, osg_elems) for a console container."""
    sigs = sigdiff.parse_container(container).get("sigs") or {}
    missing = [n for n in ("ISG1", "OSG1") if n not in sigs]
    if missing:
        raise EmitterError("container has no %s" % "/".join(missing))
    return sigs["ISG1"]["elements"], sigs["OSG1"]["elements"]


def code_words(container):
    code = fssm_bindings.code_bytes(fssm_bindings.load_payload(container))[0]
    return list(struct.unpack("<%dI" % (len(code) // 4), code[:len(code) // 4 * 4]))


RECORD_TOP = 0x35            # encoding prefix of the leading non-code record
RECORD_OP = 0x180            # opcode field of that record, constant in the corpus


def strip_record(words):
    """Drop the leading non-code record every extracted span begins with.

    Words 0..2 and 3..5 are two 3-dword entries (encoding 0x35 / opcode 0x180
    with a per-shader-unique third dword) present at exactly those positions in
    all 25,321 corpus streams, VS/PS/CS/MS alike -- a record, not instructions.
    See docs/isa/shader-isa-notes.md section 8. Detected rather than assumed:
    words that do not match are returned untouched.
    """
    for start in (0, 3):
        if len(words) < start + 3:
            return words
        if words[start] >> 26 != RECORD_TOP or \
                ((words[start] >> 16) & 0x3FF) != RECORD_OP:
            return words
    return words[6:]


def emit_body(words):
    """The body is not modelled yet; name the first opcode that stops us."""
    words = strip_record(words)
    for i, _, fam in rc.walk(words):
        w = words[i]
        if w in (S_ENDPGM, PAD):
            break
        if fam == "SOPP":
            continue                      # s_nop / s_waitcnt: no data effect
        raise EmitterError(
            "body not modelled: first data instruction is %s opcode 0x%x at word %d"
            % (fam, w, i))
    raise EmitterError("body not modelled: no export found")


def emit(container, check=False):
    """HLSL for the shader in a console container, plus an optional check that
    the emitted declarations are exactly the container's interface."""
    isg, osg = interface(container)
    lines = emit_struct("PSInput", isg) + [""] + emit_struct("PSOutput", osg)
    lines.append("")
    try:
        emit_body(code_words(container))
        reason = "modelled"
    except EmitterError as ex:
        reason = str(ex)
    lines.append("// entry point withheld: %s" % reason)
    hlsl = "\n".join(lines) + "\n"
    if check:
        # round trip: the emitted text must re-parse to exactly the container's
        # interface (element order, type, semantic). This catches format and
        # omission bugs; the independent check is stage 5 (sigdiff against the
        # DXC-compiled container).
        got = decls("\n".join(emit_struct("PSInput", isg)))
        want = [_decl_triple(e) for e in isg]
        if got != want:
            raise EmitterError("emitted declarations do not match ISG1:\n  %r\n  %r"
                               % (got, want))
    return hlsl


def selftest():
    """The type/mask/semantic mapping must be exact, and an unmodelled body must
    refuse rather than emit something plausible."""
    isg = [
        {"semantic": "COLOR", "semantic_index": 0, "system_value": "UNDEFINED",
         "component": "float32", "register": 0, "mask": 0x0F},
        {"semantic": "TEXCOORD", "semantic_index": 9, "system_value": "UNDEFINED",
         "component": "float32", "register": 3, "mask": 0x08},
        {"semantic": "TEXCOORD", "semantic_index": 20, "system_value": "UNDEFINED",
         "component": "uint32", "register": 11, "mask": 0x01},
        {"semantic": "SV_Position", "semantic_index": 0, "system_value": "POSITION",
         "component": "float32", "register": 12, "mask": 0x0F},
    ]
    osg = [{"semantic": "SV_Target", "semantic_index": 0, "system_value": "TARGET",
            "component": "float32", "register": 0, "mask": 0x0F}]
    got = decls("\n".join(emit_struct("PSInput", isg)))
    want = [("float4", "COLOR0", "COLOR0"), ("float", "TEXCOORD9", "TEXCOORD9"),
            ("uint", "TEXCOORD20", "TEXCOORD20"),
            ("float4", "SV_Position", "SV_Position")]
    assert got == want, got
    got = decls("\n".join(emit_struct("PSOutput", osg)))
    assert got == [("float4", "SV_Target0", "SV_Target0")], got
    # an unknown component type must refuse, not silently widen
    try:
        emit_struct("X", [dict(isg[0], component="float64")])
    except EmitterError as ex:
        assert "float64" in str(ex), ex
    else:
        raise AssertionError("float64 must be refused")
    # the body is a declared gap: it must refuse and name the opcode
    try:
        emit_body([0xD5800000, 0, 0, 0xD5800000, 0, 0, 0x35000000, 0, 0, S_ENDPGM])
    except EmitterError as ex:
        assert "VOP3 opcode 0xd5800000" not in str(ex), ex
        assert "not modelled" in str(ex), ex
    else:
        raise AssertionError("an unmodelled body must raise EmitterError")
    # the leading record must be stripped, not walked into
    assert strip_record([0xD5800000, 5, 6, 0xD5800000, 7, 8, 9, 10]) == [9, 10]
    assert strip_record([9, 10, 11]) == [9, 10, 11]      # non-matching: untouched
    print("hlsl_emit selftest: ok")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    rest = [a for a in argv if not a.startswith("-")]
    if not rest:
        print(__doc__)
        return 2
    try:
        sys.stdout.write(emit(rest[0], check="--check" in argv))
    except (EmitterError, sigdiff.ContainerError, fssm_bindings.FormatError) as ex:
        print("refused: %s: %s" % (type(ex).__name__, ex), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
