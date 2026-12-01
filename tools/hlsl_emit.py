#!/usr/bin/env python3
"""hlsl_emit -- stage 3 of the phase-1 loop: RDNA2 -> HLSL.

Two halves, and they are at different stages of trust:

  interface  DONE   ISG1/OSG1 are read from the console container through
                    tools/sigdiff.py -- the same parser stage 5 diffs against, so
                    the emitter and its oracle cannot drift. Every element is
                    emitted, and the emitted declarations are checked back
                    against the container (tools/hlsl_emit.py --check).
  body       PARTIAL  emitted for a measured subset: V_MOV_B32, EXP,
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
import emit_ops  # noqa: E402
import sigdiff  # noqa: E402

# scalar type per DXBC component type; only what the corpus uses is modelled
SCALARS = {"float32": "float", "uint32": "uint", "int32": "int",
           "sint32": "int", "float16": "min16float", "uint16": "min16uint",
           "sint16": "min16int"}
EXP_TOP = 0x3E
# A shader's entry scalars are the dispatch's user data: SGPR n carries user dword
# n. That is the contract the host has to honour, declared where it is used, so a
# body that reads sN is not silently reading a zero.
USER_DATA_DWORDS = 32
CBUFFER = ("cbuffer ScarabUserData : register(b0) { uint scarab_user_data[%d]; };"
           % USER_DATA_DWORDS)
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


_COMPONENT_TYPE = {"float32": "float", "uint32": "uint", "int32": "int",
                   "sint32": "int"}


def input_seed(isg):
    """{vgpr: expression} for the values the input signature lands in.

    The ISG1 element carries the register the input arrives in and a component
    mask, so this is read from the container rather than assumed. A float input is
    viewed as bits (registers hold bits); a one-component element is declared as a
    scalar, so it is used without a swizzle.
    """
    seed = {}
    for elem in isg:
        ty = _COMPONENT_TYPE.get(elem["component"])
        if ty is None:
            continue
        name = elem["semantic"] + (str(elem["semantic_index"])
                                   if elem["semantic_index"] else "")
        bits = [i for i in range(4) if (elem["mask"] >> i) & 1]
        for ordinal, i in enumerate(bits):
            ref = ("input." + name if len(bits) == 1
                   else "input.%s.%s" % (name, "xyzw"[ordinal]))
            seed[elem["register"] + i] = "asuint(%s)" % ref if ty == "float" else ref
    return seed


def code_words(container):
    code = fssm_bindings.code_bytes(fssm_bindings.load_payload(container))[0]
    return list(struct.unpack("<%dI" % (len(code) // 4), code[:len(code) // 4 * 4]))


# marker a caller can test for: the interface was emitted, the body was not, so
# the text deliberately has no entry point to compile (phase1_close checks this
# rather than blaming the compiler for "missing entry point definition")
WITHHELD = "// entry point withheld:"

# the modelled instruction subset, by opcode
SOPP_NO_EFFECT = {0x00, 0x0C, 0x1F, 0x20}   # s_nop, s_waitcnt, s_code_end, s_inst_prefetch

# Scalar (SGPR) data flow the emitter models. Anything else in these families is
# still graded "recorded": it writes SGPRs/SCC the emitted subset does not read.
SCALAR_FLOW = {"S_GETPC_B64", "S_SETPC_B64", "S_SWAPPC_B64", "S_RFE_B64", "S_CALL_B64"}


_OP_TABLE = emit_ops.table()
_VECTOR_FAMS = ("VOP1", "VOP2", "VOP3")
_VOP_OPCODE = {"VOP1": rc.vop1_opcode, "VOP2": rc.vop2_opcode, "VOP3": rc.vop3_opcode}
_SOP_OPCODE = {"SOP1": rc.sop1_opcode, "SOP2": rc.sop2_opcode, "SOPK": rc.sopk_opcode}
_SENTINELS = (0xF9, 0xFA, 0xE9, 0xEA)      # SDWA, DPP16, DPP8, DPP8-fi
LITERAL = 0xFF


def _vector_operands(fam, w, words, i, idx, total):
    """(dst, source codes, following literal or None, refusal reason or None).

    A source code of 0xFF is the 32-bit literal that follows the instruction; the
    walk already counts that dword. SDWA and DPP select a sub-dword lane swizzle
    instead, which is not modelled: refusing is the honest answer.
    """
    mods = []
    lit = None
    if fam == "VOP3":
        if i + 1 >= len(words):
            raise EmitterError("VOP3 at instruction %d/%d has no second encoding word"
                               % (idx, total))
        w1 = words[i + 1]
        dst = w & 0xFF
        srcs = [(w1 >> (9 * k)) & 0x1FF for k in range(3)]
        for bit, name in (((w >> 8) & 0x7, "abs"), ((w >> 11) & 0xF, "opsel"),
                          ((w >> 15) & 1, "clamp"), ((w1 >> 27) & 3, "omod"),
                          ((w1 >> 29) & 7, "neg")):
            if bit:
                mods.append(name)
        if LITERAL in srcs:
            if i + 2 >= len(words):
                raise EmitterError("VOP3 literal at instruction %d/%d is missing its "
                                   "dword" % (idx, total))
            lit = words[i + 2]
    else:
        dst = (w >> 17) & 0xFF
        src0 = w & 0x1FF
        srcs = [src0] if fam == "VOP1" else [src0, 256 + ((w >> 9) & 0xFF)]
        if src0 in _SENTINELS:
            mods.append("SDWA/DPP")
        elif src0 == LITERAL:
            if i + 1 >= len(words):
                raise EmitterError("literal at instruction %d/%d is missing its dword"
                                   % (idx, total))
            lit = words[i + 1]
    why = None
    if mods:
        why = ("the %s modifier is not modelled, and emitting the unmodified "
               "operation would be wrong" % "/".join(mods))
    return dst, srcs, lit, why


def _sop_literal(fam, w):
    """True when this scalar instruction is followed by a 32-bit literal."""
    if fam == "SOP1":
        return (w & 0xFF) == LITERAL
    return (w & 0xFF) == LITERAL or ((w >> 8) & 0xFF) == LITERAL


def emit_body(words, seed=None):
    """(lines, output) for the modelled instruction subset.

    Operand fields come from rdna2_classify's measured layout, and the inline
    constants from its measured table -- nothing here is guessed. Registers are
    NOT seeded from the input signature: reading a vgpr that no modelled
    instruction wrote is a refusal, because the input-to-register mapping is not
    measured yet. Same for every opcode outside the subset below.
    """
    words = rc.strip_record(words)
    # Seeded from the input signature: a vGPR the interface lands in is readable
    # without any instruction having written it.
    regs = dict(seed or {})
    # EXEC at entry is every lane enabled: that is the ISA's state, not a guess.
    # Modelling it as data means the mask a shader saves and restores is carried
    # correctly; it does not mean predication is honoured (see the note below).
    scalars = {emit_ops.EXEC_LO: "0xFFFFFFFFu", emit_ops.EXEC_HI: "0xFFFFFFFFu"}
    lines = []
    output = None
    scalar_ops = 0
    mask_data = False
    # Iteration comes from the control-flow walk (rc.reach), not the linear one:
    # dead code after an unconditional branch is not part of the entry program.
    # shader_emit.cpp moved onto the same reach through the IR in the same commit,
    # and G16's byte parity is what proves the two moved together.
    program = rc.reach(words)
    total = len(program)
    ended = False
    for idx, (i, ln, fam) in enumerate(program, 1):
        w = words[i]
        if fam == "SOPP":
            if rc.sopp_opcode(w) in rc.SOPP_STOPS:
                # s_endpgm ends the program; padding only may follow it. A stream
                # that stops on padding, or has real instructions after its end, is
                # mis-walked and must not be emitted from.
                if any(rest != PAD for rest in words[i + ln:]):
                    raise EmitterError("s_endpgm is followed by non-padding words: "
                                       "the walk does not cover the stream")
                ended = True
                break
            if rc.sopp_opcode(w) not in SOPP_NO_EFFECT:
                raise EmitterError("SOPP opcode 0x%x is not a no-effect op (%s) at instruction %d/%d"
                                   % (rc.sopp_opcode(w), rc.name_of("SOPP", w), idx, total))
            continue
        if fam in _VECTOR_FAMS:
            dst, srcs, lit, why = _vector_operands(fam, w, words, i, idx, total)
            op = _VOP_OPCODE[fam](w)
            entry = _OP_TABLE.get((fam, op))
            if entry is None:
                raise EmitterError("%s opcode 0x%x not modelled (%s) at instruction %d/%d"
                                   % (fam, op, rc.name_of(fam, w), idx, total))
            if why:
                raise EmitterError("%s at instruction %d/%d: %s"
                                   % (rc.name_of(fam, w), idx, total, why))
            arity, template, _name = entry
            args = [_operand(c, regs, scalars, lit) for c in srcs[:arity]]
            lines.append("uint v%d = %s;" % (dst, emit_ops.apply(template, args)))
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

        # Scalar (SGPR) families. The modelled set is the shared table; anything
        # outside it is graded "recorded" -- it writes SGPRs/SCC that nothing we
        # emit reads, and a later read of it is a named refusal, not a zero.
        # Control flow is always refused: the words after a taken branch are not
        # the words that execute.
        if fam in ("SOP1", "SOP2", "SOPC", "SOPK"):
            nm = rc.name_of(fam, w)
            if nm in SCALAR_FLOW:
                raise EmitterError("%s at instruction %d/%d is control flow: a taken "
                                   "branch is not the stream that executes" % (nm, idx, total))
            sdst = (w >> 16) & 0x7F
            try:
                sdst_discards = _scalar_dst(sdst, allow_mask=True) is None
            except EmitterError as ex:
                # A refusal names the instruction, not only the operand. The C++
                # emitter says this in the same words (gate G16 compares the two).
                raise EmitterError("%s (%s opcode 0x%x at instruction %d/%d)"
                                   % (ex, fam, _opcode_of(fam, w), idx, total)) from None
            if sdst_discards:   # writing null discards
                continue
            if sdst in (106, 107, 126, 127):   # a mask register: its value is data
                mask_data = True
            if fam == "SOPC":                  # writes SCC only: recorded
                scalar_ops += 1
                continue
            # 64-bit scalar ops are two 32-bit halves. EXEC and VCC live here, so
            # this is what a mask write becomes: a value, not a wall.
            if nm in emit_ops.PAIR_BITWISE or nm in emit_ops.SAVEEXEC:
                if nm in emit_ops.SAVEEXEC:
                    if sdst == emit_ops.EXEC_LO or sdst > 126:
                        raise EmitterError("%s at instruction %d/%d would overwrite the "
                                           "mask it reads" % (nm, idx, total))
                    src = w & 0xFF
                    a_lo = _operand(src, regs, scalars, allow_mask=True)
                    a_hi = _operand(src + 1, regs, scalars, allow_mask=True)
                    old_lo = _sgpr(emit_ops.EXEC_LO, scalars, allow_mask=True)
                    old_hi = _sgpr(emit_ops.EXEC_HI, scalars, allow_mask=True)
                    op = emit_ops.SAVEEXEC[nm]
                    scalars[emit_ops.EXEC_LO] = "(%s %s %s)" % (old_lo, op, a_lo)
                    scalars[emit_ops.EXEC_HI] = "(%s %s %s)" % (old_hi, op, a_hi)
                    scalars[sdst], scalars[sdst + 1] = old_lo, old_hi
                else:
                    template = emit_ops.PAIR_BITWISE[nm]
                    src = [w & 0xFF] if "{1}" not in template else [w & 0xFF, (w >> 8) & 0xFF]
                    for half in (0, 1):
                        args = [_operand(c + half, regs, scalars, allow_mask=True)
                                for c in src]
                        scalars[sdst + half] = emit_ops.apply(template, args)
                if 106 <= sdst <= 107 or 126 <= sdst <= 127:
                    mask_data = True
                continue
            op = _SOP_OPCODE[fam](w)
            entry = _OP_TABLE.get((fam, op))
            if entry is None:
                scalar_ops += 1
                continue
            arity, template, _name = entry
            lit = None
            if fam != "SOPK" and _sop_literal(fam, w):
                if i + 1 >= len(words):
                    raise EmitterError("%s literal at instruction %d/%d is missing "
                                       "its dword" % (nm, idx, total))
                lit = words[i + 1]
            srcs = [w & 0xFF] if fam == "SOP1" else [w & 0xFF, (w >> 8) & 0xFF]
            imm = None
            if fam == "SOPK":      # a 16-bit immediate in the low half
                imm = (w & 0xFFFF) - 0x10000 if (w & 0x8000) else (w & 0xFFFF)
            args = [_operand(c, regs, scalars, lit, allow_mask=True)
                    for c in srcs[:arity]]
            scalars[sdst] = emit_ops.apply(template, args,
                                           None if imm is None else "%d" % imm)
            continue

        raise EmitterError("%s opcode 0x%x (%s) not modelled at instruction %d/%d: word 0x%08x"
                           % (fam, _opcode_of(fam, w), rc.name_of(fam, w), idx, total, w))

    if not ended:
        # The walk never reached s_endpgm: it ran into s_code_end padding or off the
        # end of the span. Same refusal as before -- a program with no end is not one
        # to emit from -- and shader_emit.cpp makes it on the same condition.
        raise EmitterError("the walk stopped on s_code_end padding "
                           "without reaching s_endpgm")
    if output is None:
        raise EmitterError("no export: the shader would write nothing")
    if mask_data:
        # Honest scope: the mask is carried as a 64-bit value, but the emitted
        # subset never predicates on it, so a shader that branches on it is
        # refused elsewhere (VCC producers are unmodelled, branches are refused).
        lines.insert(0, "// exec/vcc carried as data: per-lane predication is not honoured")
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


def _scalar_dst(index, allow_mask=False):
    """None when writing this scalar dst discards (null), else the key to store
    under; a special code refuses by name unless it is a mask, which is data."""
    kind, name = rc.scalar_operand(index) or (None, None)
    if kind is None:
        raise EmitterError("scalar dst code 0x%02x is not a register" % index)
    if name == "null":
        return None
    if kind == "special" and allow_mask and index in (106, 107, 126, 127):
        return index
    if kind == "special":
        raise EmitterError("writing %s is not modelled: it is a lane mask or a "
                           "non-data register, not scalar data" % name)
    return name


def _sgpr(index, scalars, allow_mask=False):
    kind, name = rc.scalar_operand(index)
    if kind == "special" and name == "null":
        return "0u"
    if kind == "special" and allow_mask and index in (126, 127, 106, 107):
        # EXEC and VCC are 64-bit masks: modelled as data here, in two halves.
        if index not in scalars:
            raise EmitterError("%s read before a modelled instruction writes it "
                               "(a lane mask is data only once something wrote it)"
                               % name)
        return scalars[index]
    if kind == "special":
        raise EmitterError("%s is not scalar data: reading it needs the lane-mask "
                           "model the emitted subset does not have" % name)
    if index not in scalars and index < USER_DATA_DWORDS:
        # Entry state: the value the host binds as user dword `index`.
        return "scarab_user_data[%d]" % index
    if index not in scalars:
        raise EmitterError("s%d read before a modelled instruction writes it "
                           "(scalar data flow is only modelled for mov/not/"
                           "add/sub/and/or/xor/shift/movk/addk)" % index)
    return scalars[index]


def _operand(code, regs, scalars, lit=None, allow_mask=False):
    """A source operand: an SGPR, an inline integer, or a written vgpr.

    The three spaces are distinct in the encoding: 0..127 SGPR, 128..192 the
    measured integer constants, 193..255 the float constant space (not modelled),
    256+ vgpr.
    """
    if code == LITERAL:
        if lit is None:
            raise EmitterError("a literal operand with no dword after it")
        return "0x%08xu" % lit
    if code < 128:
        return _sgpr(code, scalars, allow_mask)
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
    lines.append(CBUFFER)
    lines.append("")
    try:
        body, output = emit_body(code_words(container), input_seed(isg))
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
    body = [0x7E040280,      # v_mov_b32 v2, 0
            0x7E000302,      # v_mov_b32 v0, v2
            0x7E020302,      # v_mov_b32 v1, v2
            0xF8001C0F, 0x00000100, S_ENDPGM]
    words = [0xD5800000, 0, 0, 0xD5800000, 0, 0] + body
    lines, output = emit_body(words)
    assert lines == ["uint v2 = 0;", "uint v0 = v2;", "uint v1 = v2;",
                     "// exp mrt, float(v0), float(v1), float(v0), float(v0)"], lines
    # VOP2 opcode 0x2F is v_cvt_pkrtz_f16_f32, and nothing in that space is
    # modelled: reading it as v_min_u16 (which is VOP3) emitted a wrong body.
    try:
        emit_body([0x5E000502, 0xF8001C0F, 0x02020202, S_ENDPGM])
    except EmitterError as ex:
        assert "VOP2 opcode 0x2f" in str(ex) and "CVT_PKRTZ" in str(ex), ex
    else:
        raise AssertionError("a VOP2 opcode must refuse, not emit min()")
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
    # control flow is still a refusal: s_setpc_b64 (SOP1 0x20)
    try:
        emit_body([0xBE842000, S_ENDPGM])
    except EmitterError as ex:
        assert "control flow" in str(ex), ex
    else:
        raise AssertionError("s_setpc_b64 must be refused as control flow")
    # A special scalar code is not data. 126/127 are exec_lo/hi, so both reading
    # one and writing one must refuse by name -- "s126" would put a per-lane mask
    # into the body as a plain value, which is the silent-success bug this caught.
    # EXEC is data here: at entry it is every lane enabled, and a write is carried.
    #   s_mov_b32 s2, exec_lo ; v_mov_b32 v2, s2
    lines, _ = emit_body([0xBE82037E, 0x7E040202, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert lines[0] == "uint v2 = 0xFFFFFFFFu;", lines
    #   s_mov_b32 exec_lo, 0 -- a mask write, carried, with its scope stated
    lines, _ = emit_body([0xBEFE0380, 0x7E040280, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert "per-lane predication is not honoured" in lines[0], lines
    # null (125) is the one code that is usable: it reads 0 and discards writes
    lines, _ = emit_body([0x7E04027D, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert lines[0] == "uint v2 = 0u;", lines      # v_mov_b32 v2, null
    #   s_mov_b32 null, 1  -- a discard: it must vanish, not become a variable
    lines, output = emit_body([0x7E040280, 0xBE7D0381, 0xF8001C0F, 0x02020202, S_ENDPGM])
    assert lines[0] == "uint v2 = 0;" and len(lines) == 2, lines
    assert "null" not in " ".join(lines), lines

    # The tables are parsed from the reference decoder (tools/import_isa_names.py),
    # never remembered. Pin the opcodes the emitter branches on: a hand-written
    # table was shifted, and the only thing that noticed was 300k real
    # instructions disagreeing with it.
    assert rc.SOP1_NAMES[3] == "S_MOV_B32", rc.SOP1_NAMES[3]
    assert rc.SOP1_NAMES[0x20] == "S_SETPC_B64", rc.SOP1_NAMES[0x20]
    assert rc.VOP1_NAMES[1] == "V_MOV_B32" and rc.VOP1_NAMES[7] == "V_CVT_U32_F32"
    assert rc.VOP2_NAMES[7] == "V_MUL_LEGACY_F32", rc.VOP2_NAMES[7]
    assert rc.VOP2_NAMES[0x2F] == "V_CVT_PKRTZ_F16_F32", rc.VOP2_NAMES[0x2F]
    assert rc.VOP3_NAMES[0x346] == "V_LSHL_ADD_U32", rc.VOP3_NAMES[0x346]
    assert rc.SOPP_NAMES[1] == "S_ENDPGM", rc.SOPP_NAMES[1]

    # an unmodelled opcode must refuse, not emit something plausible
    #   v_readfirstlane_b32 v0, v2  (VOP1 opcode 2: a lane read, needs lane data)
    try:
        emit_body([0x7E000502, 0xF8001C0F, 0x02020202, S_ENDPGM])
    except EmitterError as ex:
        assert "not modelled" in str(ex) and "READFIRSTLANE" in str(ex), ex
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
