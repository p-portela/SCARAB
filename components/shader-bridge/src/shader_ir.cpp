// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_ir.cpp -- the instruction stream as an IR (see shader_ir.h)
// ===========================================================================
// Phase C, step 1. Boundaries come from shader_isa (one length model, shared with
// the emitter); this file adds operands, implicit registers and the control-flow
// graph. The flow rule is transcribed from VIctory's gfx10 decoder
// (crates/victory-shader/src/gfx10/mod.rs::flow) and the opcode tables in
// rdna2_classify.py, which was in turn parsed from the reference decoder.

#include "shader_ir.h"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "shader_isa.h"

namespace {

void write_why(char* why, std::size_t cap, const char* fmt, ...) {
    if (!why || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

// The dword that pads the tail of a code span (s_code_end).
constexpr std::uint32_t kPad = 0xBF9F0000u;

struct Fam { const char* name; int id; };
constexpr Fam kFams[] = {
    {"SOP1", SCARAB_IR_FAMILY_SOP1}, {"SOP2", SCARAB_IR_FAMILY_SOP2},
    {"SOPK", SCARAB_IR_FAMILY_SOPK}, {"SOPC", SCARAB_IR_FAMILY_SOPC},
    {"SOPP", SCARAB_IR_FAMILY_SOPP}, {"SMEM", SCARAB_IR_FAMILY_SMEM},
    {"VOP1", SCARAB_IR_FAMILY_VOP1}, {"VOP2", SCARAB_IR_FAMILY_VOP2},
    {"VOPC", SCARAB_IR_FAMILY_VOPC}, {"VOP3", SCARAB_IR_FAMILY_VOP3},
    {"VOP3P", SCARAB_IR_FAMILY_VOP3P}, {"VINTRP", SCARAB_IR_FAMILY_VINTRP},
    {"DS", SCARAB_IR_FAMILY_DS}, {"MUBUF", SCARAB_IR_FAMILY_MUBUF},
    {"MTBUF", SCARAB_IR_FAMILY_MTBUF}, {"MIMG", SCARAB_IR_FAMILY_MIMG},
    {"EXP", SCARAB_IR_FAMILY_EXP}, {"FLAT", SCARAB_IR_FAMILY_FLAT},
};

int id_of(const char* name) {
    for (const Fam& f : kFams)
        if (!std::strcmp(f.name, name)) return f.id;
    return SCARAB_IR_FAMILY_UNKNOWN;
}

// ------------------------------ flow ---------------------------------------
// End-the-program SOPP opcodes (rdna2_classify.SOPP_NAMES): s_endpgm,
// s_endpgm_saved, s_endpgm_ordered_ps_done, s_code_end. VIctory's flow() lists
// exactly these four names.
bool sopp_stops(std::uint32_t op) {
    return op == 1u || op == 27u || op == 30u || op == 31u;
}
// s_branch.
bool sopp_branches(std::uint32_t op) { return op == 2u; }
// s_cbranch_scc0/scc1/vccz/vccnz/execz/execnz and the four s_cbranch_cdbg_*.
// VIctory matches by the "s_cbranch_" name prefix; these are the opcodes that
// carry it in the reference name table.
bool sopp_cbranches(std::uint32_t op) {
    return (op >= 4u && op <= 9u) || (op >= 23u && op <= 26u);
}

// VOP3B: the opcodes whose word0[14:8] is a scalar destination, not abs/opsel.
// Ids from components/shader-bridge/gfx10_vop3.py VOP3B_IDS, which takes the set
// from two independent implementations that agree on it.
bool vop3b(std::uint32_t opcode) {
    switch (opcode) {
    case 0x128: case 0x129: case 0x12a:
    case 0x16d: case 0x16e:
    case 0x176: case 0x177:
    case 0x30f: case 0x310: case 0x319:
        return true;
    default: return false;
    }
}

// A vector instruction is masked by EXEC: a lane outside it does not run the
// instruction. This is the ISA's behaviour, not a per-opcode measurement, and it
// is what the EXEC-removal pass (Phase C2) consumes. A branch, a scalar op or a
// scalar memory op is not lane-masked.
bool masked_by_exec(int family) {
    switch (family) {
    case SCARAB_IR_FAMILY_VOP1: case SCARAB_IR_FAMILY_VOP2: case SCARAB_IR_FAMILY_VOPC:
    case SCARAB_IR_FAMILY_VOP3: case SCARAB_IR_FAMILY_VOP3P: case SCARAB_IR_FAMILY_VINTRP:
    case SCARAB_IR_FAMILY_DS: case SCARAB_IR_FAMILY_MUBUF: case SCARAB_IR_FAMILY_MTBUF:
    case SCARAB_IR_FAMILY_MIMG: case SCARAB_IR_FAMILY_EXP: case SCARAB_IR_FAMILY_FLAT:
        return true;
    default:
        return false;
    }
}

// The saveexec/wrexec forms write EXEC by definition (rdna2_classify.SOP1_NAMES:
// S_*_SAVEEXEC_B64/B32, S_*_WREXEC_B64/B32).
bool sop1_writes_exec(std::uint32_t op) {
    return (op >= 36u && op <= 43u) || (op >= 55u && op <= 58u) ||
           (op >= 60u && op <= 71u);
}

// ------------------------------ operands -----------------------------------
// The operand class for an encoded code, mirroring the emitter's operand() and
// rdna2_classify.decode_src: 0..105 general scalars, 106/107 vcc, 108..123 ttmp,
// 124 m0, 125 null, 126/127 exec, 128..208 integers, 240..248 floats, 255 the
// literal, 256+ vgprs. Anything else selects nothing.
ScarabIrOperand classify(std::uint32_t code) {
    ScarabIrOperand op{};
    op.kind = SCARAB_IR_OP_NONE;
    op.index = code;
    if (code == 0xFFu) { op.kind = SCARAB_IR_OP_LITERAL; return op; }
    if (code >= 256u) { op.kind = SCARAB_IR_OP_VGPR; op.index = code - 256u; return op; }
    if (code <= 105u) { op.kind = SCARAB_IR_OP_SGPR; return op; }
    if (code <= 127u) { op.kind = SCARAB_IR_OP_SPECIAL; return op; }
    const int i = inline_int(code);
    if (i >= 0) { op.kind = SCARAB_IR_OP_INLINE; op.index = (std::uint32_t)i; return op; }
    const long long bits = inline_bits(code);
    if (bits >= 0) { op.kind = SCARAB_IR_OP_INLINE; op.index = (std::uint32_t)bits; return op; }
    return op;   // 209..239, 249..255: selects nothing (SDWA/DPP and the rest)
}

}  // namespace

extern "C" const char* scarab_shader_ir_family_name(int family_id) {
    for (const Fam& f : kFams)
        if (f.id == family_id) return f.name;
    return "UNKNOWN";
}

extern "C" int scarab_shader_ir_family_of(std::uint32_t word) { return id_of(family_of(word)); }

extern "C" const char* scarab_shader_ir_refusal_text(int code) {
    switch (code) {
    case SCARAB_IR_OK: return "ok";
    case SCARAB_IR_BAD_ARGS: return "refused: null buffer, or no capacity";
    case SCARAB_IR_NO_SPACE:
        return "refused: the instruction or block array is smaller than the stream needs";
    case SCARAB_IR_UNKNOWN_FAMILY:
        return "refused: a dword starts no instruction family this decoder knows";
    case SCARAB_IR_NO_TERMINATOR:
        return "refused: the program has no s_endpgm (or reaches padding first)";
    case SCARAB_IR_TRUNCATED:
        return "refused: an instruction runs past the end of the span";
    case SCARAB_IR_BAD_TARGET:
        return "refused: a branch target is not the start of an instruction";
    case SCARAB_IR_TARGET_RANGE:
        return "refused: a branch target is outside the span";
    case SCARAB_IR_NO_BLOCK_SPACE:
        return "refused: more basic blocks than the block array holds";
    default: return "refused: unknown IR-build failure";
    }
}

extern "C" int scarab_shader_ir_build(const std::uint32_t* words, std::size_t word_count,
                                      ScarabIr* out, char* why, std::size_t why_capacity) {
    if (why && why_capacity) why[0] = '\0';
    if (!words || !out || !out->insts || !out->blocks || word_count == 0) {
        write_why(why, why_capacity, "null buffer or empty span");
        return SCARAB_IR_BAD_ARGS;
    }
    out->inst_count = 0;
    out->block_count = 0;
    out->words_covered = 0;
    out->trailing_pad = 0;

    // ---- pass 1: decode the entry program, following control flow ----
    // A worklist seeded at dword 0. An instruction is decoded the first time it is
    // *reached*: NEXT and a conditional branch push the fall-through, BRANCH and a
    // conditional branch push the target, an unresolved indirect jump pushes the
    // fall-through (see below), and STOP ends it. Words the entry never reaches --
    // a constant table, a further program, or dead words between instructions --
    // are therefore never decoded, which is what makes this exact where a linear
    // sweep is not. VIctory follows control flow for exactly this reason
    // (gfx10/mod.rs::decode).
    std::vector<std::uint8_t> reached(word_count, 0);
    std::vector<std::uint32_t> work(1, 0);
    std::vector<ScarabIrInst> decoded;
    bool stopped = false;
    std::uint32_t cover_end = 0;

    while (!work.empty()) {
        const std::size_t at = work.back();
        work.pop_back();
        if (at >= word_count) {
            write_why(why, why_capacity,
                      "the program falls off the span at dword %zu without s_endpgm", at);
            return SCARAB_IR_NO_TERMINATOR;
        }
        if (reached[at]) continue;
        reached[at] = 1;
        // s_code_end doubles as the padding word. Reaching it means the flow ran
        // into the tail: the program's end was never found, so it is refused
        // rather than decoded as instructions.
        if (words[at] == kPad) {
            write_why(why, why_capacity,
                      "the program reaches padding at dword %zu without s_endpgm", at);
            return SCARAB_IR_NO_TERMINATOR;
        }
        const char* fam = nullptr;
        const std::size_t len = instr_length(words, word_count, at, fam);
        const int fid = id_of(fam);
        if (fid == SCARAB_IR_FAMILY_UNKNOWN) {
            write_why(why, why_capacity, "dword %zu (0x%08x) starts no known family",
                      at, words[at]);
            return SCARAB_IR_UNKNOWN_FAMILY;
        }
        if (at + len > word_count) {
            write_why(why, why_capacity, "instruction at %zu needs %zu dwords, %zu remain",
                      at, len, word_count - at);
            return SCARAB_IR_TRUNCATED;
        }
        ScarabIrInst in;
        std::memset(&in, 0, sizeof(in));
        in.offset = (std::uint32_t)at;
        in.length = (std::uint8_t)len;
        in.family_id = (std::uint8_t)fid;
        in.opcode = opcode_of(fam, words[at]);

        // flow
        if (fid == SCARAB_IR_FAMILY_SOPP) {
            const std::uint32_t op = sopp_opcode(words[at]);
            if (sopp_stops(op)) {
                in.flow = SCARAB_IR_FLOW_STOP;
            } else if (sopp_branches(op) || sopp_cbranches(op)) {
                in.flow = sopp_branches(op) ? SCARAB_IR_FLOW_BRANCH : SCARAB_IR_FLOW_CBRANCH;
                // The offset is the low 16 bits, signed, counted from the next
                // instruction (VIctory gfx10/mod.rs::flow).
                const int delta = (int)(std::int16_t)(words[at] & 0xFFFFu);
                const long t = (long)at + (long)len + delta;
                if (t < 0 || t >= (long)word_count) {
                    write_why(why, why_capacity,
                              "branch at %zu targets %ld, outside the span (%zu dwords)",
                              at, t, word_count);
                    return SCARAB_IR_TARGET_RANGE;
                }
                in.target = (std::uint32_t)t;
            }
        } else if (fid == SCARAB_IR_FAMILY_SOPK && in.opcode == 22u) {   // s_call_b64
            in.flow = SCARAB_IR_FLOW_CBRANCH;
            const int delta = (int)(std::int16_t)(words[at] & 0xFFFFu);
            const long t = (long)at + (long)len + delta;
            if (t < 0 || t >= (long)word_count) {
                write_why(why, why_capacity,
                          "s_call_b64 at %zu targets %ld, outside the span", at, t);
                return SCARAB_IR_TARGET_RANGE;
            }
            in.target = (std::uint32_t)t;
        } else if (fid == SCARAB_IR_FAMILY_SOP1 && in.opcode == 32u) {   // s_setpc_b64
            in.flow = SCARAB_IR_FLOW_INDIRECT;
        }

        // implicit registers
        in.reads_exec = masked_by_exec(fid) ? 1 : 0;
        if (fid == SCARAB_IR_FAMILY_SOP1 && sop1_writes_exec(in.opcode)) in.writes_exec = 1;
        if (fid == SCARAB_IR_FAMILY_VOPC || fid == SCARAB_IR_FAMILY_SOPC ||
            (fid == SCARAB_IR_FAMILY_SOPK && in.opcode >= 3u && in.opcode <= 14u))
            in.writes_scc = 1;

        // operands, for the families whose field layouts are measured
        const std::uint32_t w = words[at];
        if (fid == SCARAB_IR_FAMILY_VOP3 || fid == SCARAB_IR_FAMILY_VOP3P) {
            const std::uint32_t w1 = words[at + 1];
            in.dst_present = 1;
            in.dst = classify(w & 0xFFu);
            in.src_count = 3;
            for (unsigned k = 0; k < 3; ++k) in.src[k] = classify((w1 >> (9 * k)) & 0x1FFu);
            if (fid == SCARAB_IR_FAMILY_VOP3 && !vop3b(in.opcode)) {
                for (unsigned k = 0; k < 3; ++k) {
                    in.src[k].neg = (std::uint8_t)(((w1 >> 29) >> k) & 1u);
                    in.src[k].abs = (std::uint8_t)(((w >> 8) >> k) & 1u);
                }
            }
            for (unsigned k = 0; k < 3; ++k) {
                if (((w1 >> (9 * k)) & 0x1FFu) == 0xFFu) {
                    in.literal_present = 1;
                    in.literal = words[at + 2];
                    break;
                }
            }
            in.operands_decoded = 1;
        } else if (fid == SCARAB_IR_FAMILY_VOP1 || fid == SCARAB_IR_FAMILY_VOP2) {
            // The 1-dword vector form, fields as the gated emitter reads them
            // (measured: for a passthrough VS the low 9 bits are 256/257, i.e. v0
            // and v1). VDST is at 24:17, SRC0 is the 9-bit low field, and SRC1 is
            // an 8-bit VGPR number at 16:9 -- but only VOP2 HAS a second source:
            // in VOP1 those bits are the opcode, so claiming a source there would
            // put a register the instruction never reads into the IR.
            in.dst_present = 1;
            in.dst = classify(256u + ((w >> 17) & 0xFFu));
            in.src[0] = classify(w & 0x1FFu);
            in.src_count = 1;
            if (fid == SCARAB_IR_FAMILY_VOP2) {
                in.src[1] = classify(256u + ((w >> 9) & 0xFFu));
                in.src_count = 2;
            }
            if (in.src[0].kind == SCARAB_IR_OP_LITERAL) {
                in.literal_present = 1;
                in.literal = words[at + 1];
            }
            in.operands_decoded = 1;
        } else if (fid == SCARAB_IR_FAMILY_SOP1) {
            in.dst_present = 1;
            in.dst = classify((w >> 16) & 0x7Fu);
            in.src_count = 1;
            in.src[0] = classify(w & 0xFFu);
            in.operands_decoded = 1;
        } else if (fid == SCARAB_IR_FAMILY_SOP2) {
            in.dst_present = 1;
            in.dst = classify((w >> 16) & 0x7Fu);
            in.src_count = 2;
            in.src[0] = classify(w & 0xFFu);
            in.src[1] = classify((w >> 8) & 0xFFu);
            in.operands_decoded = 1;
        } else if (fid == SCARAB_IR_FAMILY_SOPC) {
            in.src_count = 2;
            in.src[0] = classify(w & 0xFFu);
            in.src[1] = classify((w >> 8) & 0xFFu);
            in.operands_decoded = 1;
        } else if (fid == SCARAB_IR_FAMILY_SOPK) {
            in.dst_present = 1;
            in.dst = classify((w >> 16) & 0x7Fu);
            in.operands_decoded = 1;   // the immediate is not a register operand
        }
        if (in.dst_present && (in.dst.index == 126u || in.dst.index == 127u) &&
            in.dst.kind == SCARAB_IR_OP_SPECIAL)
            in.writes_exec = 1;
        if (in.flow == SCARAB_IR_FLOW_STOP) stopped = true;

        if (at + len > cover_end) cover_end = (std::uint32_t)(at + len);
        decoded.push_back(in);

        // the successors control flow hands on
        if (in.flow == SCARAB_IR_FLOW_NEXT) {
            work.push_back((std::uint32_t)(at + len));
        } else if (in.flow == SCARAB_IR_FLOW_BRANCH) {
            work.push_back(in.target);
        } else if (in.flow == SCARAB_IR_FLOW_CBRANCH) {
            work.push_back((std::uint32_t)(at + len));
            work.push_back(in.target);
        } else if (in.flow == SCARAB_IR_FLOW_INDIRECT) {
            // The target is unknown, so it cannot be followed -- but the words
            // after the jump are still the program's remainder, and refusing the
            // whole stream because one jump is computed would throw them away. The
            // flow stays INDIRECT and gets no successor; the fall-through is
            // decoded so the program keeps its full extent.
            work.push_back((std::uint32_t)(at + len));
        }   // STOP pushes nothing
    }

    if (decoded.empty()) {
        write_why(why, why_capacity, "the span holds no instruction");
        return SCARAB_IR_NO_TERMINATOR;
    }
    if (!stopped) {
        write_why(why, why_capacity, "the span ends without s_endpgm");
        return SCARAB_IR_NO_TERMINATOR;
    }
    // Reached in whatever order the worklist happened to take; the IR is a stream,
    // so it comes back sorted by offset.
    std::sort(decoded.begin(), decoded.end(),
              [](const ScarabIrInst& a, const ScarabIrInst& b) { return a.offset < b.offset; });
    if (decoded.size() > out->inst_capacity) {
        write_why(why, why_capacity, "more than %zu instructions", out->inst_capacity);
        return SCARAB_IR_NO_SPACE;
    }
    std::memcpy(out->insts, decoded.data(), decoded.size() * sizeof(ScarabIrInst));
    const std::size_t n = decoded.size();
    out->inst_count = n;
    out->words_covered = cover_end;
    for (std::size_t rest = cover_end; rest < word_count; ++rest) {
        if (words[rest] == kPad) ++out->trailing_pad;
        else ++out->words_after_program;
    }

    // ---- pass 2: basic blocks ----
    // A leader is instruction 0, every branch target, and the instruction after a
    // *conditional* branch (a plain s_branch does not fall through). Leaders are
    // deduplicated and sorted before they become blocks.
    std::size_t nb = 0;
    auto add_leader = [&](std::size_t first) -> int {
        if (first >= n) return 1;
        for (std::size_t k = 0; k < nb; ++k)
            if (out->blocks[k].first == first) return 1;
        if (nb >= out->block_capacity) return 0;
        std::memset(&out->blocks[nb], 0, sizeof(out->blocks[nb]));
        out->blocks[nb].first = (std::uint32_t)first;
        ++nb;
        return 1;
    };
    // A branch target is a dword offset; blocks are indexed by instruction, so the
    // two have to be mapped. They coincided in the linear form only because the
    // instructions in the test streams happened to be one dword wide.
    auto index_of = [&](std::uint32_t off) -> long {
        long lo = 0, hi = (long)n - 1, found = -1;
        while (lo <= hi) {
            const long mid = (lo + hi) / 2;
            if (out->insts[mid].offset <= off) { found = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        return (found >= 0 && out->insts[found].offset == off) ? found : -1;
    };
    if (!add_leader(0)) {
        write_why(why, why_capacity, "no block capacity");
        return SCARAB_IR_NO_BLOCK_SPACE;
    }
    for (std::size_t k = 0; k < n; ++k) {
        const ScarabIrInst& in = out->insts[k];
        if (in.flow == SCARAB_IR_FLOW_BRANCH || in.flow == SCARAB_IR_FLOW_CBRANCH) {
            const long t = index_of(in.target);
            if (t < 0) {
                write_why(why, why_capacity, "branch target %u is not an instruction start",
                          in.target);
                return SCARAB_IR_BAD_TARGET;
            }
            if (in.flow == SCARAB_IR_FLOW_CBRANCH && !add_leader(k + 1)) {
                write_why(why, why_capacity, "more than %zu blocks", out->block_capacity);
                return SCARAB_IR_NO_BLOCK_SPACE;
            }
            if (!add_leader((std::size_t)t)) {
                write_why(why, why_capacity, "more than %zu blocks", out->block_capacity);
                return SCARAB_IR_NO_BLOCK_SPACE;
            }
        }
    }
    // sort leaders and turn them into blocks (they were appended out of order)
    for (std::size_t a = 0; a + 1 < nb; ++a)
        for (std::size_t b = a + 1; b < nb; ++b)
            if (out->blocks[b].first < out->blocks[a].first) {
                ScarabIrBlock t = out->blocks[a];
                out->blocks[a] = out->blocks[b];
                out->blocks[b] = t;
            }
    for (std::size_t b = 0; b < nb; ++b) {
        const std::size_t end = (b + 1 < nb) ? out->blocks[b + 1].first : n;
        out->blocks[b].count = (std::uint32_t)(end - out->blocks[b].first);
    }
    out->block_count = nb;

    // successors: the block holding a target, found by binary search over the
    // sorted leaders.
    auto block_of = [&](std::uint32_t inst) -> int {
        int lo = 0, hi = (int)nb - 1, found = -1;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            if (out->blocks[mid].first <= inst) { found = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        return found;
    };
    for (std::size_t b = 0; b < nb; ++b) {
        ScarabIrBlock& blk = out->blocks[b];
        const std::size_t last = blk.first + blk.count - 1;
        const ScarabIrInst& in = out->insts[last];
        blk.ends_flow = (in.flow != SCARAB_IR_FLOW_NEXT) ? 1 : 0;
        if (in.flow == SCARAB_IR_FLOW_BRANCH || in.flow == SCARAB_IR_FLOW_CBRANCH) {
            const int target_block = block_of((std::uint32_t)index_of(in.target));
            if (target_block < 0) {
                write_why(why, why_capacity, "branch target %u is not a block start",
                          in.target);
                return SCARAB_IR_BAD_TARGET;
            }
            blk.succ[blk.succ_count++] = (std::uint32_t)target_block;
        }
        if (in.flow != SCARAB_IR_FLOW_BRANCH && in.flow != SCARAB_IR_FLOW_STOP &&
            in.flow != SCARAB_IR_FLOW_INDIRECT && b + 1 < nb)
            blk.succ[blk.succ_count++] = (std::uint32_t)(b + 1);
    }
    return SCARAB_IR_OK;
}
