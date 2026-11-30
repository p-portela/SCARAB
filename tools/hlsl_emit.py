#!/usr/bin/env python3
"""hlsl_emit -- stage 3 of the phase-1 loop: RDNA2 -> HLSL.

Two halves, and they are at different stages of trust:

  interface  DONE   ISG1/OSG1 are read from the console container through
                    tools/sigdiff.py -- the same parser stage 5 diffs against, so
                    the emitter and its oracle cannot drift. Every element is
                    emitted, and the emitted declarations are checked back
                    against the container (tools/hlsl_emit.py --check).
  body       PARTIAL  emitted for a measured subset: V_MOV_B32, V_MIN_U16, EXP,
                    and the no-effect SOPP ops. Everything else is a refusal
                    naming the family and opcode -- refuse, never fake.
                    Operand fields and the inline-constant table come from
                    rdna2_classify's measured layout (dst[24:17] confirmed at
                    353,709/353,709; src1[16:9] at 353,700/353,700; codes
                    128..192 = the integers 0..64). Registers are not seeded
                    from the input signature: reading a vgpr nothing wrote is a
                    refusal, because that mapping is not measured.
                    Finding that layout also turned up a real bug: vop1_opcode
                    read bits 24:17, so every VOP1 reported its destination
                    register as its opcode.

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
           "sint32": "int", "float16": "min16float", "uint16": "min16uint",
           "sint16": "min16int"}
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


# marker a caller can test for: the interface was emitted, the body was not, so
# the text deliberately has no entry point to compile (phase1_close checks this
# rather than blaming the compiler for "missing entry point definition")
WITHHELD = "// entry point withheld:"

# the modelled instruction subset, by opcode
SOPP_NO_EFFECT = {0x00, 0x0C, 0x1F, 0x20}   # s_nop, s_waitcnt, s_code_end, s_inst_prefetch
VOP1_MOV_B32 = 0x01
VOP1_CVT_U32_F32 = 0x07
VOP2_MIN_U16 = 0x2F
VOP3_LSHL_ADD_U32 = 0x346

# Scalar (SGPR) data flow the emitter models. Anything else in these families is
# still graded "recorded": it writes SGPRs/SCC the emitted subset does not read.
SCALAR_BIN = {"S_ADD_U32": "+", "S_SUB_U32": "-", "S_AND_B32": "&", "S_OR_B32": "|",
              "S_XOR_B32": "^", "S_MIN_U32": "min", "S_MAX_U32": "max"}
SCALAR_SHIFT = {"S_LSHL_B32": "<<", "S_LSHR_B32": ">>"}     # logical
SCALAR_FLOW = {"S_GETPC_B64", "S_SETPC_B64", "S_SWAPPC_B64", "S_RFE_B64", "S_CALL_B64"}


def emit_body(words):
    """(lines, output) for the modelled instruction subset.

    Operand fields come from rdna2_classify's measured layout, and the inline
    constants from its measured table -- nothing here is guessed. Registers are
    NOT seeded from the input signature: reading a vgpr that no modelled
    instruction wrote is a refusal, because the input-to-register mapping is not
    measured yet. Same for every opcode outside the subset below.
    """
    words = rc.strip_record(words)
    regs = {}
    scalars = {}
    lines = []
    output = None
    scalar_ops = 0
    total = 1 + sum(1 for _ in rc.walk(words))
    for idx, (i, _, fam) in enumerate(rc.walk(words), 1):
        w = words[i]
        if fam == "SOPP":
            if w in (S_ENDPGM, PAD):
                # The walk has to END the stream: s_endpgm, then padding only.
                # A drifted walk also lands on s_endpgm eventually, so this is
                # not proof of alignment -- but a stream that stops on padding,
                # or has real instructions after its end, is definitely mis-walked
                # and must not be emitted from.
                if w != S_ENDPGM:
                    raise EmitterError("the walk stopped on s_code_end padding "
                                       "without reaching s_endpgm")
                if any(rest != PAD for rest in words[i + 1:]):
                    raise EmitterError("s_endpgm is followed by non-padding words: "
                                       "the walk does not cover the stream")
                break
            if rc.sopp_opcode(w) not in SOPP_NO_EFFECT:
                raise EmitterError("SOPP opcode 0x%x is not a no-effect op (%s) at instruction %d/%d"
                                   % (rc.sopp_opcode(w), rc.name_of("SOPP", w), idx, total))
            continue
        if fam == "VOP1":
            op = rc.vop1_opcode(w)
            dst, src0 = rc.vop1_fields(w)
            if op == VOP1_MOV_B32:
                lines.append("uint v%d = %s;" % (dst, _operand(src0, regs, scalars)))
            elif op == VOP1_CVT_U32_F32:
                # A register holds a bit pattern here, so the float view is
                # asfloat(); the cast itself is D3D's saturating one.
                lines.append("uint v%d = (uint)asfloat(%s);" % (dst, _operand(src0, regs, scalars)))
            else:
                raise EmitterError("VOP1 opcode 0x%x not modelled (%s) at instruction %d/%d"
                                   % (op, rc.name_of("VOP1", w), idx, total))
            regs[dst] = "v%d" % dst
            continue
        if fam == "VOP2":
            if rc.vop2_opcode(w) != VOP2_MIN_U16:
                raise EmitterError("VOP2 opcode 0x%x not modelled (%s) at instruction %d/%d"
                                   % (rc.vop2_opcode(w), rc.name_of("VOP2", w), idx, total))
            dst, src1, src0 = rc.vop2_fields(w)
            lines.append("uint v%d = min(%s, %s);"
                         % (dst, _operand(src0, regs, scalars), _vgpr(src1, regs)))
            regs[dst] = "v%d" % dst
            continue
        if fam == "EXP":
            if (w >> 26) != EXP_TOP:
                raise EmitterError("EXP top 0x%02x not modelled at instruction %d/%d"
                                   % (w >> 26, idx, total))
            w1 = words[i + 1]
            comps = ["float(%s)" % _vgpr((w1 >> (8 * k)) & 0xFF, regs)
                     for k in range(4)]
            output = "float4(%s)" % ", ".join(comps)
            lines.append("// exp mrt, %s" % ", ".join(comps))
            continue
        if fam == "VOP3":
            op = rc.vop3_opcode(w)
            w1 = words[i + 1]
            if op != VOP3_LSHL_ADD_U32:
                raise EmitterError("VOP3 opcode 0x%x (%s) not modelled at instruction %d/%d"
                                   % (op, rc.name_of("VOP3", w), idx, total))
            # dst = w0 & 0xFF; abs[10:8], opsel[14:11], clamp[15]; omod[28:27],
            # neg[30:29] in w1. An integer op carries none of them.
            if (w >> 8) & 0x7F or (w >> 15) & 1 or (w1 >> 27) & 0xF:
                raise EmitterError("VOP3 v_lshl_add_u32 with modifiers set at "
                                   "instruction %d/%d: abs/opsel/clamp/omod/neg are "
                                   "not modelled, and ignoring them would be wrong"
                                   % (idx, total))
            src = [(w1 >> (9 * k)) & 0x1FF for k in range(3)]
            a, b, c = (_operand(x, regs, scalars) for x in src)
            lines.append("uint v%d = (%s << (%s & 31u)) + %s;" % (w & 0xFF, a, b, c))
            regs[w & 0xFF] = "v%d" % (w & 0xFF)
            continue

        # Scalar (SGPR) families. Data flow that the emitted subset can carry is
        # modelled; the rest is graded "recorded" -- it writes SGPRs/SCC that
        # nothing we emit reads. Control flow is refused: the words after a taken
        # branch are not the words that execute.
        if fam in ("SOP1", "SOP2", "SOPC", "SOPK"):
            nm = rc.name_of(fam, w)
            if nm in SCALAR_FLOW:
                raise EmitterError("%s at instruction %d/%d is control flow: a taken "
                                   "branch is not the stream that executes" % (nm, idx, total))
            sdst = (w >> 16) & 0x7F
            if _scalar_dst(sdst) is None:      # writing null discards
                continue
            if fam == "SOP1":
                src0 = w & 0xFF
                if nm == "S_MOV_B32":
                    scalars[sdst] = _operand(src0, regs, scalars)
                elif nm == "S_NOT_B32":
                    scalars[sdst] = "~(%s)" % _operand(src0, regs, scalars)
                else:
                    scalar_ops += 1
            elif fam == "SOP2":
                src0, src1 = w & 0xFF, (w >> 8) & 0xFF
                if nm in SCALAR_BIN:
                    op = SCALAR_BIN[nm]
                    a = _operand(src0, regs, scalars)
                    b = _operand(src1, regs, scalars)
                    scalars[sdst] = ("min(%s, %s)" % (a, b) if op == "min" else
                                     "max(%s, %s)" % (a, b) if op == "max" else
                                     "(%s %s %s)" % (a, op, b))
                elif nm in SCALAR_SHIFT:
                    a = _operand(src0, regs, scalars)
                    b = _operand(src1, regs, scalars)
                    scalars[sdst] = "(%s %s (%s & 31u))" % (a, SCALAR_SHIFT[nm], b)
                else:
                    scalar_ops += 1
            elif fam == "SOPK":   # a 16-bit immediate in the low half
                imm = (w & 0xFFFF) - 0x10000 if (w & 0x8000) else (w & 0xFFFF)
                if nm == "S_MOVK_I32":
                    scalars[sdst] = "%d" % imm
                elif nm == "S_ADDK_I32":
                    scalars[sdst] = "(%s + %d)" % (_sgpr(sdst, scalars), imm)
                else:
                    scalar_ops += 1
            else:   # SOPC writes SCC only: recorded
                scalar_ops += 1
            continue

        raise EmitterError("%s opcode 0x%x (%s) not modelled at instruction %d/%d: word 0x%08x"
                           % (fam, _opcode_of(fam, w), rc.name_of(fam, w), idx, total, w))

    if output is None:
        raise EmitterError("no export: the shader would write nothing")
    if scalar_ops:
        # A recorded divergence, stated where it applies rather than in a log.
        lines.insert(0, "// %d scalar-register op(s) recorded, not honoured: they "
                        "write SGPRs/SCC, which the emitted subset does not read"
                     % scalar_ops)
    return lines, output


# family -> the rdna2_classify helper that extracts its opcode field. Missing
# helpers degrade to 0 (getattr) rather than breaking every refusal message.
FAMILY_OPCODE = {"SOPP": "sopp_opcode", "SOP1": "sop1_opcode", "SOP2": "sop2_opcode",
                 "SOPK": "sopk_opcode", "SOPC": "sopc_opcode", "VOP3": "vop3_opcode",
                 "VOP3P": "vop3p_opcode",
                 "VOP1": "vop1_opcode", "VOP2": "vop2_opcode"}


def _opcode_of(fam, word):
    """The opcode field for a family, so a refusal names the thing to implement
    (the whole word alone does not aggregate across shaders)."""
    fn = getattr(rc, FAMILY_OPCODE.get(fam, ""), None)
    return fn(word) if fn else 0


def _vgpr(index, regs):
    if index not in regs:
        raise EmitterError("v%d read before a modelled instruction writes it "
                           "(input-to-register mapping is not measured)" % index)
    return regs[index]


def _scalar_dst(index):
    """None when writing this scalar dst discards (null), else the name to key
    on; a special code refuses by name because it is not general data."""
    kind, name = rc.scalar_operand(index) or (None, None)
    if kind is None:
        raise EmitterError("scalar dst code 0x%02x is not a register" % index)
    if name == "null":
        return None
    if kind == "special":
        raise EmitterError("writing %s is not modelled: it is a lane mask or a "
                           "non-data register, not scalar data" % name)
    return name


def _sgpr(index, scalars):
    kind, name = rc.scalar_operand(index)
    if kind == "special" and name == "null":
        return "0u"
    if kind == "special":
        raise EmitterError("%s is not scalar data: reading it needs the lane-mask "
                           "model the emitted subset does not have" % name)
    if index not in scalars:
        raise EmitterError("s%d read before a modelled instruction writes it "
                           "(scalar data flow is only modelled for mov/not/"
                           "add/sub/and/or/xor/shift/movk/addk)" % index)
    return scalars[index]


def _operand(code, regs, scalars):
    """A source operand: an SGPR, an inline integer, or a written vgpr.

    The three spaces are distinct in the encoding: 0..127 SGPR, 128..192 the
    measured integer constants, 193..255 the float constant space (not modelled),
    256+ vgpr.
    """
    if code < 128:
        return _sgpr(code, scalars)
    if code >= 256:
        return _vgpr(code - 256, regs)
    n = rc.inline_int(code)
    if n is not None:
        return "%d" % n
    bits = rc.inline_bits(code)
    if bits is not None:
        # Registers hold bit patterns, so a float constant is its bits; a float
        # operation views it through asfloat().
        return "0x%08xu" % bits
    raise EmitterError("operand code 0x%02x selects no inline constant (209..239 and "
                       "249..255 are not constants)" % code)


def emit(container, check=False):
    """HLSL for the shader in a console container, plus an optional check that
    the emitted declarations are exactly the container's interface."""
    isg, osg = interface(container)
    lines = emit_struct("PSInput", isg) + [""] + emit_struct("PSOutput", osg)
    lines.append("")
    try:
        body, output = emit_body(code_words(container))
    except EmitterError as ex:
        lines.append("%s %s" % (WITHHELD, ex))
    else:
        lines.append("float4 main(PSInput input) : SV_Target {")
        lines += ["    " + b for b in body]
        lines.append("    return %s;" % output)
        lines.append("}")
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
    # the modelled subset must emit the real body of the target shader. These are
    # the actual words of its first four data instructions, written from the
    # measured layout rather than from the helpers they are testing:
    #   v_mov_b32 v2, 0 ; v_min_u16 v0, v2, v2 ; v_min_u16 v1, v2, v2 ; exp
    body = [0x7E040280, 0x5E000502, 0x5E020502, 0xF8001C0F, 0x00000100, S_ENDPGM]
    words = [0xD5800000, 0, 0, 0xD5800000, 0, 0] + body
    lines, output = emit_body(words)
    assert lines == ["uint v2 = 0;", "uint v0 = min(v2, v2);",
                     "uint v1 = min(v2, v2);",
                     "// exp mrt, float(v0), float(v1), float(v0), float(v0)"], lines
    assert output == "float4(float(v0), float(v1), float(v0), float(v0))", output
    # the leading record must be stripped, not walked into
    assert rc.strip_record([0xD5800000, 5, 6, 0xD5800000, 7, 8, 9, 10]) == [9, 10]
    assert rc.strip_record([9, 10, 11]) == [9, 10, 11]   # non-matching: untouched
    # v_cvt_u32_f32 must lower to D3D's saturating cast through asfloat(), since a
    # register here holds a bit pattern. No corpus shader reaches it yet (every
    # one of them withholds earlier), so the selftest is what covers it.
    body = [0x7E040280,          # v_mov_b32 v2, 0
            0x7E060F02,          # v_cvt_u32_f32 v3, v2   (op[16:9]=7, dst[24:17]=3, src0=v2)
            0xF8001C0F, 0x02020302,   # exp mrt0, v2, v3, v2, v2
            S_ENDPGM]
    words = [0xD5800000, 0, 0, 0xD5800000, 0, 0] + body
    lines, output = emit_body(words)
    assert "uint v3 = (uint)asfloat(v2);" in lines, lines
    # a scalar op is recorded, not refused, and says so in the text
    lines, _ = emit_body([0xBA800881, 3, 0x7E040280, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert any("scalar-register op(s) recorded" in l for l in lines), lines
    # control flow is still a refusal: s_setpc_b64 (SOP1 0x21)
    try:
        emit_body([0xBE842100, S_ENDPGM])
    except EmitterError as ex:
        assert "control flow" in str(ex), ex
    else:
        raise AssertionError("s_setpc_b64 must be refused as control flow")
    # A special scalar code is not data. 126/127 are exec_lo/hi, so both reading
    # one and writing one must refuse by name -- "s126" would put a per-lane mask
    # into the body as a plain value, which is the silent-success bug this caught.
    #   s_mov_b32 s2, exec_lo   (src0 = 126)
    try:
        emit_body([0xBE82007E, 0xF8001C0F, 0x02020202, S_ENDPGM])
    except EmitterError as ex:
        assert "exec_lo" in str(ex), ex
    else:
        raise AssertionError("reading exec_lo must be refused by name")
    #   s_mov_b32 exec_lo, 0    (sdst = 126)
    try:
        emit_body([0xBE7E0080, 0xF8001C0F, 0x02020202, S_ENDPGM])
    except EmitterError as ex:
        assert "exec_lo" in str(ex), ex
    else:
        raise AssertionError("writing exec_lo must be refused by name")
    # null (125) is the one code that is usable: it reads 0 and discards writes
    lines, _ = emit_body([0x7E04027D, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert lines[0] == "uint v2 = 0u;", lines      # v_mov_b32 v2, null
    #   s_mov_b32 null, 1  -- a discard: it must vanish, not become a variable
    lines, output = emit_body([0x7E040280, 0xBE7D0081, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert lines[0] == "uint v2 = 0;" and len(lines) == 2, lines
    assert "null" not in " ".join(lines), lines

    # an unmodelled opcode must refuse, not emit something plausible
    try:
        emit_body([0x0A000000, S_ENDPGM])
    except EmitterError as ex:
        assert "not modelled" in str(ex), ex
    else:
        raise AssertionError("an unmodelled opcode must raise EmitterError")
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
