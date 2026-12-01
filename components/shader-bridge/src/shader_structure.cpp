// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_structure.cpp -- see include/shader_structure.h
// ============================================================================
// A forward fixpoint over the IR's control-flow graph. The transfer function is a
// single rule -- an EXEC write puts the rest of the block into MASKED -- and the
// meet is "agree, or UNKNOWN", which is what makes it conservative. The IR already
// carries the two facts it needs (writes_exec per instruction, the block
// successors), so nothing here re-derives anything.

#include "shader_structure.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

// The lattice, with UNDEF standing for "no path has reached this block yet".
constexpr std::uint8_t kUndef = 3;

// The operand code for the inline all-ones constant (shader_isa inline_bits: codes
// 193..208 are the negative integers, -1 first).
constexpr std::uint32_t kInlineAllOnes = 0xFFFFFFFFu;

std::uint8_t meet(std::uint8_t a, std::uint8_t b) {
    if (a == kUndef) return b;
    if (b == kUndef) return a;
    return a == b ? a : (std::uint8_t)SCARAB_GUARD_UNKNOWN;
}

// What an EXEC write leaves behind. Only the direct form -- `s_mov_b64 exec, -1`
// (SOP1 opcode 4, whose single source is the inline all-ones constant) -- puts every
// lane back on. Every other EXEC write is a mask, because whether a saved register
// holds all-ones is a dataflow question this pass does not answer yet, and calling a
// masked region unmasked is the one mistake that would run code on lanes the console
// masks off. So the rule is narrow on purpose: `s_not_b64 exec, -1` and
// `s_mov_b64 exec, s0` both stay MASKED, the first because it clears every lane.
std::uint8_t exec_write_state(const ScarabIrInst& in) {
    if (in.family_id == SCARAB_IR_FAMILY_SOP1 && in.opcode == 4u && in.src_count == 1 &&
        in.src[0].kind == SCARAB_IR_OP_INLINE && in.src[0].index == kInlineAllOnes)
        return SCARAB_GUARD_FULL;
    return SCARAB_GUARD_MASKED;
}

void write_why(char* why, std::size_t cap, const char* fmt, ...) {
    if (!why || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

}  // namespace

extern "C" const char* scarab_shader_guard_refusal_text(int code) {
    switch (code) {
    case SCARAB_GUARD_OK: return "ok";
    case SCARAB_GUARD_BAD_ARGS: return "refused: no IR, or an IR with no instructions";
    case SCARAB_GUARD_NO_ROOM:
        return "refused: the guard array is smaller than the program";
    case SCARAB_GUARD_UNRESOLVED:
        return "refused: a lane-masked instruction's guard cannot be decided "
               "(one path into it is masked and another is not)";
    default: return "refused: unknown guard-analysis failure";
    }
}

extern "C" const char* scarab_shader_guard_name(int guard) {
    switch (guard) {
    case SCARAB_GUARD_FULL: return "FULL";
    case SCARAB_GUARD_MASKED: return "MASKED";
    case SCARAB_GUARD_UNKNOWN: return "UNKNOWN";
    default: return "?";
    }
}

extern "C" int scarab_shader_guard_analysis(const ScarabIr* ir, ScarabGuardInfo* out,
                                            std::size_t out_capacity, std::size_t* out_count,
                                            ScarabGuardStats* out_stats, int strict, char* why,
                                            std::size_t why_capacity) {
    if (out_count) *out_count = 0;
    if (out_stats) std::memset(out_stats, 0, sizeof(*out_stats));
    if (why && why_capacity) why[0] = '\0';

    if (!ir || !ir->insts || !ir->blocks || ir->inst_count == 0 || ir->block_count == 0) {
        write_why(why, why_capacity, "no IR, or an IR with no instructions");
        return SCARAB_GUARD_BAD_ARGS;
    }
    if (out_count) *out_count = ir->inst_count;
    if (!out || out_capacity < ir->inst_count) {
        write_why(why, why_capacity, "%zu instructions, capacity %zu", ir->inst_count,
                  out_capacity);
        return SCARAB_GUARD_NO_ROOM;
    }

    // ---- forward fixpoint over blocks ----
    std::vector<std::uint8_t> in(ir->block_count, kUndef);
    std::vector<std::uint8_t> work;
    in[0] = SCARAB_GUARD_FULL;   // lanes inactive at entry are lanes nothing depends on
    work.push_back(0);
    while (!work.empty()) {
        const std::uint32_t b = work.back();
        work.pop_back();
        const ScarabIrBlock& blk = ir->blocks[b];
        std::uint8_t state = in[b];
        for (std::uint32_t k = blk.first; k < blk.first + blk.count; ++k)
            if (ir->insts[k].writes_exec) state = exec_write_state(ir->insts[k]);
        for (std::uint32_t s = 0; s < blk.succ_count && s < 2; ++s) {
            const std::uint32_t succ = blk.succ[s];
            if (succ >= ir->block_count) continue;
            const std::uint8_t merged = meet(in[succ], state);
            if (merged != in[succ]) {
                in[succ] = merged;
                work.push_back(succ);
            }
        }
    }

    // ---- classify ----
    for (std::uint32_t b = 0; b < ir->block_count; ++b) {
        std::uint8_t state = (in[b] == kUndef) ? (std::uint8_t)SCARAB_GUARD_UNKNOWN : in[b];
        const ScarabIrBlock& blk = ir->blocks[b];
        for (std::uint32_t k = blk.first; k < blk.first + blk.count; ++k) {
            ScarabGuardInfo& g = out[k];
            g.guard = state;
            g.lane_masked = ir->insts[k].reads_exec ? 1 : 0;
            g.block = (std::uint16_t)b;
            if (ir->insts[k].writes_exec) state = exec_write_state(ir->insts[k]);
        }
    }

    ScarabGuardStats st{};
    st.instructions = (std::uint32_t)ir->inst_count;
    for (std::size_t k = 0; k < ir->inst_count; ++k) {
        switch (out[k].guard) {
        case SCARAB_GUARD_FULL: ++st.full; break;
        case SCARAB_GUARD_MASKED: ++st.masked; break;
        default: ++st.unknown; break;
        }
        if (out[k].lane_masked) {
            ++st.lane_masked;
            if (out[k].guard != SCARAB_GUARD_FULL) ++st.lane_masked_needing_a_guard;
        }
    }
    if (out_stats) *out_stats = st;

    if (strict) {
        for (std::size_t k = 0; k < ir->inst_count; ++k) {
            if (out[k].lane_masked && out[k].guard == SCARAB_GUARD_UNKNOWN) {
                write_why(why, why_capacity,
                          "the lane-masked %s at dword %u can be reached both with and "
                          "without a live mask, so it cannot be emitted unguarded",
                          scarab_shader_ir_family_name(ir->insts[k].family_id),
                          ir->insts[k].offset);
                return SCARAB_GUARD_UNRESOLVED;
            }
        }
    }
    return SCARAB_GUARD_OK;
}
