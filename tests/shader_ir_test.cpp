// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_ir_test.cpp -- gate G23: the instruction stream as an IR + CFG
// ============================================================================
// No game data, no GPU. The streams are built in this process from real gfx10
// encodings, so the gate runs everywhere and asserts the decoder's own behaviour:
//
//   1. one IR instruction per machine instruction, dwords covered exactly once,
//      operands decoded, and the block structure for a straight-line program;
//   2. a conditional branch and a backward branch give the expected CFG (leaders,
//      successors, a self-loop), and a branch's target is the encoded one;
//   3. implicit registers: a vector instruction reads EXEC, a SOP1 saveexec form
//      and a write to exec_lo/hi write it, a compare writes SCC;
//   4. every malformed stream is refused by name -- an unknown family, no
//      terminator, a non-padding word after the terminator, a branch outside the
//      span, a truncated instruction, too small buffers.
//
// `--ir <file>...` prints the IR in a canonical form, which tests/shader_ir_check.py
// (G24) diffs against the independent Python boundary model over the corpus.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "shader_ir.h"

static int g_failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

namespace {

constexpr uint32_t kPad = 0xBF9F0000u;

// SOPP: family marker 0xBF800000, opcode at 16, a 16-bit immediate.
uint32_t sopp(uint32_t op, uint32_t imm = 0) {
    return 0xBF800000u | ((op & 0x7Fu) << 16) | (imm & 0xFFFFu);
}
// SOP1: marker 0xBE800000, opcode at 8, sdst at 16, ssrc0 low byte.
uint32_t sop1(uint32_t op, uint32_t sdst = 0, uint32_t ssrc0 = 0) {
    return 0xBE800000u | ((sdst & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (ssrc0 & 0xFFu);
}
// SOP2: bits 31:30 must be 10, opcode at 23, sdst at 16, two low-byte sources.
uint32_t sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
    return 0x80000000u | ((op & 0x7Fu) << 23) | ((sdst & 0x7Fu) << 16) |
           (ssrc0 & 0xFFu) | ((ssrc1 & 0xFFu) << 8);
}
// SOPK: bits 29:23 hold 0x60|opcode, sdst at 16, a 16-bit immediate.
uint32_t sopk(uint32_t op, uint32_t sdst = 0, uint32_t imm = 0) {
    return 0xB0000000u | ((op & 0x1Fu) << 23) | ((sdst & 0x7Fu) << 16) | (imm & 0xFFFFu);
}
// VOP1: marker 0x7E000000 (sel == 0x3F), opcode at 9, VDST at 17, SRC0 low 9 bits.
uint32_t vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
    return 0x7E000000u | ((vdst & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (src0 & 0x1FFu);
}
// VOP2: opcode at 25, VDST at 17, an 8-bit VGPR src1 at 9, SRC0 low 9 bits.
uint32_t vop2(uint32_t op, uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
    return ((op & 0x3Fu) << 25) | ((vdst & 0xFFu) << 17) | ((vsrc1 & 0xFFu) << 9) |
           (src0 & 0x1FFu);
}
// VOPC: marker sel == 0x3E (0x7C000000).
uint32_t vopc() { return 0x7C000000u; }

const uint32_t kEndpgm = sopp(1);

struct Built {
    std::vector<ScarabIrInst> insts;
    std::vector<ScarabIrBlock> blocks;
    ScarabIr ir{};
    int rc = 0;
    std::string why;

    int build(const std::vector<uint32_t>& words, size_t inst_cap = 64, size_t blk_cap = 64) {
        insts.assign(inst_cap, ScarabIrInst{});
        blocks.assign(blk_cap, ScarabIrBlock{});
        ir.insts = insts.data();
        ir.inst_capacity = inst_cap;
        ir.blocks = blocks.data();
        ir.block_capacity = blk_cap;
        char w[256] = {0};
        rc = scarab_shader_ir_build(words.data(), words.size(), &ir, w, sizeof(w));
        why = w;
        return rc;
    }
};

}  // namespace

static int dump_one(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); return 2; }
    std::vector<unsigned char> b;
    unsigned char buf[1 << 16];
    for (size_t got; (got = std::fread(buf, 1, sizeof(buf), f)) > 0;)
        b.insert(b.end(), buf, buf + got);
    std::fclose(f);
    std::printf("file %s\n", path);
    std::vector<uint32_t> words(b.size() / 4);
    std::memcpy(words.data(), b.data(), words.size() * 4);

    std::vector<ScarabIrInst> insts(words.size() + 1);
    std::vector<ScarabIrBlock> blocks(words.size() + 1);
    ScarabIr ir{};
    ir.insts = insts.data(); ir.inst_capacity = insts.size();
    ir.blocks = blocks.data(); ir.block_capacity = blocks.size();
    char why[256] = {0};
    const int rc = scarab_shader_ir_build(words.data(), words.size(), &ir, why, sizeof(why));
    if (rc != SCARAB_IR_OK) {
        std::printf("refused %d %s\n", rc, scarab_shader_ir_refusal_text(rc));
        return 1;
    }
    std::printf("words %u covered %u pad %u after %u insts %zu blocks %zu\n", (unsigned)words.size(),
                ir.words_covered, ir.trailing_pad, ir.words_after_program,
                ir.inst_count, ir.block_count);
    for (size_t k = 0; k < ir.inst_count; ++k) {
        const ScarabIrInst& in = ir.insts[k];
        std::printf("inst %u %u %s %u %u %u %u\n", in.offset, in.length,
                    scarab_shader_ir_family_name(in.family_id), in.opcode, in.flow,
                    in.target, in.operands_decoded);
    }
    for (size_t k = 0; k < ir.block_count; ++k) {
        const ScarabIrBlock& bl = ir.blocks[k];
        std::printf("block %u %u %u %u %u\n", bl.first, bl.count, bl.succ_count,
                    bl.succ_count > 0 ? bl.succ[0] : 0,
                    bl.succ_count > 1 ? bl.succ[1] : 0);
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--ir") == 0) {
        int rc = 0;
        for (int i = 2; i < argc; ++i)
            if (dump_one(argv[i]) != 0) rc = 1;
        return rc;
    }

    std::printf("G23 instruction stream -> IR + CFG\n");

    // 1. a straight-line program: one instruction per machine instruction
    {
        Built b;
        // v_mov_b32 v1, v0  (VOP1 opcode 1, SRC0 = 256 = v0), then s_endpgm
        const std::vector<uint32_t> w = {vop1(1, 1, 256), kEndpgm};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK, "a straight-line program decodes");
        check(b.ir.inst_count == 2 && b.ir.words_covered == 2 && b.ir.trailing_pad == 0,
              "two instructions, both dwords covered");
        check(b.ir.insts[0].family_id == SCARAB_IR_FAMILY_VOP1 && b.ir.insts[0].length == 1,
              "the first is a one-dword VOP1");
        check(b.ir.insts[0].dst.kind == SCARAB_IR_OP_VGPR && b.ir.insts[0].dst.index == 1,
              "its destination is v1");
        check(b.ir.insts[0].src_count == 1 && b.ir.insts[0].src[0].kind == SCARAB_IR_OP_VGPR &&
              b.ir.insts[0].src[0].index == 0,
              "it has exactly one source, v0 (VOP1 has no second source)");
        check(b.ir.insts[0].reads_exec == 1, "a vector instruction reads EXEC");
        check(b.ir.insts[0].operands_decoded == 1, "its operands are decoded");
        check(b.ir.insts[1].flow == SCARAB_IR_FLOW_STOP && b.ir.insts[1].opcode == 1,
              "s_endpgm is the terminal instruction");
        check(b.ir.block_count == 1 && b.ir.blocks[0].first == 0 &&
              b.ir.blocks[0].count == 2 && b.ir.blocks[0].succ_count == 0 &&
              b.ir.blocks[0].ends_flow == 1,
              "one block, two instructions, no successor");
    }

    // 2. a conditional branch: target, fall-through, and the encoded offset
    {
        Built b;
        // 0: v_mov  1: s_cbranch_scc1 +2 -> target 4   2,3: v_mov   4: s_endpgm
        const std::vector<uint32_t> w = {vop1(1, 1, 256), sopp(5, 2), vop1(1, 2, 256),
                                        vop1(1, 3, 256), kEndpgm};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK, "a conditional branch decodes");
        check(b.ir.insts[1].flow == SCARAB_IR_FLOW_CBRANCH && b.ir.insts[1].target == 4,
              "the branch is conditional and targets dword 4 (next + imm)");
        check(b.ir.block_count == 3, "three blocks: entry, fall-through, target");
        check(b.ir.blocks[0].count == 2 && b.ir.blocks[0].succ_count == 2 &&
              b.ir.blocks[0].succ[0] == 2 && b.ir.blocks[0].succ[1] == 1,
              "the entry block reaches the target block and the fall-through");
        check(b.ir.blocks[1].first == 2 && b.ir.blocks[1].count == 2 &&
              b.ir.blocks[1].succ_count == 1 && b.ir.blocks[1].succ[0] == 2,
              "the fall-through block runs into the target block");
        check(b.ir.blocks[2].first == 4 && b.ir.blocks[2].succ_count == 0,
              "the target block ends the program");
    }

    // 3. a backward branch is a loop back to the block it came from
    {
        Built b;
        // 0: s_cbranch_scc1 +1 -> 2   1: s_branch -2 -> 0   2: s_endpgm
        const std::vector<uint32_t> w = {sopp(5, 1), sopp(2, (uint32_t)(int16_t)-2), kEndpgm};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK, "a backward branch decodes");
        check(b.ir.insts[1].flow == SCARAB_IR_FLOW_BRANCH && b.ir.insts[1].target == 0,
              "s_branch targets dword 0");
        check(b.ir.block_count == 3 && b.ir.blocks[1].succ_count == 1 &&
              b.ir.blocks[1].succ[0] == 0,
              "the middle block loops back to the entry block");
    }

    // 4. an indirect jump is named as such, not silently a fall-through
    {
        Built b;
        const std::vector<uint32_t> w = {sop1(32, 0, 0), kEndpgm};   // s_setpc_b64
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK && b.ir.insts[0].flow == SCARAB_IR_FLOW_INDIRECT,
              "s_setpc_b64 is an indirect jump");
    }

    // 5. implicit registers and operands for the scalar families
    {
        Built b;
        const std::vector<uint32_t> w = {sop2(14, 5, 1, 2), // s_and_b32 s5, s1, s2
                                        vopc(),             // a compare writes SCC
                                        sop1(36, 5, 126),   // s_and_saveexec_b64 s5, exec
                                        sopk(3, 0, 7),      // s_cmpk_eq_i32
                                        kEndpgm};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK, "the scalar forms decode");
        check(b.ir.insts[0].dst.kind == SCARAB_IR_OP_SGPR && b.ir.insts[0].dst.index == 5 &&
              b.ir.insts[0].src_count == 2 && b.ir.insts[0].src[0].index == 1 &&
              b.ir.insts[0].src[1].index == 2,
              "s_and_b32 s5, s1, s2 decodes its three registers");
        check(b.ir.insts[1].family_id == SCARAB_IR_FAMILY_VOPC && b.ir.insts[1].writes_scc == 1 &&
              b.ir.insts[1].operands_decoded == 0,
              "VOPC writes SCC, and its operand layout is not guessed (undecoded)");
        check(b.ir.insts[2].writes_exec == 1, "s_and_saveexec_b64 writes EXEC");
        check(b.ir.insts[3].writes_scc == 1, "an s_cmpk_* compare writes SCC");
        check(b.ir.insts[0].reads_exec == 0, "a scalar op is not lane-masked");
    }

    // 5b. a write to exec_lo/hi is a write to EXEC, whatever the opcode
    {
        Built b;
        const std::vector<uint32_t> w = {sop2(14, 126, 1, 2), kEndpgm};  // s_and_b32 exec_lo, s1, s2
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK && b.ir.insts[0].dst.kind == SCARAB_IR_OP_SPECIAL &&
              b.ir.insts[0].dst.index == 126 && b.ir.insts[0].writes_exec == 1,
              "writing exec_lo is recorded as writing EXEC");
    }

    // 6. padding after the terminator is counted, not decoded; and a span holds
    //    more than one program (the corpus has these: a second program after the
    //    first s_endpgm, then the padding)
    {
        Built b;
        const std::vector<uint32_t> w = {kEndpgm, kPad, kPad};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK && b.ir.inst_count == 1 && b.ir.words_covered == 1 &&
              b.ir.trailing_pad == 2,
              "two padding dwords after s_endpgm are counted, not decoded");
    }
    {
        Built b;
        // The program is [v_mov, s_endpgm]; the rest of the span is the tail: a
        // further program here, plus padding. The tail is reported, not decoded.
        const std::vector<uint32_t> w = {vop1(1, 1, 256), kEndpgm,
                                        vop1(1, 2, 256), kEndpgm, kPad};
        int rc = b.build(w);
        check(rc == SCARAB_IR_OK && b.ir.inst_count == 2 && b.ir.words_covered == 2 &&
              b.ir.trailing_pad == 1 && b.ir.words_after_program == 2,
              "the words after the program are reported, not decoded");
        check(b.ir.block_count == 1 && b.ir.blocks[0].count == 2 &&
              b.ir.blocks[0].succ_count == 0,
              "the program is one block ending at its terminator");
    }

    // 7. every malformed stream is refused by name
    {
        Built b;
        check(b.build({0xC0000000u, kEndpgm}) == SCARAB_IR_UNKNOWN_FAMILY,
              "a dword starting no family is refused");
        check(b.build({vop1(1, 1, 256)}) == SCARAB_IR_NO_TERMINATOR,
              "a stream with no s_endpgm is refused");
        check(b.build({kPad, kPad}) == SCARAB_IR_NO_TERMINATOR,
              "a span of pure padding is refused (it holds no program)");
        check(b.build({vop1(1, 1, 256), kPad, kEndpgm}) == SCARAB_IR_NO_TERMINATOR,
              "padding before a terminator is refused, not guessed at");
        check(b.build({sopp(2, 100), kEndpgm}) == SCARAB_IR_TARGET_RANGE,
              "a branch outside the span is refused");
        check(b.build({0xF0000006u}) == SCARAB_IR_TRUNCATED,
              "an instruction running past the span is refused");
        check(b.build({vop1(1, 1, 256), kEndpgm}, 1, 64) == SCARAB_IR_NO_SPACE,
              "too small an instruction buffer is refused");
        check(b.build({vop1(1, 1, 256), kEndpgm}, 64, 0) == SCARAB_IR_NO_BLOCK_SPACE,
              "too small a block buffer is refused");

        std::vector<ScarabIrInst> insts(4);
        std::vector<ScarabIrBlock> blocks(4);
        ScarabIr ir{};
        ir.insts = insts.data(); ir.inst_capacity = insts.size();
        ir.blocks = blocks.data(); ir.block_capacity = blocks.size();
        char w[64] = {0};
        check(scarab_shader_ir_build(nullptr, 0, &ir, w, sizeof(w)) == SCARAB_IR_BAD_ARGS,
              "null or empty input is refused");
    }
    check(scarab_shader_ir_refusal_text(SCARAB_IR_UNKNOWN_FAMILY) != nullptr &&
          scarab_shader_ir_refusal_text(999) != nullptr,
          "every refusal code has text, unknown ones included");
    check(std::strcmp(scarab_shader_ir_family_name(SCARAB_IR_FAMILY_VOP3), "VOP3") == 0 &&
          std::strcmp(scarab_shader_ir_family_name(999), "UNKNOWN") == 0,
          "family names resolve, unknown ones included");

    std::printf("%s G23 IR + CFG decoder (%d failure%s)\n",
                g_failures ? "FAIL" : "ok  ", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
