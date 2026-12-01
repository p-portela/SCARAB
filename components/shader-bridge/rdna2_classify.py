#!/usr/bin/env python3
"""RDNA2 (gfx10) instruction-family classifier + length-aware walker.

Encoding rules taken from the AMD RDNA2 ISA machine-readable XML via
the upstream shader recompiler core/shader/recompiler/RdnaDecoder/src/RdnaInstructionDecoder.cpp
(GetRdnaInstructionFamily) and the per-family decoders in the same directory.

Stdlib only.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela

# (word >> 26) -> family, for the "top bits != 00/10" space
_SW26 = {
    0x32: "VINTRP", 0x33: "VOP3P", 0x35: "VOP3", 0x36: "DS",
    0x37: "FLAT", 0x38: "MUBUF", 0x3A: "MTBUF", 0x3C: "MIMG",
    0x3D: "SMEM", 0x3E: "EXP",
}
# families that occupy two dwords in their base form
TWO_WORD = {"VOP3", "VOP3P", "SMEM", "MUBUF", "MTBUF", "FLAT", "DS", "EXP"}
VOP3_TOP = 0x35
VOP3P_TOP = 0x33


def family(word):
    """Return the RDNA2 instruction family for a 32-bit code word (or 'UNKNOWN')."""
    if (word & 0x80000000) == 0:
        sel = (word >> 25) & 0x3F
        if sel == 0x3E:
            return "VOPC"
        if sel == 0x3F:
            return "VOP1"
        return "VOP2"
    if (word & 0xC0000000) == 0x80000000:
        op = (word >> 23) & 0x7F
        if op == 0x7D:
            return "SOP1"
        if op == 0x7E:
            return "SOPC"
        if op == 0x7F:
            return "SOPP"
        return "SOPK" if op >= 0x60 else "SOP2"
    return _SW26.get(word >> 26, "UNKNOWN")


def sopp_opcode(word):
    return (word >> 16) & 0x7F


def vop1_opcode(word):
    # bits 16:9. Reading 24:17 here (the old bug) returns the *destination*
    # register instead: 0x7e040280 came out as opcode 2 / V_READFIRSTLANE_B32
    # where the decoder reports opcode 1 / v_mov_b32 v2, 0.
    return (word >> 9) & 0xFF


def vopc_opcode(word):
    """VOPC's opcode sits at bits 24:17, not 16:9 like VOP1 -- the two share their
    top bits, so reading VOP1's field here reads a destination register."""
    return (word >> 17) & 0xFF


def vop2_opcode(word):
    return (word >> 25) & 0x3F


def sop1_opcode(word):
    return (word >> 8) & 0xFF


def sop2_opcode(word):
    return (word >> 23) & 0x7F


def sopk_opcode(word):
    return (word >> 23) & 0x1F


def vop3_opcode(word):
    """VOP3 carries a 10-bit opcode at bits 25:16; VOP3P a 7-bit one."""
    return (word >> 16) & 0x3FF


def vop3p_opcode(word):
    return (word >> 16) & 0x7F


def mimg_nsa(word):
    # nsa field is in dword1 for MIMG
    return None


# A 1-dword family carries a second dword when its SRC0 field is the literal
# sentinel 0xFF. Not applying this is why the walker drifts: the literal dword
# gets decoded as an opcode and every boundary after it is wrong. Measured
# against the vendor disassembler -- tools/xbsc_corpus_compare.py.
LITERAL_OPERANDS = True
LITERAL_FAMS = {"VOP1", "VOP2", "VOPC", "SOP1", "SOP2", "SOPC"}

# A 1-dword instruction carries a second dword when SRC0 mixes in one of these
# sub-encodings, not only the literal sentinel 0xFF: SDWA (0xF9), DPP16 (0xFA),
# DPP8 (0xE9) and DPP8 with fetch-inactive (0xEA) all append a control dword.
# Source: the sibling gfx10 -> DXIL recompiler's decoder (VIctory, GPL-3.0),
# `gfx10/mod.rs::instruction`, which groups exactly these five -- and the vendor
# disassembler, which the decode-agreement gate measures.
EXTRA_WORD_SRC0 = {0xFF, 0xF9, 0xFA, 0xE9, 0xEA}

# VOP2 opcodes that always carry their constant in a second dword: the constant
# is the point of the instruction, so the src0-sentinel rule does not cover them.
VOP2_FIXED_EXTRA = {"V_MADMK_F32", "V_MADAK_F32", "V_FMAMK_F32", "V_FMAAK_F32",
                    "V_MADMK_F16", "V_MADAK_F16", "V_FMAMK_F16", "V_FMAAK_F16"}

# SOPK is one dword except this one, which carries a 32-bit immediate. Getting it
# wrong shifts every following instruction by a dword: it was the largest single
# boundary bug in the corpus (12,171 streams stopped there).
SOPK_IMM32 = 0x15   # S_SETREG_IMM32_B32

# SOP1/SOPK instructions that move control flow. Everything else in those families
# writes SGPRs/SCC only, which the emitter never reads (see docs/shader-phase1.md).
SOP1_FLOW = {0x20, 0x21, 0x22, 0x23}   # s_getpc_b64, s_setpc_b64, s_swappc_b64, s_rfe_b64
SOPK_FLOW = {0x16}                      # s_call_b64


def src0_of(fam, word):
    """The SRC0 field for the 1-dword families that can carry a literal.

    VOP1 keeps SRC0 at [7:0] just like VOP2 -- confirmed against the vendor, which
    merges a VOP1 whose SRC0 is 0xFF with the constant dword that follows it.
    """
    if fam in ("VOP1", "VOP2", "VOPC", "SOP1", "SOP2", "SOPC"):
        return word & 0xFF
    return None


def vop3_source_count(opcode):
    """How many 9-bit source fields a VOP3 encoding carries, for naming only.

    gfx10 offsets the opcode space: 0x100..0x13F VOP2-in-VOP3, 0x140..0x17F
    VOP3-native ternary (mad/div_scale), 0x180..0x1FF VOP1-in-VOP3, the rest
    native. This is NOT the literal rule -- see vop3_has_literal.
    """
    if opcode < 0x100:
        return 2
    if opcode < 0x140:
        return 2
    if opcode < 0x180:
        return 3
    if opcode < 0x200:
        return 1
    return 3


def vop3_has_literal(words, i):
    """VOP3/VOP3P carry a third dword when ANY of the three 9-bit source fields
    (word1 bits 0, 9, 18) is the literal sentinel 0xFF.

    The check is unconditional -- it does not consult the opcode's nominal source
    count. Measured over the whole corpus (tools/walk_rules.py): the
    unconditional rule walks 98.4% of 25,321 console streams to an exact
    s_endpgm on the final dword, vs 80.8% for an opcode-aware count. Skipping an
    unused field loses alignment on the dominant blocker bucket -- the words
    reported as "unknown instruction family" 0x30/0x31/0x34/0x39/0x3b/0x3f are
    the literal payload of a VOP3 whose opcode nominally has fewer sources.
    """
    if i + 1 >= len(words):
        return False
    w1 = words[i + 1]
    return any(((w1 >> (9 * k)) & 0x1FF) == 0xFF for k in range(3))


def instr_length(words, i):
    """Instruction length in dwords at words[i]. Returns (len, family).

    Measured against the vendor disassembler, not inferred: a linear sweep that
    merges or splits one instruction drifts for the rest of the stream, so every
    rule here is one the vendor's own decoder agrees with.
    """
    w = words[i]
    fam = family(w)
    if fam == "MIMG":
        # MIMG length = 2 + nsa (see RdnaImageOpDecoder); the vendor merges the
        # payload word into the instruction.
        nsa = (w >> 1) & 0x3
        return 2 + nsa, fam
    if fam in ("VOP3", "VOP3P"):
        return (3 if vop3_has_literal(words, i) else 2), fam
    if fam == "SOPK":
        if sopk_opcode(w) == SOPK_IMM32 and i + 1 < len(words):
            return 2, fam
        return 1, fam
    if fam in TWO_WORD:
        return 2, fam
    if LITERAL_OPERANDS and fam in LITERAL_FAMS:
        if i + 1 >= len(words):
            return 1, fam
        if fam in ("VOP1", "VOP2", "VOPC"):
            # SRC0 is the 9-bit field. The sentinel values are 8-bit, so 0x1E9
            # (a VGPR address) is NOT the SDWA sentinel 0xE9 -- comparing the low
            # byte instead over-consumed a dword on 143 streams.
            if (w & 0x1FF) in EXTRA_WORD_SRC0:
                return 2, fam
            if fam == "VOP2" and name_of("VOP2", w) in VOP2_FIXED_EXTRA:
                return 2, fam
            return 1, fam
        # SOP1/SOPC/SOP2 have 8-bit source fields and only the 0xFF literal.
        if fam == "SOP1":
            return 2 if (w & 0xFF) == 0xFF else 1, fam
        if (w & 0xFF) == 0xFF or ((w >> 8) & 0xFF) == 0xFF:
            return 2, fam
    return 1, fam


def walk(words, start=0, end=None):
    """Yield (index, length, family) walking the stream."""
    if end is None:
        end = len(words)
    i = start
    while i < end:
        n, fam = instr_length(words, i)
        yield i, n, fam
        i += n


# The SOPP opcodes that end a path (shader_ir.cpp sopp_stops): s_endpgm,
# s_endpgm_saved, s_endpgm_ordered_ps_done, s_code_end.
SOPP_STOPS = (1, 27, 30, 31)
SOPP_BRANCH = 2                                             # s_branch
SOPP_CBRANCH = tuple(range(4, 10)) + tuple(range(23, 27))   # s_cbranch_*
PAD_WORD = 0xBF9F0000


def reach(words, start=0):
    """[(index, length, family)] reached by following control flow from `start`.

    The control-flow twin of walk() and the model the C++ IR is gated against
    (components/shader-bridge/src/shader_ir.cpp). An instruction is decoded the
    first time it is reached; fall-through and conditional branches are followed,
    an unconditional branch only to its target, and a terminator ends its path.
    Words never reached -- dead code after an unconditional branch, a constant
    table after the program -- are not decoded, which is the whole point: a linear
    walk decodes them, and the corpus has streams that do.

    An unresolved indirect jump (s_setpc_b64) cannot be followed, so its
    fall-through is decoded to keep the program's extent.
    """
    n = len(words)
    seen = set()
    work = [start]
    out = []
    while work:
        at = work.pop()
        if at < 0 or at >= n or at in seen:
            continue
        seen.add(at)
        if words[at] == PAD_WORD:
            continue
        fam = family(words[at])
        ln = instr_length(words, at)
        ln = ln[0] if isinstance(ln, tuple) else ln
        out.append((at, ln, fam))
        off = words[at] & 0xFFFF
        if off >= 0x8000:
            off -= 0x10000
        if fam == "SOPP":
            op = sopp_opcode(words[at])
            if op in SOPP_STOPS:
                continue                          # a terminator: no successor
            if op == SOPP_BRANCH:
                work.append(at + ln + off)        # the target only
                continue
            if op in SOPP_CBRANCH:
                work.append(at + ln)              # both ways
                work.append(at + ln + off)
                continue
        elif fam == "SOPK" and sopk_opcode(words[at]) == 22:
            work.append(at + ln)                  # s_call_b64: both ways
            work.append(at + ln + off)
            continue
        elif fam == "SOP1" and sop1_opcode(words[at]) == 32:
            work.append(at + ln)                  # s_setpc_b64: keep the extent
            continue
        work.append(at + ln)                      # the ordinary fall-through
    out.sort()
    return out


# SOPP_NAMES (scalar program control): 37 opcodes, parsed from the reference decoder.
SOPP_NAMES = {
    0: "S_NOP", 1: "S_ENDPGM", 2: "S_BRANCH", 3: "S_WAKEUP",
    4: "S_CBRANCH_SCC0", 5: "S_CBRANCH_SCC1", 6: "S_CBRANCH_VCCZ", 7: "S_CBRANCH_VCCNZ",
    8: "S_CBRANCH_EXECZ", 9: "S_CBRANCH_EXECNZ", 10: "S_BARRIER", 11: "S_SETKILL",
    12: "S_WAITCNT", 13: "S_SETHALT", 14: "S_SLEEP", 15: "S_SETPRIO",
    16: "S_SENDMSG", 17: "S_SENDMSGHALT", 18: "S_TRAP", 19: "S_ICACHE_INV",
    20: "S_INCPERFLEVEL", 21: "S_DECPERFLEVEL", 22: "S_TTRACEDATA", 23: "S_CBRANCH_CDBGSYS",
    24: "S_CBRANCH_CDBGUSER", 25: "S_CBRANCH_CDBGSYS_OR_USER", 26: "S_CBRANCH_CDBGSYS_AND_USER", 27: "S_ENDPGM_SAVED",
    30: "S_ENDPGM_ORDERED_PS_DONE", 31: "S_CODE_END", 32: "S_INST_PREFETCH", 33: "S_CLAUSE",
    34: "S_WAIT_IDLE", 35: "S_WAITCNT_DEPCTR", 36: "S_ROUND_MODE", 37: "S_DENORM_MODE",
    40: "S_TTRACEDATA_IMM",
}
# SOP1_NAMES (scalar one-source): 66 opcodes, parsed from the reference decoder.
SOP1_NAMES = {
    3: "S_MOV_B32", 4: "S_MOV_B64", 5: "S_CMOV_B32", 6: "S_CMOV_B64",
    7: "S_NOT_B32", 8: "S_NOT_B64", 9: "S_WQM_B32", 10: "S_WQM_B64",
    11: "S_BREV_B32", 12: "S_BREV_B64", 13: "S_BCNT0_I32_B32", 14: "S_BCNT0_I32_B64",
    15: "S_BCNT1_I32_B32", 16: "S_BCNT1_I32_B64", 17: "S_FF0_I32_B32", 18: "S_FF0_I32_B64",
    19: "S_FF1_I32_B32", 20: "S_FF1_I32_B64", 21: "S_FLBIT_I32_B32", 22: "S_FLBIT_I32_B64",
    23: "S_FLBIT_I32", 24: "S_FLBIT_I32_I64", 25: "S_SEXT_I32_I8", 26: "S_SEXT_I32_I16",
    27: "S_BITSET0_B32", 28: "S_BITSET0_B64", 29: "S_BITSET1_B32", 30: "S_BITSET1_B64",
    31: "S_GETPC_B64", 32: "S_SETPC_B64", 33: "S_SWAPPC_B64", 34: "S_RFE_B64",
    36: "S_AND_SAVEEXEC_B64", 37: "S_OR_SAVEEXEC_B64", 38: "S_XOR_SAVEEXEC_B64", 39: "S_ANDN2_SAVEEXEC_B64",
    40: "S_ORN2_SAVEEXEC_B64", 41: "S_NAND_SAVEEXEC_B64", 42: "S_NOR_SAVEEXEC_B64", 43: "S_XNOR_SAVEEXEC_B64",
    44: "S_QUADMASK_B32", 45: "S_QUADMASK_B64", 46: "S_MOVRELS_B32", 47: "S_MOVRELS_B64",
    48: "S_MOVRELD_B32", 49: "S_MOVRELD_B64", 52: "S_ABS_I32", 53: "S_MOV_FED_B32",
    55: "S_ANDN1_SAVEEXEC_B64", 56: "S_ORN1_SAVEEXEC_B64", 57: "S_ANDN1_WREXEC_B64", 58: "S_ANDN2_WREXEC_B64",
    59: "S_BITREPLICATE_B64_B32", 60: "S_AND_SAVEEXEC_B32", 61: "S_OR_SAVEEXEC_B32", 62: "S_XOR_SAVEEXEC_B32",
    63: "S_ANDN2_SAVEEXEC_B32", 64: "S_ORN2_SAVEEXEC_B32", 65: "S_NAND_SAVEEXEC_B32", 66: "S_NOR_SAVEEXEC_B32",
    67: "S_XNOR_SAVEEXEC_B32", 68: "S_ANDN1_SAVEEXEC_B32", 69: "S_ORN1_SAVEEXEC_B32", 70: "S_ANDN1_WREXEC_B32",
    71: "S_ANDN2_WREXEC_B32", 73: "S_MOVRELSD_2_B32",
}
# VOP1_NAMES (vector one-source): 81 opcodes, parsed from the reference decoder.
VOP1_NAMES = {
    0: "V_NOP", 1: "V_MOV_B32", 2: "V_READFIRSTLANE_B32", 3: "V_CVT_I32_F64",
    4: "V_CVT_F64_I32", 5: "V_CVT_F32_I32", 6: "V_CVT_F32_U32", 7: "V_CVT_U32_F32",
    8: "V_CVT_I32_F32", 10: "V_CVT_F16_F32", 11: "V_CVT_F32_F16", 12: "V_CVT_RPI_I32_F32",
    13: "V_CVT_FLR_I32_F32", 14: "V_CVT_OFF_F32_I4", 15: "V_CVT_F32_F64", 16: "V_CVT_F64_F32",
    17: "V_CVT_F32_UBYTE0", 18: "V_CVT_F32_UBYTE1", 19: "V_CVT_F32_UBYTE2", 20: "V_CVT_F32_UBYTE3",
    21: "V_CVT_U32_F64", 22: "V_CVT_F64_U32", 23: "V_TRUNC_F64", 24: "V_CEIL_F64",
    25: "V_RNDNE_F64", 26: "V_FLOOR_F64", 27: "V_PIPEFLUSH", 32: "V_FRACT_F32",
    33: "V_TRUNC_F32", 34: "V_CEIL_F32", 35: "V_RNDNE_F32", 36: "V_FLOOR_F32",
    37: "V_EXP_F32", 39: "V_LOG_F32", 42: "V_RCP_F32", 43: "V_RCP_IFLAG_F32",
    46: "V_RSQ_F32", 47: "V_RCP_F64", 49: "V_RSQ_F64", 51: "V_SQRT_F32",
    52: "V_SQRT_F64", 53: "V_SIN_F32", 54: "V_COS_F32", 55: "V_NOT_B32",
    56: "V_BFREV_B32", 57: "V_FFBH_U32", 58: "V_FFBL_B32", 59: "V_FFBH_I32",
    60: "V_FREXP_EXP_I32_F64", 61: "V_FREXP_MANT_F64", 62: "V_FRACT_F64", 63: "V_FREXP_EXP_I32_F32",
    64: "V_FREXP_MANT_F32", 65: "V_CLREXCP", 66: "V_MOVRELD_B32", 67: "V_MOVRELS_B32",
    68: "V_MOVRELSD_B32", 72: "V_MOVRELSD_2_B32", 80: "V_CVT_F16_U16", 81: "V_CVT_F16_I16",
    82: "V_CVT_U16_F16", 83: "V_CVT_I16_F16", 84: "V_RCP_F16", 85: "V_SQRT_F16",
    86: "V_RSQ_F16", 87: "V_LOG_F16", 88: "V_EXP_F16", 89: "V_FREXP_MANT_F16",
    90: "V_FREXP_EXP_I16_F16", 91: "V_FLOOR_F16", 92: "V_CEIL_F16", 93: "V_TRUNC_F16",
    94: "V_RNDNE_F16", 95: "V_FRACT_F16", 96: "V_SIN_F16", 97: "V_COS_F16",
    98: "V_SAT_PK_U8_I16", 99: "V_CVT_NORM_I16_F16", 100: "V_CVT_NORM_U16_F16", 101: "V_SWAP_B32",
    104: "V_SWAPREL_B32",
}
# VOP2_NAMES (vector two-source): 50 opcodes, parsed from the reference decoder.
VOP2_NAMES = {
    1: "V_CNDMASK_B32", 2: "V_DOT2C_F32_F16", 3: "V_ADD_F32", 4: "V_SUB_F32",
    5: "V_SUBREV_F32", 6: "V_MAC_LEGACY_F32", 7: "V_MUL_LEGACY_F32", 8: "V_MUL_F32",
    9: "V_MUL_I32_I24", 10: "V_MUL_HI_I32_I24", 11: "V_MUL_U32_U24", 12: "V_MUL_HI_U32_U24",
    13: "V_DOT4C_I32_I8", 15: "V_MIN_F32", 16: "V_MAX_F32", 17: "V_MIN_I32",
    18: "V_MAX_I32", 19: "V_MIN_U32", 20: "V_MAX_U32", 22: "V_LSHRREV_B32",
    24: "V_ASHRREV_I32", 26: "V_LSHLREV_B32", 27: "V_AND_B32", 28: "V_OR_B32",
    29: "V_XOR_B32", 30: "V_XNOR_B32", 31: "V_MAC_F32", 32: "V_MADMK_F32",
    33: "V_MADAK_F32", 37: "V_ADD_NC_U32", 38: "V_SUB_NC_U32", 39: "V_SUBREV_NC_U32",
    40: "V_ADD_CO_CI_U32", 41: "V_SUB_CO_CI_U32", 42: "V_SUBREV_CO_CI_U32", 43: "V_FMAC_F32",
    44: "V_FMAMK_F32", 45: "V_FMAAK_F32", 47: "V_CVT_PKRTZ_F16_F32", 50: "V_ADD_F16",
    51: "V_SUB_F16", 52: "V_SUBREV_F16", 53: "V_MUL_F16", 54: "V_FMAC_F16",
    55: "V_FMAMK_F16", 56: "V_FMAAK_F16", 57: "V_MAX_F16", 58: "V_MIN_F16",
    59: "V_LDEXP_F16", 60: "V_PK_FMAC_F16",
}

# SOPK_NAMES (scalar with a 16-bit immediate): 27 opcodes, parsed from the reference decoder.
SOPK_NAMES = {
    0: "S_MOVK_I32", 1: "S_VERSION", 2: "S_CMOVK_I32", 3: "S_CMPK_EQ_I32",
    4: "S_CMPK_LG_I32", 5: "S_CMPK_GT_I32", 6: "S_CMPK_GE_I32", 7: "S_CMPK_LT_I32",
    8: "S_CMPK_LE_I32", 9: "S_CMPK_EQ_U32", 10: "S_CMPK_LG_U32", 11: "S_CMPK_GT_U32",
    12: "S_CMPK_GE_U32", 13: "S_CMPK_LT_U32", 14: "S_CMPK_LE_U32", 15: "S_ADDK_I32",
    16: "S_MULK_I32", 18: "S_GETREG_B32", 19: "S_SETREG_B32", 21: "S_SETREG_IMM32_B32",
    22: "S_CALL_B64", 23: "S_WAITCNT_VSCNT", 24: "S_WAITCNT_VMCNT", 25: "S_WAITCNT_EXPCNT",
    26: "S_WAITCNT_LGKMCNT", 27: "S_SUBVECTOR_LOOP_BEGIN", 28: "S_SUBVECTOR_LOOP_END",
}

# SOP2_NAMES (scalar two-source): 51 opcodes, parsed from the reference decoder.
SOP2_NAMES = {
    0: "S_ADD_U32", 1: "S_SUB_U32", 2: "S_ADD_I32", 3: "S_SUB_I32",
    4: "S_ADDC_U32", 5: "S_SUBB_U32", 6: "S_MIN_I32", 7: "S_MIN_U32",
    8: "S_MAX_I32", 9: "S_MAX_U32", 10: "S_CSELECT_B32", 11: "S_CSELECT_B64",
    14: "S_AND_B32", 15: "S_AND_B64", 16: "S_OR_B32", 17: "S_OR_B64",
    18: "S_XOR_B32", 19: "S_XOR_B64", 20: "S_ANDN2_B32", 21: "S_ANDN2_B64",
    22: "S_ORN2_B32", 23: "S_ORN2_B64", 24: "S_NAND_B32", 25: "S_NAND_B64",
    26: "S_NOR_B32", 27: "S_NOR_B64", 28: "S_XNOR_B32", 29: "S_XNOR_B64",
    30: "S_LSHL_B32", 31: "S_LSHL_B64", 32: "S_LSHR_B32", 33: "S_LSHR_B64",
    34: "S_ASHR_I32", 35: "S_ASHR_I64", 36: "S_BFM_B32", 37: "S_BFM_B64",
    38: "S_MUL_I32", 39: "S_BFE_U32", 40: "S_BFE_I32", 41: "S_BFE_U64",
    42: "S_BFE_I64", 44: "S_ABSDIFF_I32", 46: "S_LSHL1_ADD_U32", 47: "S_LSHL2_ADD_U32",
    48: "S_LSHL3_ADD_U32", 49: "S_LSHL4_ADD_U32", 50: "S_PACK_LL_B32_B16", 51: "S_PACK_LH_B32_B16",
    52: "S_PACK_HH_B32_B16", 53: "S_MUL_HI_U32", 54: "S_MUL_HI_I32",
}


def name_of(fam, word, second=None):
    if fam == "SOPP":
        return SOPP_NAMES.get(sopp_opcode(word), "SOPP_%d" % sopp_opcode(word))
    if fam == "SOP1":
        return SOP1_NAMES.get(sop1_opcode(word), "SOP1_%d" % sop1_opcode(word))
    if fam == "SOP2":
        return SOP2_NAMES.get(sop2_opcode(word), "SOP2_%d" % sop2_opcode(word))
    if fam == "SOPK":
        return SOPK_NAMES.get(sopk_opcode(word), "SOPK_%d" % sopk_opcode(word))
    if fam == "VOP1":
        return VOP1_NAMES.get(vop1_opcode(word), "VOP1_%d" % vop1_opcode(word))
    if fam == "VOP2":
        return VOP2_NAMES.get(vop2_opcode(word), "VOP2_%d" % vop2_opcode(word))
    return fam


# ---------------------------------------------------------------------------
# The single-dword operand layout, measured rather than assumed.
#
# VOP1: enc[31:25]=0x3F, dst[24:17], op[16:9], src0[8:0]
# VOP2: op[31:25],          dst[24:17], src1[16:9], src0[8:0]
#
# dst was measured at 353,709/353,709 (100.0%) over VOP2 instructions: the field
# at bits 24:17 equals the destination register the local decoder reports, in
# every case, while neighbouring offsets match only by chance (~1/256). src0's
# field is the one every inline constant decodes through below with zero
# ambiguity, which is the same kind of check on the same bits.
#
# Inline constants: codes 128..192 are the integers 0..64 (value = code - 128).
# Measured over 49 codes and ~20k operands with no code mapping to two values.
# That is why a decoder reading `src0=0` for our field 0x80 is right and an
# emitter that guessed {0: 0.0, 1: 1.0} is wrong: 0x80 is the integer 0, and the
# 0..127 codes are the separate (unmodelled here) float constant space.
# ---------------------------------------------------------------------------
INLINE_INT_BASE = 128
INLINE_INT_MAX = 192

# the leading record every extracted span carries, see
# docs/isa/shader-isa-notes.md section 8
RECORD_TOP = 0x35
RECORD_OP = 0x180
RECORD_WORDS = 6


def strip_record(words):
    """Drop the leading non-code record, or return `words` untouched.

    Words 0..2 and 3..5 are two 3-dword entries (encoding 0x35, opcode 0x180,
    third dword unique per shader) present at exactly those positions in all
    25,321 corpus streams, VS/PS/CS/MS alike. Detected, not assumed.
    """
    for start in (0, 3):
        if len(words) < start + 3:
            return words
        if (words[start] >> 26) != RECORD_TOP or \
                ((words[start] >> 16) & 0x3FF) != RECORD_OP:
            return words
    return words[RECORD_WORDS:]


# Operand codes 0..127 are NOT all general scalars: the top codes name registers
# with their own meaning (VIctory gfx10/fields.rs, "Scalar registers by operand
# code"). Calling 126 "s126" reads EXEC -- a per-lane mask -- as if it were data,
# which is how the wrong value would silently reach an emitted body.
SPECIAL_SCALARS = {106: "vcc_lo", 107: "vcc_hi", 124: "m0", 125: "null",
                   126: "exec_lo", 127: "exec_hi"}
INLINE_SPECIALS = {251: "vccz", 252: "execz", 253: "scc", 254: "lds_direct"}


def scalar_operand(code):
    """("sgpr", "s12") / ("special", "exec_lo") for a scalar operand code, or
    None when the code is not a scalar register at all."""
    if code <= 105:
        return "sgpr", "s%d" % code
    if 108 <= code <= 123:
        return "special", "ttmp%d" % (code - 108)
    name = SPECIAL_SCALARS.get(code)
    return ("special", name) if name else None


def inline_int(code):
    """The integer an inline-constant code selects, or None if it is not one."""
    if INLINE_INT_BASE <= code <= INLINE_INT_MAX:
        return code - INLINE_INT_BASE
    return None


# The whole inline-constant space, as a 32-bit value. Taken from the reference
# decoder (VIctory resource.rs::inline, GPL-3.0), which is the same table the
# hardware uses: 128..192 integers 0..64, 193..208 negative integers, 240..248
# floats. 209..239 and 249..255 select nothing and must be refused.
INLINE_FLOATS = {240: 0x3F000000,   #  0.5
                 241: 0xBF000000,   # -0.5
                 242: 0x3F800000,   #  1.0
                 243: 0xBF800000,   # -1.0
                 244: 0x40000000,   #  2.0
                 245: 0xC0000000,   # -2.0
                 246: 0x40800000,   #  4.0
                 247: 0xC0800000,   # -4.0
                 248: 0x3E22F983}   #  1/(2*pi)


def inline_bits(code):
    """The 32-bit value an inline-constant code selects, or None."""
    if 128 <= code <= 192:
        return code - 128
    if 193 <= code <= 208:
        return (192 - code) & 0xFFFFFFFF
    return INLINE_FLOATS.get(code)


def vop1_fields(word):
    """(dst, src0) of a single-dword VOP1, per the measured layout."""
    return (word >> 17) & 0xFF, word & 0x1FF


def vop2_fields(word):
    """(dst, src1, src0) of a single-dword VOP2, per the measured layout."""
    return (word >> 17) & 0xFF, (word >> 9) & 0xFF, word & 0x1FF


# SOPC_NAMES (scalar compare (writes SCC only)): 18 opcodes, parsed from the reference decoder.
SOPC_NAMES = {
    0: "S_CMP_EQ_I32", 1: "S_CMP_LG_I32", 2: "S_CMP_GT_I32", 3: "S_CMP_GE_I32",
    4: "S_CMP_LT_I32", 5: "S_CMP_LE_I32", 6: "S_CMP_EQ_U32", 7: "S_CMP_LG_U32",
    8: "S_CMP_GT_U32", 9: "S_CMP_GE_U32", 10: "S_CMP_LT_U32", 11: "S_CMP_LE_U32",
    12: "S_BITCMP0_B32", 13: "S_BITCMP1_B32", 14: "S_BITCMP0_B64", 15: "S_BITCMP1_B64",
    18: "S_CMP_EQ_U64", 19: "S_CMP_LG_U64",
}


# VOPC_NAMES (vector compare (writes a lane mask)): 190 opcodes, parsed from the reference decoder.
VOPC_NAMES = {
    0: "V_CMP_F_F32", 1: "V_CMP_LT_F32", 2: "V_CMP_EQ_F32", 3: "V_CMP_LE_F32",
    4: "V_CMP_GT_F32", 5: "V_CMP_LG_F32", 6: "V_CMP_GE_F32", 7: "V_CMP_O_F32",
    8: "V_CMP_U_F32", 9: "V_CMP_NGE_F32", 10: "V_CMP_NLG_F32", 11: "V_CMP_NGT_F32",
    12: "V_CMP_NLE_F32", 13: "V_CMP_NEQ_F32", 14: "V_CMP_NLT_F32", 15: "V_CMP_TRU_F32",
    16: "V_CMPX_F_F32", 17: "V_CMPX_LT_F32", 18: "V_CMPX_EQ_F32", 19: "V_CMPX_LE_F32",
    20: "V_CMPX_GT_F32", 21: "V_CMPX_LG_F32", 22: "V_CMPX_GE_F32", 23: "V_CMPX_O_F32",
    24: "V_CMPX_U_F32", 25: "V_CMPX_NGE_F32", 26: "V_CMPX_NLG_F32", 27: "V_CMPX_NGT_F32",
    28: "V_CMPX_NLE_F32", 29: "V_CMPX_NEQ_F32", 30: "V_CMPX_NLT_F32", 31: "V_CMPX_TRU_F32",
    32: "V_CMP_F_F64", 33: "V_CMP_LT_F64", 34: "V_CMP_EQ_F64", 35: "V_CMP_LE_F64",
    36: "V_CMP_GT_F64", 37: "V_CMP_LG_F64", 38: "V_CMP_GE_F64", 39: "V_CMP_O_F64",
    40: "V_CMP_U_F64", 41: "V_CMP_NGE_F64", 42: "V_CMP_NLG_F64", 43: "V_CMP_NGT_F64",
    44: "V_CMP_NLE_F64", 45: "V_CMP_NEQ_F64", 46: "V_CMP_NLT_F64", 47: "V_CMP_TRU_F64",
    48: "V_CMPX_F_F64", 49: "V_CMPX_LT_F64", 50: "V_CMPX_EQ_F64", 51: "V_CMPX_LE_F64",
    52: "V_CMPX_GT_F64", 53: "V_CMPX_LG_F64", 54: "V_CMPX_GE_F64", 55: "V_CMPX_O_F64",
    56: "V_CMPX_U_F64", 57: "V_CMPX_NGE_F64", 58: "V_CMPX_NLG_F64", 59: "V_CMPX_NGT_F64",
    60: "V_CMPX_NLE_F64", 61: "V_CMPX_NEQ_F64", 62: "V_CMPX_NLT_F64", 63: "V_CMPX_TRU_F64",
    128: "V_CMP_F_I32", 129: "V_CMP_LT_I32", 130: "V_CMP_EQ_I32", 131: "V_CMP_LE_I32",
    132: "V_CMP_GT_I32", 133: "V_CMP_NE_I32", 134: "V_CMP_GE_I32", 135: "V_CMP_T_I32",
    136: "V_CMP_CLASS_F32", 137: "V_CMP_LT_I16", 138: "V_CMP_EQ_I16", 139: "V_CMP_LE_I16",
    140: "V_CMP_GT_I16", 141: "V_CMP_NE_I16", 142: "V_CMP_GE_I16", 143: "V_CMP_CLASS_F16",
    144: "V_CMPX_F_I32", 145: "V_CMPX_LT_I32", 146: "V_CMPX_EQ_I32", 147: "V_CMPX_LE_I32",
    148: "V_CMPX_GT_I32", 149: "V_CMPX_NE_I32", 150: "V_CMPX_GE_I32", 151: "V_CMPX_T_I32",
    152: "V_CMPX_CLASS_F32", 153: "V_CMPX_LT_I16", 154: "V_CMPX_EQ_I16", 155: "V_CMPX_LE_I16",
    156: "V_CMPX_GT_I16", 157: "V_CMPX_NE_I16", 158: "V_CMPX_GE_I16", 159: "V_CMPX_CLASS_F16",
    160: "V_CMP_F_I64", 161: "V_CMP_LT_I64", 162: "V_CMP_EQ_I64", 163: "V_CMP_LE_I64",
    164: "V_CMP_GT_I64", 165: "V_CMP_NE_I64", 166: "V_CMP_GE_I64", 167: "V_CMP_T_I64",
    168: "V_CMP_CLASS_F64", 169: "V_CMP_LT_U16", 170: "V_CMP_EQ_U16", 171: "V_CMP_LE_U16",
    172: "V_CMP_GT_U16", 173: "V_CMP_NE_U16", 174: "V_CMP_GE_U16", 176: "V_CMPX_F_I64",
    177: "V_CMPX_LT_I64", 178: "V_CMPX_EQ_I64", 179: "V_CMPX_LE_I64", 180: "V_CMPX_GT_I64",
    181: "V_CMPX_NE_I64", 182: "V_CMPX_GE_I64", 183: "V_CMPX_T_I64", 184: "V_CMPX_CLASS_F64",
    185: "V_CMPX_LT_U16", 186: "V_CMPX_EQ_U16", 187: "V_CMPX_LE_U16", 188: "V_CMPX_GT_U16",
    189: "V_CMPX_NE_U16", 190: "V_CMPX_GE_U16", 192: "V_CMP_F_U32", 193: "V_CMP_LT_U32",
    194: "V_CMP_EQ_U32", 195: "V_CMP_LE_U32", 196: "V_CMP_GT_U32", 197: "V_CMP_NE_U32",
    198: "V_CMP_GE_U32", 199: "V_CMP_T_U32", 200: "V_CMP_F_F16", 201: "V_CMP_LT_F16",
    202: "V_CMP_EQ_F16", 203: "V_CMP_LE_F16", 204: "V_CMP_GT_F16", 205: "V_CMP_LG_F16",
    206: "V_CMP_GE_F16", 207: "V_CMP_O_F16", 208: "V_CMPX_F_U32", 209: "V_CMPX_LT_U32",
    210: "V_CMPX_EQ_U32", 211: "V_CMPX_LE_U32", 212: "V_CMPX_GT_U32", 213: "V_CMPX_NE_U32",
    214: "V_CMPX_GE_U32", 215: "V_CMPX_T_U32", 216: "V_CMPX_F_F16", 217: "V_CMPX_LT_F16",
    218: "V_CMPX_EQ_F16", 219: "V_CMPX_LE_F16", 220: "V_CMPX_GT_F16", 221: "V_CMPX_LG_F16",
    222: "V_CMPX_GE_F16", 223: "V_CMPX_O_F16", 224: "V_CMP_F_U64", 225: "V_CMP_LT_U64",
    226: "V_CMP_EQ_U64", 227: "V_CMP_LE_U64", 228: "V_CMP_GT_U64", 229: "V_CMP_NE_U64",
    230: "V_CMP_GE_U64", 231: "V_CMP_T_U64", 232: "V_CMP_U_F16", 233: "V_CMP_NGE_F16",
    234: "V_CMP_NLG_F16", 235: "V_CMP_NGT_F16", 236: "V_CMP_NLE_F16", 237: "V_CMP_NEQ_F16",
    238: "V_CMP_NLT_F16", 239: "V_CMP_TRU_F16", 240: "V_CMPX_F_U64", 241: "V_CMPX_LT_U64",
    242: "V_CMPX_EQ_U64", 243: "V_CMPX_LE_U64", 244: "V_CMPX_GT_U64", 245: "V_CMPX_NE_U64",
    246: "V_CMPX_GE_U64", 247: "V_CMPX_T_U64", 248: "V_CMPX_U_F16", 249: "V_CMPX_NGE_F16",
    250: "V_CMPX_NLG_F16", 251: "V_CMPX_NGT_F16", 252: "V_CMPX_NLE_F16", 253: "V_CMPX_NEQ_F16",
    254: "V_CMPX_NLT_F16", 255: "V_CMPX_TRU_F16",
}


# VOP3_NAMES (vector, three-source encoding): 116 opcodes, parsed from the reference decoder.
VOP3_NAMES = {
    320: "V_MAD_LEGACY_F32", 321: "V_MAD_F32", 322: "V_MAD_I32_I24", 323: "V_MAD_U32_U24",
    324: "V_CUBEID_F32", 325: "V_CUBESC_F32", 326: "V_CUBETC_F32", 327: "V_CUBEMA_F32",
    328: "V_BFE_U32", 329: "V_BFE_I32", 330: "V_BFI_B32", 331: "V_FMA_F32",
    332: "V_FMA_F64", 333: "V_LERP_U8", 334: "V_ALIGNBIT_B32", 335: "V_ALIGNBYTE_B32",
    336: "V_MULLIT_F32", 337: "V_MIN3_F32", 338: "V_MIN3_I32", 339: "V_MIN3_U32",
    340: "V_MAX3_F32", 341: "V_MAX3_I32", 342: "V_MAX3_U32", 343: "V_MED3_F32",
    344: "V_MED3_I32", 345: "V_MED3_U32", 346: "V_SAD_U8", 347: "V_SAD_HI_U8",
    348: "V_SAD_U16", 349: "V_SAD_U32", 350: "V_CVT_PK_U8_F32", 351: "V_DIV_FIXUP_F32",
    352: "V_DIV_FIXUP_F64", 356: "V_ADD_F64", 357: "V_MUL_F64", 358: "V_MIN_F64",
    359: "V_MAX_F64", 360: "V_LDEXP_F64", 361: "V_MUL_LO_U32", 362: "V_MUL_HI_U32",
    363: "V_MUL_LO_I32", 364: "V_MUL_HI_I32", 365: "V_DIV_SCALE_F32", 366: "V_DIV_SCALE_F64",
    367: "V_DIV_FMAS_F32", 368: "V_DIV_FMAS_F64", 369: "V_MSAD_U8", 370: "V_QSAD_PK_U16_U8",
    371: "V_MQSAD_PK_U16_U8", 372: "V_TRIG_PREOP_F64", 373: "V_MQSAD_U32_U8", 374: "V_MAD_U64_U32",
    375: "V_MAD_I64_I32", 376: "V_XOR3_B32", 767: "V_LSHLREV_B64", 768: "V_LSHRREV_B64",
    769: "V_ASHRREV_I64", 771: "V_ADD_NC_U16", 772: "V_SUB_NC_U16", 773: "V_MUL_LO_U16",
    775: "V_LSHRREV_B16", 776: "V_ASHRREV_I16", 777: "V_MAX_U16", 778: "V_MAX_I16",
    779: "V_MIN_U16", 780: "V_MIN_I16", 781: "V_ADD_NC_I16", 782: "V_SUB_NC_I16",
    783: "V_ADD_CO_U32", 784: "V_SUB_CO_U32", 785: "V_PACK_B32_F16", 786: "V_CVT_PKNORM_I16_F16",
    787: "V_CVT_PKNORM_U16_F16", 788: "V_LSHLREV_B16", 793: "V_SUBREV_CO_U32", 832: "V_MAD_U16",
    834: "V_INTERP_P1LL_F16", 835: "V_INTERP_P1LV_F16", 836: "V_PERM_B32", 837: "V_XAD_U32",
    838: "V_LSHL_ADD_U32", 839: "V_ADD_LSHL_U32", 843: "V_FMA_F16", 849: "V_MIN3_F16",
    850: "V_MIN3_I16", 851: "V_MIN3_U16", 852: "V_MAX3_F16", 853: "V_MAX3_I16",
    854: "V_MAX3_U16", 855: "V_MED3_F16", 856: "V_MED3_I16", 857: "V_MED3_U16",
    858: "V_INTERP_P2_F16", 862: "V_MAD_I16", 863: "V_DIV_FIXUP_F16", 864: "V_READLANE_B32",
    865: "V_WRITELANE_B32", 866: "V_LDEXP_F32", 867: "V_BFM_B32", 868: "V_BCNT_U32_B32",
    869: "V_MBCNT_LO_U32_B32", 870: "V_MBCNT_HI_U32_B32", 872: "V_CVT_PKNORM_I16_F32", 873: "V_CVT_PKNORM_U16_F32",
    874: "V_CVT_PK_U16_U32", 875: "V_CVT_PK_I16_I32", 877: "V_ADD3_U32", 879: "V_LSHL_OR_B32",
    881: "V_AND_OR_B32", 882: "V_OR3_B32", 883: "V_MAD_U32_U16", 885: "V_MAD_I32_I16",
    886: "V_SUB_NC_I32", 887: "V_PERMLANE16_B32", 888: "V_PERMLANEX16_B32", 895: "V_ADD_NC_I32",
}


# VOP3P_NAMES (vector, packed): 28 opcodes, parsed from the reference decoder.
VOP3P_NAMES = {
    0: "V_PK_MAD_I16", 1: "V_PK_MUL_LO_U16", 2: "V_PK_ADD_I16", 3: "V_PK_SUB_I16",
    4: "V_PK_LSHLREV_B16", 5: "V_PK_LSHRREV_B16", 6: "V_PK_ASHRREV_I16", 7: "V_PK_MAX_I16",
    8: "V_PK_MIN_I16", 9: "V_PK_MAD_U16", 10: "V_PK_ADD_U16", 11: "V_PK_SUB_U16",
    12: "V_PK_MAX_U16", 13: "V_PK_MIN_U16", 14: "V_PK_FMA_F16", 15: "V_PK_ADD_F16",
    16: "V_PK_MUL_F16", 17: "V_PK_MIN_F16", 18: "V_PK_MAX_F16", 19: "V_DOT2_F32_F16",
    20: "V_DOT2_I32_I16", 21: "V_DOT2_U32_U16", 22: "V_DOT4_I32_I8", 23: "V_DOT4_U32_U8",
    25: "V_DOT8_U32_U4", 32: "V_FMA_MIX_F32", 33: "V_FMA_MIXLO_F16", 34: "V_FMA_MIXHI_F16",
}


# SMEM_NAMES (scalar memory): 84 opcodes, parsed from the reference decoder.
SMEM_NAMES = {
    0: "S_LOAD_DWORD", 1: "S_LOAD_DWORDX2", 2: "S_LOAD_DWORDX4", 3: "S_LOAD_DWORDX8",
    4: "S_LOAD_DWORDX16", 5: "S_SCRATCH_LOAD_DWORD", 6: "S_SCRATCH_LOAD_DWORDX2", 7: "S_SCRATCH_LOAD_DWORDX4",
    8: "S_BUFFER_LOAD_DWORD", 9: "S_BUFFER_LOAD_DWORDX2", 10: "S_BUFFER_LOAD_DWORDX4", 11: "S_BUFFER_LOAD_DWORDX8",
    12: "S_BUFFER_LOAD_DWORDX16", 16: "S_STORE_DWORD", 17: "S_STORE_DWORDX2", 18: "S_STORE_DWORDX4",
    21: "S_SCRATCH_STORE_DWORD", 22: "S_SCRATCH_STORE_DWORDX2", 23: "S_SCRATCH_STORE_DWORDX4", 24: "S_BUFFER_STORE_DWORD",
    25: "S_BUFFER_STORE_DWORDX2", 26: "S_BUFFER_STORE_DWORDX4", 31: "S_GL1_INV", 32: "S_DCACHE_INV",
    33: "S_DCACHE_WB", 36: "S_MEMTIME", 37: "S_MEMREALTIME", 38: "S_ATC_PROBE",
    39: "S_ATC_PROBE_BUFFER", 40: "S_DCACHE_DISCARD", 41: "S_DCACHE_DISCARD_X2", 42: "S_GET_WAVEID_IN_WORKGROUP",
    64: "S_BUFFER_ATOMIC_SWAP", 65: "S_BUFFER_ATOMIC_CMPSWAP", 66: "S_BUFFER_ATOMIC_ADD", 67: "S_BUFFER_ATOMIC_SUB",
    68: "S_BUFFER_ATOMIC_SMIN", 69: "S_BUFFER_ATOMIC_UMIN", 70: "S_BUFFER_ATOMIC_SMAX", 71: "S_BUFFER_ATOMIC_UMAX",
    72: "S_BUFFER_ATOMIC_AND", 73: "S_BUFFER_ATOMIC_OR", 74: "S_BUFFER_ATOMIC_XOR", 75: "S_BUFFER_ATOMIC_INC",
    76: "S_BUFFER_ATOMIC_DEC", 96: "S_BUFFER_ATOMIC_SWAP_X2", 97: "S_BUFFER_ATOMIC_CMPSWAP_X2", 98: "S_BUFFER_ATOMIC_ADD_X2",
    99: "S_BUFFER_ATOMIC_SUB_X2", 100: "S_BUFFER_ATOMIC_SMIN_X2", 101: "S_BUFFER_ATOMIC_UMIN_X2", 102: "S_BUFFER_ATOMIC_SMAX_X2",
    103: "S_BUFFER_ATOMIC_UMAX_X2", 104: "S_BUFFER_ATOMIC_AND_X2", 105: "S_BUFFER_ATOMIC_OR_X2", 106: "S_BUFFER_ATOMIC_XOR_X2",
    107: "S_BUFFER_ATOMIC_INC_X2", 108: "S_BUFFER_ATOMIC_DEC_X2", 128: "S_ATOMIC_SWAP", 129: "S_ATOMIC_CMPSWAP",
    130: "S_ATOMIC_ADD", 131: "S_ATOMIC_SUB", 132: "S_ATOMIC_SMIN", 133: "S_ATOMIC_UMIN",
    134: "S_ATOMIC_SMAX", 135: "S_ATOMIC_UMAX", 136: "S_ATOMIC_AND", 137: "S_ATOMIC_OR",
    138: "S_ATOMIC_XOR", 139: "S_ATOMIC_INC", 140: "S_ATOMIC_DEC", 160: "S_ATOMIC_SWAP_X2",
    161: "S_ATOMIC_CMPSWAP_X2", 162: "S_ATOMIC_ADD_X2", 163: "S_ATOMIC_SUB_X2", 164: "S_ATOMIC_SMIN_X2",
    165: "S_ATOMIC_UMIN_X2", 166: "S_ATOMIC_SMAX_X2", 167: "S_ATOMIC_UMAX_X2", 168: "S_ATOMIC_AND_X2",
    169: "S_ATOMIC_OR_X2", 170: "S_ATOMIC_XOR_X2", 171: "S_ATOMIC_INC_X2", 172: "S_ATOMIC_DEC_X2",
}
