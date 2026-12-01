// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_structure.h -- the EXEC guard on every instruction (Phase C2, first)
// ===========================================================================
// Structurisation (Phase C2) has to answer one question per instruction before it
// can remove EXEC: *is this instruction unconditionally executed, is a mask in
// effect, or can neither be established?* A vector instruction with a mask needs a
// per-lane guard in the emitted code; one whose guard cannot be decided cannot be
// emitted at all and must be refused by name rather than emitted unguarded.
//
// This is that analysis, and nothing else: it reads the IR, classifies every
// instruction, and reports the counts. No code is emitted and nothing existing
// consumes it, so it cannot change what the pipeline produces today.
//
// The lattice is deliberately conservative -- it over-approximates masks, never
// under-approximates them:
//
//   FULL     EXEC is all lanes at this point. The entry block starts here: lanes
//            that are inactive at entry (off-screen pixels, a partial wave) are
//            lanes nothing depends on, which is the abstraction the rest of the
//            pipeline already uses (VIctory's structure pass does the same).
//   MASKED   an EXEC write has been executed on every path into it, so a mask is
//            in effect. Any EXEC write counts, including a saveexec whose restored
//            value happens to be all-ones -- reading a constant back out of EXEC is
//            a refinement this does not do yet, and guessing it would be the unsafe
//            direction.
//   UNKNOWN  the paths into it disagree (one masked, one not). This is the state
//            that has to be refused: emitting such an instruction unguarded would
//            run it on lanes the console masks off.
//
// The outcome over a corpus is also the size of the structurisation job: the
// `lane_masked_needing_a_guard` count is how many instructions the emitter must
// wrap in a per-lane `if`.

#pragma once
#include <stddef.h>
#include <stdint.h>

#include "shader_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SCARAB_GUARD_OK = 0,
    SCARAB_GUARD_BAD_ARGS = 1,      // no IR, or an IR with no instructions
    SCARAB_GUARD_NO_ROOM = 2,       // the output array is smaller than the program
    SCARAB_GUARD_UNRESOLVED = 3,    // a lane-masked instruction's guard is UNKNOWN
};

enum {
    SCARAB_GUARD_FULL = 0,          // EXEC is all lanes here
    SCARAB_GUARD_MASKED = 1,        // an EXEC write dominates: a mask is in effect
    SCARAB_GUARD_UNKNOWN = 2,       // the paths into it disagree
};

typedef struct ScarabGuardInfo {
    uint8_t guard;          // SCARAB_GUARD_* on entry to the instruction
    uint8_t lane_masked;    // the instruction is lane-masked (its IR reads EXEC)
    uint16_t block;         // the basic block it belongs to
} ScarabGuardInfo;

typedef struct ScarabGuardStats {
    uint32_t instructions;
    uint32_t full;
    uint32_t masked;
    uint32_t unknown;
    uint32_t lane_masked;                 // instructions a mask applies to
    uint32_t lane_masked_needing_a_guard; // ...and are not proven FULL
} ScarabGuardStats;

// Classify every instruction of `ir` (built by scarab_shader_ir_build) into `out`.
// `*out_count` receives the instruction count, so a NO_ROOM refusal still tells the
// caller how big to make the array. With `strict` non-zero, a lane-masked
// instruction whose guard is UNKNOWN is refused by name (SCARAB_GUARD_UNRESOLVED,
// with the instruction's offset in `why`); MASKED is *not* a refusal -- it is a
// known mask, and the stats say how many instructions need a per-lane guard.
int scarab_shader_guard_analysis(const ScarabIr* ir, ScarabGuardInfo* out, size_t out_capacity,
                                 size_t* out_count, ScarabGuardStats* out_stats, int strict,
                                 char* why, size_t why_capacity);

// Human-readable refusal reason. Never NULL.
const char* scarab_shader_guard_refusal_text(int code);

// "FULL" / "MASKED" / "UNKNOWN" for a SCARAB_GUARD_*. Never NULL.
const char* scarab_shader_guard_name(int guard);

#ifdef __cplusplus
}
#endif
