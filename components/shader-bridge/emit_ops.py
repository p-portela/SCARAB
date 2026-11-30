# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
"""The modelled instruction set, as data.

One table, two emitters. The Python emitter executes it directly; the C++ emitter
executes a copy generated into generated/emit_ops.inc by tools/gen_emit_table.py.
That is deliberate: two hand-written if-chains agreed with each other about
`v_min_u16` for weeks while both were wrong, because agreement between copies of
one mistake proves nothing. Here there is one row per instruction and the opcode
comes from the reference tables by name.

Templates are over the instruction's sources in encoding order, as uint
expressions (a register here holds a bit pattern, so a float operation wraps
asfloat()/asuint() explicitly):

    {0} {1} {2}   sources
    {imm}         SOPK's sign-extended 16-bit immediate

Anything absent from EXPRS is refused by name, never approximated.
"""
import rdna2_classify as rc

# family -> (name of the C++ enum value, the reference name table)
FAMILIES = {
    "SOP1": ("kFamSop1", "SOP1_NAMES"),
    "SOP2": ("kFamSop2", "SOP2_NAMES"),
    "SOPK": ("kFamSopk", "SOPK_NAMES"),
    "VOP1": ("kFamVop1", "VOP1_NAMES"),
    "VOP2": ("kFamVop2", "VOP2_NAMES"),
    "VOP3": ("kFamVop3", "VOP3_NAMES"),
}

EXPRS = {
    # ---- vector: one source ------------------------------------------------
    "V_MOV_B32": "{0}",
    "V_NOT_B32": "~({0})",
    "V_BFREV_B32": "reversebits({0})",
    "V_CVT_U32_F32": "(uint)asfloat({0})",
    "V_CVT_F32_U32": "asuint((float){0})",
    "V_CVT_F32_I32": "asuint((float)(int){0})",
    "V_CVT_I32_F32": "(uint)(int)asfloat({0})",
    "V_TRUNC_F32": "asuint(trunc(asfloat({0})))",
    "V_CEIL_F32": "asuint(ceil(asfloat({0})))",
    "V_FLOOR_F32": "asuint(floor(asfloat({0})))",
    "V_RNDNE_F32": "asuint(round(asfloat({0})))",
    "V_FRACT_F32": "asuint(frac(asfloat({0})))",
    "V_RCP_F32": "asuint(rcp(asfloat({0})))",
    "V_SQRT_F32": "asuint(sqrt(asfloat({0})))",
    "V_RSQ_F32": "asuint(rsqrt(asfloat({0})))",
    "V_EXP_F32": "asuint(exp2(asfloat({0})))",
    "V_LOG_F32": "asuint(log2(asfloat({0})))",
    "V_SIN_F32": "asuint(sin(asfloat({0})))",
    "V_COS_F32": "asuint(cos(asfloat({0})))",
    # ---- vector: two sources -----------------------------------------------
    "V_ADD_F32": "asuint(asfloat({0}) + asfloat({1}))",
    "V_SUB_F32": "asuint(asfloat({0}) - asfloat({1}))",
    "V_SUBREV_F32": "asuint(asfloat({1}) - asfloat({0}))",
    "V_MUL_F32": "asuint(asfloat({0}) * asfloat({1}))",
    "V_MUL_LEGACY_F32": "asuint(asfloat({0}) * asfloat({1}))",
    "V_MIN_F32": "asuint(min(asfloat({0}), asfloat({1})))",
    "V_MAX_F32": "asuint(max(asfloat({0}), asfloat({1})))",
    "V_ADD_NC_U32": "({0} + {1})",
    "V_SUB_NC_U32": "({0} - {1})",
    "V_SUBREV_NC_U32": "({1} - {0})",
    "V_AND_B32": "({0} & {1})",
    "V_OR_B32": "({0} | {1})",
    "V_XOR_B32": "({0} ^ {1})",
    "V_XNOR_B32": "~({0} ^ {1})",
    "V_LSHLREV_B32": "({1} << ({0} & 31u))",
    "V_LSHRREV_B32": "({1} >> ({0} & 31u))",
    "V_ASHRREV_I32": "asuint((int){1} >> ((int){0} & 31))",
    "V_MUL_U32_U24": "(({0} & 0xFFFFFFu) * ({1} & 0xFFFFFFu))",
    # ---- vector: three sources (the third is unused by two-source forms) ----
    "V_ADD_NC_I32": "asuint((int){0} + (int){1})",
    "V_SUB_NC_I32": "asuint((int){0} - (int){1})",
    "V_ADD3_U32": "({0} + {1} + {2})",
    "V_ADD_LSHL_U32": "({0} + ({1} << ({2} & 31u)))",
    "V_ADD_NC_U16": "(({0} & 0xFFFFu) + ({1} & 0xFFFFu))",
    "V_SUB_NC_U16": "(({0} & 0xFFFFu) - ({1} & 0xFFFFu))",
    "V_MUL_LO_U16": "(({0} & 0xFFFFu) * ({1} & 0xFFFFu))",
    "V_MUL_LO_U32": "({0} * {1})",
    "V_MIN_U32": "min({0}, {1})",
    "V_MAX_U32": "max({0}, {1})",
    "V_MIN_I32": "asuint(min((int){0}, (int){1}))",
    "V_MAX_I32": "asuint(max((int){0}, (int){1}))",
    "V_MIN_U16": "min(({0} & 0xFFFFu), ({1} & 0xFFFFu))",
    "V_MAX_U16": "max(({0} & 0xFFFFu), ({1} & 0xFFFFu))",
    "V_LSHL_ADD_U32": "(({0} << ({1} & 31u)) + {2})",
    # ---- scalar: one source -------------------------------------------------
    "S_MOV_B32": "{0}",
    "S_NOT_B32": "~({0})",
    "S_BREV_B32": "reversebits({0})",
    "S_BCNT0_I32_B32": "(32u - countbits({0}))",
    "S_BCNT1_I32_B32": "countbits({0})",
    "S_FF1_I32_B32": "firstbitlow({0})",
    "S_FF0_I32_B32": "firstbithigh(~({0}))",
    "S_ABS_I32": "asuint(abs((int){0}))",
    # sign extension without intrinsics: the ISA repeats the sign bit upward
    "S_SEXT_I32_I8": "(({0} & 0x80u) ? ({0} | 0xFFFFFF00u) : ({0} & 0xFFu))",
    "S_SEXT_I32_I16": "(({0} & 0x8000u) ? ({0} | 0xFFFF0000u) : ({0} & 0xFFFFu))",
    # ---- scalar: two sources ------------------------------------------------
    "S_ADD_U32": "({0} + {1})",
    "S_SUB_U32": "({0} - {1})",
    "S_AND_B32": "({0} & {1})",
    "S_OR_B32": "({0} | {1})",
    "S_XOR_B32": "({0} ^ {1})",
    "S_NAND_B32": "~({0} & {1})",
    "S_NOR_B32": "~({0} | {1})",
    "S_XNOR_B32": "~({0} ^ {1})",
    "S_ANDN2_B32": "({0} & ~({1}))",
    "S_ORN2_B32": "({0} | ~({1}))",
    "S_LSHL_B32": "({0} << ({1} & 31u))",
    "S_LSHR_B32": "({0} >> ({1} & 31u))",
    "S_ASHR_I32": "asuint((int){0} >> ((int){1} & 31))",
    "S_MIN_U32": "min({0}, {1})",
    "S_MAX_U32": "max({0}, {1})",
    "S_MIN_I32": "asuint(min((int){0}, (int){1}))",
    "S_MAX_I32": "asuint(max((int){0}, (int){1}))",
    "S_MUL_I32": "({0} * {1})",
    "S_ABSDIFF_I32": "asuint(abs((int){0} - (int){1}))",
    # ---- scalar with an immediate ------------------------------------------
    "S_MOVK_I32": "{imm}",
    "S_ADDK_I32": "({0} + {imm})",
    "S_MULK_I32": "({0} * {imm})",
}


# 64-bit scalar ops are modelled as their two 32-bit halves: bitwise work is
# per-bit, so (lo, hi) pairs carry it exactly. This is also how EXEC and VCC stop
# being a wall -- they are just the pairs at 126/127 and 106/107.
PAIR_BITWISE = {
    "S_MOV_B64": "{0}",
    "S_NOT_B64": "~({0})",
    "S_AND_B64": "({0} & {1})",
    "S_OR_B64": "({0} | {1})",
    "S_XOR_B64": "({0} ^ {1})",
    "S_NAND_B64": "~({0} & {1})",
    "S_NOR_B64": "~({0} | {1})",
    "S_XNOR_B64": "~({0} ^ {1})",
    "S_ANDN2_B64": "({0} & ~({1}))",
    "S_ORN2_B64": "({0} | ~({1}))",
}

# The saveexec forms read the old EXEC into sdst and then update EXEC itself.
SAVEEXEC = {"S_AND_SAVEEXEC_B64": "&", "S_OR_SAVEEXEC_B64": "|",
            "S_XOR_SAVEEXEC_B64": "^"}

EXEC_LO, EXEC_HI = 126, 127


def arity_of(template):
    """How many sources a template reads."""
    n = 1 if "{0}" in template else 0
    if "{1}" in template:
        n = 2
    if "{2}" in template:
        n = 3
    return n


def rows():
    """[(family, opcode, arity, template, name)] with opcodes from the tables."""
    out = []
    for fam, (_enum, table_name) in FAMILIES.items():
        by_name = {name: op for op, name in getattr(rc, table_name).items()}
        for name, template in EXPRS.items():
            if name in by_name:
                out.append((fam, by_name[name], arity_of(template), template, name))
    return out


def table():
    """{(family, opcode): (arity, template, name)}"""
    return {(fam, op): (arity, template, name)
            for fam, op, arity, template, name in rows()}


def apply(template, args, imm=None):
    """The template with its sources (and immediate) substituted."""
    out = template
    for k, arg in enumerate(args):
        out = out.replace("{%d}" % k, arg)
    if imm is not None:
        out = out.replace("{imm}", imm)
    return out
