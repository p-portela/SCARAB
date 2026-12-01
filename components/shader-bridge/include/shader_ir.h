// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_ir.h -- the instruction stream as an IR, with a control-flow graph
// ===========================================================================
// Phase C of docs/plans/2026-12-01-shader-translation-layer.md. The emitter
// currently reads machine code and writes HLSL in one pass, which is why it can
// only model a handful of opcodes: it is being asked to translate masked,
// control-flow-bearing code straight to text. This is the representation that
// stands between the two -- one instruction per machine instruction, operands
// decoded, implicit registers made explicit, and the branches as a graph.
//
// Three things this does NOT do yet, each a named work item rather than a
// silent omission:
//
//   * **No SSA and no EXEC removal.** A VGPR write keeps its old value on lanes
//     disabled in EXEC; modelling that as "a write reads the register" needs the
//     per-lane form (VIctory structure.rs). The `reads_exec`/`writes_exec` flags
//     here are what that pass consumes. Until it lands, the IR is the machine
//     program, not a lane program.
//   * **No operands for the memory, geometry or compare families** (DS, FLAT,
//     MUBUF, MTBUF, MIMG, SMEM, EXP, VINTRP, VOPC): their length and flow are
//     decoded, their operands are not (`operands_decoded` is 0). Their field
//     layouts are not measured, and guessing one would put an invented register
//     into the IR. VOPC is here for that reason: it has no gated precedent in the
//     emitter, which handles VOP1/VOP2/VOP3 only.
//   * **Scalar carry is not modelled.** `writes_scc` covers the compares; the
//     carry a scalar add/sub produces is not recorded.
//
// The boundary model is NOT re-derived here: it comes from shader_isa.{h,cpp},
// the same one the emitter uses. Two length models over one byte stream is the
// failure this whole component is gated against.

#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SCARAB_IR_OK = 0,
    SCARAB_IR_BAD_ARGS = 1,             // null buffer, or no capacity
    SCARAB_IR_NO_SPACE = 2,             // the instruction or block array is too small
    SCARAB_IR_UNKNOWN_FAMILY = 3,       // a dword starts no known family
    SCARAB_IR_NO_TERMINATOR = 4,        // the program has no s_endpgm
    SCARAB_IR_TRUNCATED = 5,            // an instruction runs past the span
    SCARAB_IR_BAD_TARGET = 6,           // a branch target is not an instruction start
    SCARAB_IR_TARGET_RANGE = 7,         // a branch target is outside the span
    SCARAB_IR_NO_BLOCK_SPACE = 8,       // more basic blocks than the array holds
};

// The operand's class, from the encoded code space.
enum {
    SCARAB_IR_OP_NONE = 0,     // the code selects nothing (or a sub-encoding we do not model)
    SCARAB_IR_OP_SGPR = 1,     // a general scalar register, index = s number
    SCARAB_IR_OP_VGPR = 2,     // a vector register, index = v number
    SCARAB_IR_OP_SPECIAL = 3,  // vcc/m0/null/exec/ttmp; index = the encoded code
    SCARAB_IR_OP_INLINE = 4,   // an inline constant; index = its 32-bit value
    SCARAB_IR_OP_LITERAL = 5,  // the literal dword after the instruction
};

typedef struct ScarabIrOperand {
    uint8_t kind;     // SCARAB_IR_OP_*
    uint8_t neg;      // the encoded source-negate bit for this operand
    uint8_t abs;      // the encoded source-absolute bit for this operand
    uint32_t index;   // register number, or the constant's value
} ScarabIrOperand;

// What the instruction does to control flow.
enum {
    SCARAB_IR_FLOW_NEXT = 0,      // falls through
    SCARAB_IR_FLOW_BRANCH = 1,    // s_branch: the target is the only successor
    SCARAB_IR_FLOW_CBRANCH = 2,   // s_cbranch_* / s_call_b64: target and fall-through
    SCARAB_IR_FLOW_STOP = 3,      // s_endpgm and friends: the program ends
    SCARAB_IR_FLOW_INDIRECT = 4,  // s_setpc_b64: an unresolved indirect jump
};

typedef struct ScarabIrInst {
    uint32_t offset;         // dword index of the first word
    uint8_t length;          // in dwords
    uint8_t family_id;       // SCARAB_IR_FAMILY_*, stable across builds
    uint8_t flow;            // SCARAB_IR_FLOW_*
    uint8_t operands_decoded;
    uint32_t opcode;         // the opcode field (opcode_of)
    uint32_t target;         // dword index, for BRANCH/CBRANCH
    uint8_t dst_present;
    ScarabIrOperand dst;
    uint8_t src_count;       // 0..3
    ScarabIrOperand src[3];
    uint8_t literal_present;
    uint32_t literal;
    uint8_t reads_exec;      // the instruction is EXEC-masked
    uint8_t writes_exec;
    uint8_t writes_scc;
} ScarabIrInst;

typedef struct ScarabIrBlock {
    uint32_t first;          // first instruction index in the block
    uint32_t count;          // instructions in the block
    uint32_t succ[2];        // successor block indices
    uint8_t succ_count;
    uint8_t ends_flow;       // 1 when the block's last instruction branches or stops
} ScarabIrBlock;

typedef struct ScarabIr {
    ScarabIrInst* insts;
    size_t inst_capacity;
    ScarabIrBlock* blocks;
    size_t block_capacity;
    size_t inst_count;
    size_t block_count;
    uint32_t words_covered;         // dwords the decoded program spans
    uint32_t trailing_pad;          // padding dwords after it
    uint32_t words_after_program;   // non-padding dwords after it (data, or more)
} ScarabIr;

// Family ids written into ScarabIrInst.family_id. The name is available through
// scarab_shader_ir_family_name, so the C ABI carries no string pointers.
enum {
    SCARAB_IR_FAMILY_UNKNOWN = 0, SCARAB_IR_FAMILY_SOP1, SCARAB_IR_FAMILY_SOP2,
    SCARAB_IR_FAMILY_SOPK, SCARAB_IR_FAMILY_SOPC, SCARAB_IR_FAMILY_SOPP,
    SCARAB_IR_FAMILY_SMEM, SCARAB_IR_FAMILY_VOP1, SCARAB_IR_FAMILY_VOP2,
    SCARAB_IR_FAMILY_VOPC, SCARAB_IR_FAMILY_VOP3, SCARAB_IR_FAMILY_VOP3P,
    SCARAB_IR_FAMILY_VINTRP, SCARAB_IR_FAMILY_DS, SCARAB_IR_FAMILY_MUBUF,
    SCARAB_IR_FAMILY_MTBUF, SCARAB_IR_FAMILY_MIMG, SCARAB_IR_FAMILY_EXP,
    SCARAB_IR_FAMILY_FLAT,
};

// Build the IR from a code span (the words shader_bridge's unwrap reports).
// `words` is a dword stream: the ISA is little-endian, and the caller has already
// taken the code span and stripped the record header.
//
// A span is the container's whole code region, which holds more than the entry
// program: after its terminator comes padding, and (measured) other words --
// constant tables, or a further program. This decodes the ENTRY PROGRAM by
// following control flow from dword 0: fall-through, branch targets, conditional
// branches both ways, until every reached path stops. Words the entry never
// reaches are never decoded -- which is what keeps a constant table after the
// program, or dead words between instructions, out of the IR. The tail is
// reported, not decoded: `trailing_pad` counts the padding, `words_after_program`
// everything else.
//
// Following control flow rather than sweeping linearly is what VIctory's decoder
// does, and why (`gfx10/mod.rs`: "compilers place data (constant tables) in the
// code region after the end of the program"). An unresolved indirect jump
// (`s_setpc_b64`) has no known target, so its fall-through is decoded to keep the
// program's extent; the flow is still reported as INDIRECT and given no successor.
int scarab_shader_ir_build(const uint32_t* words, size_t word_count, ScarabIr* out,
                           char* why, size_t why_capacity);

// Human-readable refusal reason. Never NULL.
const char* scarab_shader_ir_refusal_text(int code);

// "VOP3", "SOPP", ... for a SCARAB_IR_FAMILY_*. Never NULL.
const char* scarab_shader_ir_family_name(int family_id);

// The family a dword starts, as a SCARAB_IR_FAMILY_*, or UNKNOWN.
int scarab_shader_ir_family_of(uint32_t word);

#ifdef __cplusplus
}
#endif
