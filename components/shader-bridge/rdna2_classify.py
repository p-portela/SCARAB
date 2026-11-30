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


SOPP_NAMES = {
    0: "S_NOP", 1: "S_ENDPGM", 2: "S_BRANCH", 3: "S_WAKEUP",
    4: "S_CBRANCH_SCC0", 5: "S_CBRANCH_SCC1", 6: "S_CBRANCH_VCCZ",
    7: "S_CBRANCH_VCCNZ", 8: "S_CBRANCH_EXECZ", 9: "S_CBRANCH_EXECNZ",
    10: "S_BARRIER", 11: "S_SETKILL", 12: "S_WAITCNT", 13: "S_SETHALT",
    14: "S_SLEEP", 15: "S_SETPRIO", 16: "S_SENDMSG", 17: "S_SENDMSGHALT",
    18: "S_TRAP", 19: "S_ICACHE_INV", 20: "S_INCPERFLEVEL",
    21: "S_DECPERFLEVEL", 22: "S_TTRACEDATA", 23: "S_CBRANCH_CDBGSYS",
    24: "S_CBRANCH_CDBGUSER", 25: "S_CBRANCH_CDBGSYS_OR_USER",
    26: "S_CBRANCH_CDBGSYS_AND_USER", 27: "S_ENDPGM_SAVED",
    30: "S_ENDPGM_ORDERED_PS_DONE", 31: "S_CODE_END", 32: "S_INST_PREFETCH",
    33: "S_CLAUSE", 35: "S_WAITCNT_DEPCTR", 36: "S_ROUND_MODE",
    37: "S_DENORM_MODE", 40: "S_TTRACEDATA_IMM",
}
SOP1_NAMES = {
    0: "S_MOV_B32", 1: "S_MOV_B64", 2: "S_CMOV_B32", 3: "S_CMOV_B64",
    4: "S_NOT_B32", 5: "S_NOT_B64", 6: "S_WQM_B32", 7: "S_WQM_B64",
    8: "S_BREV_B32", 9: "S_BREV_B64", 10: "S_BCNT0_I32_B32",
    11: "S_BCNT0_I32_B64", 12: "S_BCNT1_I32_B32", 13: "S_BCNT1_I32_B64",
    16: "S_FF0_I32_B32", 17: "S_FF0_I32_B64", 18: "S_FF1_I32_B32",
    19: "S_FF1_I32_B64", 20: "S_FLBIT_I32_B32", 21: "S_FLBIT_I32_B64",
    22: "S_FLBIT_I32", 23: "S_FLBIT_I32_I64", 24: "S_SEXT_I32_I8",
    25: "S_SEXT_I32_I16", 28: "S_BITSET0_B32", 29: "S_BITSET0_B64",
    30: "S_BITSET1_B32", 31: "S_BITSET1_B64", 32: "S_GETPC_B64",
    33: "S_SETPC_B64", 34: "S_SWAPPC_B64", 35: "S_RFE_B64",
    36: "S_AND_SAVEEXEC_B32", 37: "S_AND_SAVEEXEC_B64", 38: "S_OR_SAVEEXEC_B32",
    39: "S_OR_SAVEEXEC_B64", 40: "S_XOR_SAVEEXEC_B32", 41: "S_XOR_SAVEEXEC_B64",
    42: "S_NAND_SAVEEXEC_B32", 43: "S_NAND_SAVEEXEC_B64", 44: "S_NOR_SAVEEXEC_B32",
    45: "S_NOR_SAVEEXEC_B64", 46: "S_XNOR_SAVEEXEC_B32", 47: "S_XNOR_SAVEEXEC_B64",
}
VOP1_NAMES = {
    0: "V_NOP", 1: "V_MOV_B32", 2: "V_READFIRSTLANE_B32", 3: "V_CVT_I32_F64",
    4: "V_CVT_F64_I32", 5: "V_CVT_F32_I32", 6: "V_CVT_F32_U32",
    7: "V_CVT_U32_F32", 8: "V_CVT_I32_F32", 11: "V_CVT_F16_F32",
    12: "V_CVT_F32_F16", 13: "V_CVT_RPI_I32_F32", 14: "V_CVT_FLR_I32_F32",
    15: "V_CVT_OFF_F32_I4", 16: "V_CVT_F32_F64", 17: "V_CVT_F64_F32",
    19: "V_CVT_F32_UBYTE0", 20: "V_CVT_F32_UBYTE1", 21: "V_CVT_F32_UBYTE2",
    22: "V_CVT_F32_UBYTE3", 23: "V_CVT_U32_F64", 24: "V_CVT_F64_U32",
    32: "V_FRACT_F32", 33: "V_TRUNC_F32", 34: "V_CEIL_F32", 35: "V_RNDNE_F32",
    36: "V_FLOOR_F32", 37: "V_EXP_F32", 38: "V_LOG_F32", 41: "V_SQRT_F32",
    47: "V_SIN_F32", 48: "V_COS_F32", 49: "V_NOT_B32", 50: "V_BFREV_B32",
    51: "V_FREXP_EXP_I32_F32", 52: "V_FREXP_MANT_F32", 53: "V_CLREXCP",
    54: "V_MOVRELD_B32", 55: "V_MOVRELS_B32", 56: "V_MOVRELSD_B32",
    57: "V_CVT_F16_U16", 58: "V_CVT_F16_I16", 59: "V_CVT_U16_F16",
    60: "V_CVT_I16_F16", 61: "V_RCP_F16", 62: "V_SQRT_F16", 63: "V_RSQ_F16",
    64: "V_LOG_F16", 65: "V_EXP_F16", 66: "V_FREXP_MANT_F16",
    67: "V_FREXP_EXP_I16_F16", 68: "V_FLOOR_F16", 69: "V_CEIL_F16",
    70: "V_TRUNC_F16", 71: "V_RNDNE_F16", 72: "V_FRACT_F16", 73: "V_SIN_F16",
    74: "V_COS_F16", 75: "V_EXP_LEGACY_F32", 76: "V_LOG_LEGACY_F32",
    77: "V_CVT_NORM_I16_F16", 78: "V_CVT_NORM_U16_F16",
    79: "V_SAT_PK_U8_I16", 80: "V_SCREEN_PARTITION_4SE_B32",
    81: "V_CVT_F32_FP8", 82: "V_CVT_F32_BF8", 83: "V_CVT_PK_F32_FP8",
    84: "V_CVT_PK_F32_BF8", 85: "V_CVT_PK_F16_FP8", 86: "V_CVT_PK_F16_BF8",
    87: "V_CVT_F32_BF16",
}
VOP2_NAMES = {
    0: "V_CNDMASK_B32", 1: "V_ADD_F32", 2: "V_SUB_F32", 3: "V_SUBREV_F32",
    4: "V_MUL_LEGACY_F32", 5: "V_MUL_F32", 6: "V_MUL_I32_I24", 7: "V_MUL_HI_I32_I24",
    8: "V_MUL_U32_U24", 9: "V_MUL_HI_U32_U24", 10: "V_MIN_F32", 11: "V_MAX_F32",
    12: "V_MIN_I32", 13: "V_MAX_I32", 14: "V_MIN_U32", 15: "V_MAX_U32",
    16: "V_LSHLREV_B32", 17: "V_LSHRREV_B32", 18: "V_ASHRREV_I32",
    19: "V_AND_B32", 20: "V_OR_B32", 21: "V_XOR_B32", 22: "V_MAC_F32",
    23: "V_MADMK_F32", 24: "V_ADD_I32", 25: "V_SUB_I32", 26: "V_SUBREV_I32",
    27: "V_ADDC_U32", 28: "V_SUBB_U32", 29: "V_SUBBREV_U32",
    30: "V_ADD_F16", 31: "V_SUB_F16", 32: "V_SUBREV_F16", 33: "V_MUL_F16",
    34: "V_MAC_F16", 35: "V_MADMK_F16", 36: "V_ADD_U16", 37: "V_SUB_U16",
    38: "V_SUBREV_U16", 39: "V_MUL_LO_U16", 40: "V_LSHLREV_B16",
    41: "V_LSHRREV_B16", 42: "V_ASHRREV_I16", 43: "V_MAX_F16", 44: "V_MIN_F16",
    45: "V_MAX_U16", 46: "V_MAX_I16", 47: "V_MIN_U16", 48: "V_MIN_I16",
    49: "V_LDEXP_F16", 50: "V_ADD_U32", 51: "V_SUB_U32", 52: "V_SUBREV_U32",
    53: "V_DOT2C_F32_F16", 54: "V_DOT2C_I32_I16", 55: "V_DOT4C_I32_I8",
    59: "V_DOT8C_I32_I4", 60: "V_FMAC_F32", 61: "V_XNOR_B32",
}

SOPK_NAMES = {
    0x0: "S_MOVK_I32",
    0x1: "S_VERSION",
    0x2: "S_CMOVK_I32",
    0x3: "S_CMPK_EQ_I32",
    0x4: "S_CMPK_LG_I32",
    0x5: "S_CMPK_GT_I32",
    0x6: "S_CMPK_GE_I32",
    0x7: "S_CMPK_LT_I32",
    0x8: "S_CMPK_LE_I32",
    0x9: "S_CMPK_EQ_U32",
    0xa: "S_CMPK_LG_U32",
    0xb: "S_CMPK_GT_U32",
    0xc: "S_CMPK_GE_U32",
    0xd: "S_CMPK_LT_U32",
    0xe: "S_CMPK_LE_U32",
    0xf: "S_ADDK_I32",
    0x10: "S_MULK_I32",
    0x12: "S_GETREG_B32",
    0x13: "S_SETREG_B32",
    0x15: "S_SETREG_IMM32_B32",
    0x16: "S_CALL_B64",
    0x17: "S_WAITCNT_VSCNT",
    0x18: "S_WAITCNT_VMCNT",
    0x19: "S_WAITCNT_EXPCNT",
    0x1a: "S_WAITCNT_LGKMCNT",
    0x1b: "S_SUBVECTOR_LOOP_BEGIN",
    0x1c: "S_SUBVECTOR_LOOP_END",
}

SOP2_NAMES = {
    0x0: "S_ADD_U32",
    0x1: "S_SUB_U32",
    0x2: "S_ADD_I32",
    0x3: "S_SUB_I32",
    0x4: "S_ADDC_U32",
    0x5: "S_SUBB_U32",
    0x6: "S_MIN_I32",
    0x7: "S_MIN_U32",
    0x8: "S_MAX_I32",
    0x9: "S_MAX_U32",
    0xa: "S_CSELECT_B32",
    0xb: "S_CSELECT_B64",
    0xe: "S_AND_B32",
    0xf: "S_AND_B64",
    0x10: "S_OR_B32",
    0x11: "S_OR_B64",
    0x12: "S_XOR_B32",
    0x13: "S_XOR_B64",
    0x14: "S_ANDN2_B32",
    0x15: "S_ANDN2_B64",
    0x16: "S_ORN2_B32",
    0x17: "S_ORN2_B64",
    0x18: "S_NAND_B32",
    0x19: "S_NAND_B64",
    0x1a: "S_NOR_B32",
    0x1b: "S_NOR_B64",
    0x1c: "S_XNOR_B32",
    0x1d: "S_XNOR_B64",
    0x1e: "S_LSHL_B32",
    0x1f: "S_LSHL_B64",
    0x20: "S_LSHR_B32",
    0x21: "S_LSHR_B64",
    0x22: "S_ASHR_I32",
    0x23: "S_ASHR_I64",
    0x24: "S_BFM_B32",
    0x25: "S_BFM_B64",
    0x26: "S_MUL_I32",
    0x27: "S_BFE_U32",
    0x28: "S_BFE_I32",
    0x29: "S_BFE_U64",
    0x2a: "S_BFE_I64",
    0x2c: "S_ABSDIFF_I32",
    0x2e: "S_LSHL1_ADD_U32",
    0x2f: "S_LSHL2_ADD_U32",
    0x30: "S_LSHL3_ADD_U32",
    0x31: "S_LSHL4_ADD_U32",
    0x32: "S_PACK_LL_B32_B16",
    0x33: "S_PACK_LH_B32_B16",
    0x34: "S_PACK_HH_B32_B16",
    0x35: "S_MUL_HI_U32",
    0x36: "S_MUL_HI_I32",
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
