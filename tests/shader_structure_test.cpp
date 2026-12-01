// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_structure_test.cpp -- gate G25: the EXEC guard on every instruction
// ============================================================================
// Phase C2's first half. Structurisation cannot remove EXEC until it knows, per
// instruction, whether the instruction runs unconditionally, under a mask, or
// under a condition it cannot decide. This gate builds real gfx10 streams (the
// same encoders the IR gate uses), runs the analysis over them, and checks the
// classification and every refusal by name.
//
// The rule it pins down: an EXEC write puts the rest of its block into MASKED, and
// a block two paths reach -- one masked, one not -- is UNKNOWN. UNKNOWN is the
// state that must be refused when the instruction is lane-masked, because emitting
// it unguarded would run it on lanes the console masks off.
//
// `--scan <rdna2-file>...` reports the classification over a corpus, which is also
// the size of the structurisation job. It takes a file list rather than a
// directory, so it is bounded by the OS command line (~32,767 chars: about 200
// streams of this corpus) -- pass a sample, not the whole library.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "shader_ir.h"
#include "shader_structure.h"

static int g_failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

namespace {

// The gfx10 encoders the IR gate uses, so the streams here are real encodings
// rather than arbitrary dwords.
uint32_t sopp(uint32_t op, uint32_t imm = 0) {
    return 0xBF800000u | ((op & 0x7Fu) << 16) | (imm & 0xFFFFu);
}
uint32_t sop1(uint32_t op, uint32_t sdst = 0, uint32_t ssrc0 = 0) {
    return 0xBE800000u | ((sdst & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (ssrc0 & 0xFFu);
}
uint32_t vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
    return 0x7E000000u | ((vdst & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (src0 & 0x1FFu);
}
const uint32_t kEndpgm = sopp(1);
const uint32_t kSaveexec = sop1(36, 5, 126);   // s_and_saveexec_b64 s5, exec

struct Built {
    std::vector<ScarabIrInst> insts;
    std::vector<ScarabIrBlock> blocks;
    std::vector<ScarabGuardInfo> guards;
    ScarabIr ir{};
    ScarabGuardStats stats{};
    int rc = 0;
    int guard_rc = 0;
    std::string why;

    int build(const std::vector<uint32_t>& words) {
        insts.assign(64, ScarabIrInst{});
        blocks.assign(64, ScarabIrBlock{});
        guards.assign(64, ScarabGuardInfo{});
        ir.insts = insts.data();
        ir.inst_capacity = insts.size();
        ir.blocks = blocks.data();
        ir.block_capacity = blocks.size();
        char w[256] = {0};
        rc = scarab_shader_ir_build(words.data(), words.size(), &ir, w, sizeof(w));
        why = w;
        return rc;
    }

    int analyse(int strict = 0, size_t cap = 64) {
        char w[512] = {0};
        size_t n = 0;
        guard_rc = scarab_shader_guard_analysis(&ir, guards.data(), cap, &n, &stats, strict, w,
                                                sizeof(w));
        why = w;
        return guard_rc;
    }
};

}  // namespace

// The corpus half: classify every program in a set of .rdna2 streams and report
// the totals. `lane_masked_needing_a_guard` is the number of instructions the
// emitter will have to wrap in a per-lane `if` -- i.e. the size of the
// structurisation job, as a count rather than an impression.
static int scan_paths(char** paths, int count) {
    ScarabGuardStats tot{};
    unsigned programs = 0, ir_refused = 0, guard_refused = 0;
    for (int i = 0; i < count; ++i) {
        FILE* f = std::fopen(paths[i], "rb");
        if (!f) continue;
        std::vector<unsigned char> raw;
        unsigned char buf[1 << 16];
        for (std::size_t got; (got = std::fread(buf, 1, sizeof(buf), f)) > 0;)
            raw.insert(raw.end(), buf, buf + got);
        std::fclose(f);
        if (raw.size() < 4) continue;
        std::vector<uint32_t> words(raw.size() / 4);
        std::memcpy(words.data(), raw.data(), words.size() * 4);

        std::vector<ScarabIrInst> insts(words.size() + 1);
        std::vector<ScarabIrBlock> blocks(words.size() + 1);
        std::vector<ScarabGuardInfo> guards(words.size() + 1);
        ScarabIr ir{};
        ir.insts = insts.data();
        ir.inst_capacity = insts.size();
        ir.blocks = blocks.data();
        ir.block_capacity = blocks.size();
        char w[256] = {0};
        if (scarab_shader_ir_build(words.data(), words.size(), &ir, w, sizeof(w)) != SCARAB_IR_OK) {
            ++ir_refused;
            continue;
        }
        ScarabGuardStats st{};
        size_t n = 0;
        if (scarab_shader_guard_analysis(&ir, guards.data(), guards.size(), &n, &st, 0, w,
                                         sizeof(w)) != SCARAB_GUARD_OK) {
            ++guard_refused;
            continue;
        }
        ++programs;
        tot.instructions += st.instructions;
        tot.full += st.full;
        tot.masked += st.masked;
        tot.unknown += st.unknown;
        tot.lane_masked += st.lane_masked;
        tot.lane_masked_needing_a_guard += st.lane_masked_needing_a_guard;
    }
    std::printf("scan: %u programs (%u refused by the IR, %u by the guard analysis)\n",
                programs, ir_refused, guard_refused);
    std::printf("scan: %u instructions: FULL %u, MASKED %u, UNKNOWN %u\n", tot.instructions,
                tot.full, tot.masked, tot.unknown);
    std::printf("scan: %u lane-masked, of which %u need a per-lane guard\n", tot.lane_masked,
                tot.lane_masked_needing_a_guard);
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 2 && std::strcmp(argv[1], "--scan") == 0) return scan_paths(&argv[2], argc - 2);
    if (argc > 1 && std::strcmp(argv[1], "--help") == 0) {
        std::printf("shader_structure_test [--scan <rdna2-file>...]\n");
        return 0;
    }

    std::printf("guards:\n");

    // 1. a straight-line program: the vector op runs unconditionally
    {
        Built b;
        b.build({vop1(1, 1, 256), kEndpgm});
        check(b.rc == SCARAB_IR_OK && b.analyse() == SCARAB_GUARD_OK, "a straight-line program analyses");
        check(b.stats.instructions == 2 && b.stats.full == 2 && b.stats.masked == 0 &&
                  b.stats.unknown == 0,
              "both instructions are FULL");
        check(b.stats.lane_masked == 1 && b.stats.lane_masked_needing_a_guard == 0,
              "one instruction is lane-masked, and needs no guard");
        check(b.guards[0].guard == SCARAB_GUARD_FULL && b.guards[0].lane_masked == 1 &&
                  b.guards[1].lane_masked == 0,
              "the vector op is masked and full; the terminator is neither");
    }

    // 2. an EXEC write puts the rest of its block under a mask
    {
        Built b;
        b.build({vop1(1, 1, 256), kSaveexec, vop1(2, 2, 257), kEndpgm});
        check(b.rc == SCARAB_IR_OK && b.analyse() == SCARAB_GUARD_OK, "a masked program analyses");
        check(b.guards[0].guard == SCARAB_GUARD_FULL && b.guards[1].guard == SCARAB_GUARD_FULL,
              "everything up to the saveexec is FULL");
        check(b.guards[2].guard == SCARAB_GUARD_MASKED && b.guards[3].guard == SCARAB_GUARD_MASKED,
              "everything after it, in the same block, is MASKED");
        check(b.stats.lane_masked_needing_a_guard == 1,
              "exactly one instruction needs a per-lane guard");
        check(!b.analyse(1), "and it is not a refusal: a known mask is emittable guarded");
    }

    // 2b. one EXEC write puts every lane back on -- and only that one. The operand
    //     code is the same all-ones constant in all three cases below, so this is
    //     the opcode that decides, not the source.
    {
        Built b;
        b.build({sop1(4, 126, 193), vop1(1, 1, 256), kEndpgm});   // s_mov_b64 exec, -1
        b.analyse();
        check(b.guards[1].guard == SCARAB_GUARD_FULL && b.stats.masked == 0,
              "s_mov_b64 exec, -1 leaves every lane on");

        Built n;
        n.build({sop1(8, 126, 193), vop1(1, 1, 256), kEndpgm});   // s_not_b64 exec, -1
        n.analyse();
        check(n.guards[1].guard == SCARAB_GUARD_MASKED,
              "s_not_b64 exec, -1 is not mistaken for a restore (it clears every lane)");

        Built s;
        s.build({sop1(4, 5, 193), vop1(1, 1, 256), kEndpgm});     // s_mov_b64 s5, -1
        s.analyse();
        check(s.guards[1].guard == SCARAB_GUARD_FULL && s.stats.masked == 0,
              "a move to a plain scalar leaves the guard alone");
    }

    // 3. a block two paths reach -- one masked, one not -- is UNKNOWN, and that is
    //    the state that cannot be emitted unguarded
    {
        Built b;
        // 0: s_cbranch_scc1 +2 -> 3   1: s_and_saveexec_b64   2: s_branch +0 -> 3
        // 3: v_mov (reached both ways)   4: s_endpgm
        b.build({sopp(5, 2), kSaveexec, sopp(2, 0), vop1(1, 1, 256), kEndpgm});
        check(b.rc == SCARAB_IR_OK && b.analyse() == SCARAB_GUARD_OK, "a merging program analyses");
        check(b.guards[3].guard == SCARAB_GUARD_UNKNOWN && b.guards[3].lane_masked == 1,
              "the merge point is UNKNOWN, and its vector op is lane-masked");
        check(b.stats.unknown == 2 && b.stats.masked == 1 && b.stats.full == 2 &&
                  b.stats.lane_masked_needing_a_guard == 1,
              "the counts name two unknown (the merge block and its terminator), one masked, "
              "one needing a guard");
        check(b.guards[0].block == 0 && b.guards[2].block == 1 && b.guards[3].block == 2,
              "instructions are attributed to the right blocks");

        Built s;
        s.build({sopp(5, 2), kSaveexec, sopp(2, 0), vop1(1, 1, 256), kEndpgm});
        const int r = s.analyse(1);
        check(r == SCARAB_GUARD_UNRESOLVED && s.why.find("dword 3") != std::string::npos &&
                  s.why.find("VOP1") != std::string::npos,
              "strict mode refuses it, naming the instruction and the reason");
    }

    std::printf("refusals:\n");
    {
        Built b;
        b.build({vop1(1, 1, 256), kEndpgm});
        ScarabGuardInfo g[4];
        ScarabGuardStats st{};
        size_t n = 0;
        char w[256] = {0};
        check(scarab_shader_guard_analysis(nullptr, g, 4, &n, &st, 0, w, sizeof(w)) ==
                  SCARAB_GUARD_BAD_ARGS,
              "no IR is refused");
        check(scarab_shader_guard_analysis(&b.ir, g, 1, &n, &st, 0, w, sizeof(w)) ==
                  SCARAB_GUARD_NO_ROOM && n == 2,
              "a small array is refused, with the count");
        bool named = true;
        for (int c = 0; c <= 3; ++c) {
            const char* t = scarab_shader_guard_refusal_text(c);
            named = named && t && *t;
        }
        check(named, "every refusal code has text");
        check(std::strcmp(scarab_shader_guard_name(SCARAB_GUARD_MASKED), "MASKED") == 0 &&
                  std::strcmp(scarab_shader_guard_name(SCARAB_GUARD_UNKNOWN), "UNKNOWN") == 0,
              "guard names resolve");
    }

    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
