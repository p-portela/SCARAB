#!/usr/bin/env python3
"""gfx10 VOP3 / VOP3P instruction decode, including the native modifiers.

This is the fix for the gap that stops the console corpus from decoding. The
gfx1013 (PS5) decoder refuses a VOP3 whose modifier bits are set unless the
opcode is on a short allow-list, and gfx10.3 (Scarlett) sets those bits in nearly
every shader -- so essentially nothing decoded.

The correct gfx10 behaviour is what the working reference gfx10 -> DXIL
recompiler does: the modifier fields exist in the encoding, so decode them
always. Whether an op *honours* abs/neg is a semantics question for a later
stage, not a reason to refuse the instruction. Nothing here refuses a VOP3.

Field layout (64-bit VOP3: word0 = opcode/dst/modifiers-low, word1 =
srcs/modifiers-high):

    src[i]  = (word1 >> (9*i)) & 0x1FF      i in 0..2
    clamp   = (word0 >> 15) & 1
    neg     = (word1 >> 29) & 0x7           bit i applies to src[i]
    omod    = (word1 >> 27) & 0x3           VOP3 only
    abs     = (word0 >> 8)  & 0x7           VOP3 only (VOP3B reuses 14:8 as sdst)
    opsel   = (word0 >> 11) & 0xF           VOP3
    VOP3P:  negHi = (word0 >> 8) & 0x7, opSel = (word0 >> 11) & 0x7,
            opSelHi = ((word1 >> 27) & 0x3) | ((word0 >> 12) & 0x4)
    dst     = word0 & 0xFF                  (scalar dst for VOPC-in-VOP3)

Source selection: 0..127 scalar/inline, 255 = literal (next dword), 256.. = VGPR
(code - 256), otherwise an inline constant.

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rdna2_classify as rc  # noqa: E402

VOP3_TOP = 0x35
VOP3P_TOP = 0x33
SRC_FIELDS = 3
LITERAL_SENTINEL = 0xFF


def _src_count(opcode, is_vop3p):
    """Sources the encoding carries. gfx10 offsets the opcode space: 0x000..0x0FF
    are VOP3-native, 0x100..0x13F VOP2-in-VOP3, 0x180..0x1FF VOP1-in-VOP3."""
    if is_vop3p:
        return 3
    if opcode < 0x100:
        return 2          # VOP3-native (mostly binary)
    if opcode < 0x140:
        return 2          # VOP2-in-VOP3
    if opcode < 0x180:
        return 2          # VOPC-in-VOP3
    return 1              # VOP1-in-VOP3


def decode_src(code):
    if code <= 127:
        return {"kind": "sgpr", "reg": code}
    if code == LITERAL_SENTINEL:
        return {"kind": "literal"}
    if code >= 256:
        return {"kind": "vgpr", "reg": code - 256}
    return {"kind": "const", "value": code}


def opcode_name(opcode, is_vop3p):
    """Best-effort mnemonic. The offset spaces reuse the VOP2/VOP1 tables;
    VOP3-native and VOPC-in-VOP3 opcodes are reported by id rather than guessed."""
    if is_vop3p:
        return "VOP3P_0x%03x" % opcode
    if 0x100 <= opcode < 0x140:
        base = opcode - 0x100
        return rc.VOP2_NAMES.get(base) or ("VOP2_0x%02x (VOP3)" % base)
    if 0x180 <= opcode < 0x200:
        base = opcode - 0x180
        return rc.VOP1_NAMES.get(base, None) or ("VOP1_0x%02x (VOP3)" % base)
    return "VOP3_0x%03x" % opcode


def decode(words, i):
    """Decode the VOP3/VOP3P instruction at words[i]. Returns a dict, or None if
    words[i] is not VOP3/VOP3P. Never refuses: modifiers are always decoded."""
    if i + 1 >= len(words):
        return None
    w0 = words[i]
    top = w0 >> 26
    if top not in (VOP3_TOP, VOP3P_TOP):
        return None
    is_vop3p = top == VOP3P_TOP
    w1 = words[i + 1]

    opcode = (w0 >> 16) & 0x3FF
    count = _src_count(opcode, is_vop3p)
    srcs = []
    has_literal = False
    for k in range(count):
        code = (w1 >> (9 * k)) & 0x1FF
        s = decode_src(code)
        if s["kind"] == "literal":
            has_literal = True
        srcs.append(s)

    inst = {
        "index": i,
        "family": "VOP3P" if is_vop3p else "VOP3",
        "opcode": opcode,
        "name": opcode_name(opcode, is_vop3p),
        "dst": w0 & 0xFF,
        "srcs": srcs,
        "clamp": (w0 >> 15) & 1,
        "neg": (w1 >> 29) & 0x7,
        "omod": (w1 >> 27) & 0x3,
        "length": 2,
        "modifier_role": modifier_role(opcode, is_vop3p),
    }
    if inst["modifier_role"] == "sdst":
        # word0[14:8] is a scalar destination (or a lane index), not modifiers
        inst["sdst"] = (w0 >> 8) & 0x7F
        inst["abs"] = 0
        inst["opsel"] = 0
        inst["opsel_hi"] = 0
    elif is_vop3p:
        inst["abs"] = (w0 >> 8) & 0x7      # neg_hi in VOP3P
        inst["opsel"] = (w0 >> 11) & 0x7
        inst["opsel_hi"] = ((w1 >> 27) & 0x3) | ((w0 >> 12) & 0x4)
    else:
        inst["abs"] = (w0 >> 8) & 0x7
        inst["opsel"] = (w0 >> 11) & 0xF

    if has_literal:
        if i + 2 < len(words):
            inst["literal"] = words[i + 2]
            inst["length"] = 3
        else:
            inst["literal"] = None
    return inst


# VOP3B: the opcodes whose word0[14:8] is a scalar destination, not abs/opsel.
# Ids taken from two independent implementations on disk -- the reference gfx10
# decoder's VOP3/VOP2 tables and the PS5 decoder's isVop3BCarryOutOpcode /
# isVop3BMadU64Opcode -- which agree on the set. It is a short list, NOT an
# opcode space: everything else carries abs/opsel in those bits.
VOP3B_IDS = frozenset({
    0x128, 0x129, 0x12a,          # v_add_co_ci_u32, v_sub_co_ci_u32, v_subrev_co_ci_u32
    0x16d, 0x16e,                 # v_div_scale_f32, v_div_scale_f64
    0x176, 0x177,                 # v_mad_u64_u32, v_mad_i64_i32
    0x30f, 0x310, 0x319,          # v_add_co_u32, v_sub_co_u32, v_subrev_co_u32
})


def modifier_role(opcode, is_vop3p):
    """Whether word0[14:8] hold source modifiers or a scalar destination.

    True for every VOP3/VOP3P except the VOP3B set, where the in-repo ISA spec
    puts a scalar destination there ("modifier '%s' not allowed for instructions
    in the SDST encoding", docs/isa/xbsc-isa-docs.txt). An earlier version of this
    function treated whole opcode spaces as sdst; that was wrong -- verified
    against both decoders on disk -- and the wrong version inflated the
    scalar-destination share of the census from ~0 to 43%.

    Still documented, not observed: our walk does not align with the vendor
    disassembler on any stream, so the bit roles cannot be cross-checked against
    the vendor yet (docs/isa/vop3-modifiers.md).
    """
    if is_vop3p:
        return "modifiers"
    return "sdst" if opcode in VOP3B_IDS else "modifiers"


def has_modifier_bits(inst):
    """True when any modifier bit field is non-zero, regardless of opcode space."""
    return bool(inst.get("abs") or inst.get("neg") or inst.get("omod")
                or inst.get("clamp") or inst.get("opsel") or inst.get("opsel_hi"))


def uses_modifiers(inst):
    """True when the instruction carries a modifier *and* those bits are the
    modifier fields for its opcode (not a scalar destination)."""
    return inst.get("modifier_role") != "sdst" and has_modifier_bits(inst)


def selftest():
    def w0_of(opcode, top=VOP3_TOP):
        return (top << 26) | (opcode << 16)

    def w1_of(codes, neg=0, omod=0):
        v = 0
        for k, c in enumerate(codes):
            v |= (c & 0x1FF) << (9 * k)
        return v | ((omod & 0x3) << 27) | ((neg & 0x7) << 29)

    # VOP2-in-VOP3 v_add_f32 (VOP2 op 1 -> 0x101), src0 = v0, src1 = v1
    i = decode([w0_of(0x101), w1_of([256, 257])], 0)
    assert i["family"] == "VOP3" and i["opcode"] == 0x101, i
    assert i["srcs"][0] == {"kind": "vgpr", "reg": 0}, i["srcs"]
    assert i["srcs"][1] == {"kind": "vgpr", "reg": 1}, i["srcs"]
    assert not uses_modifiers(i), i

    # neg (w1 bit 29) and abs (w0 bits 10:8) must both decode
    i = decode([w0_of(0x101), w1_of([256, 257], neg=1)], 0)
    assert i["neg"] == 1 and i["abs"] == 0, i
    i = decode([w0_of(0x101) | (1 << 8), w1_of([256, 257])], 0)
    assert i["abs"] == 1 and uses_modifiers(i), i

    # clamp (w0 bit 15) and omod (w1 bits 28:27)
    i = decode([w0_of(0x101) | (1 << 15), w1_of([256, 257], omod=2)], 0)
    assert i["clamp"] == 1 and i["omod"] == 2, i

    # a literal source (code 255) adds a third dword
    i = decode([w0_of(0x101), w1_of([255]), 0xDEADBEEF], 0)
    assert i["srcs"][0]["kind"] == "literal" and i["literal"] == 0xDEADBEEF \
        and i["length"] == 3, i
    # truncated: the literal word is absent, so the length stays 2 (same rule the
    # walker uses) rather than claiming a word that is not there
    i = decode([w0_of(0x101), w1_of([255])], 0)
    assert i["length"] == 2 and i["literal"] is None, i

    # VOP3P decodes its own modifier layout
    i = decode([w0_of(0x000, VOP3P_TOP), w1_of([256, 257, 258])], 0)
    assert i["family"] == "VOP3P" and "opsel_hi" in i, i

    # VOP3B (a short opcode list, not a space): word0[14:8] is a scalar
    # destination, so it must NOT be reported as abs/opsel. The field is 7 bits.
    i = decode([w0_of(0x129) | (86 << 8), w1_of([256, 257])], 0)
    assert i["modifier_role"] == "sdst" and i["abs"] == 0 and i["opsel"] == 0, i
    assert i["sdst"] == 86 and not uses_modifiers(i), i

    # a non-VOP3B opcode in the same space keeps its abs/opsel fields
    i = decode([w0_of(0x101) | (1 << 8), w1_of([256, 257])], 0)
    assert i["modifier_role"] == "modifiers" and i["abs"] == 1, i
    i = decode([w0_of(0x182) | (1 << 8), w1_of([256, 257])], 0)
    assert i["modifier_role"] == "modifiers" and i["abs"] == 1, i

    # a non-VOP3 word is not claimed
    assert decode([0xBF810000, 0], 0) is None
    print("gfx10_vop3 selftest: ok")
    return 0


if __name__ == "__main__":
    sys.exit(selftest())
