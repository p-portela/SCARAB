// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_emit.h -- console container -> HLSL, in the layer
// ===========================================================================
// The port of tools/hlsl_emit.py. Same output, byte for byte, because the Python
// is what measured the operand layout and the interface it emits has been
// diffed against real containers. The parity gate (tools/hlsl_parity.py, CTest
// G16) runs both over the corpus and fails on any difference, so this file can
// be trusted to the same degree as the Python it replaces -- no more.
//
// Interface: complete. Every ISG1/OSG1 element is emitted.
// Body: the measured subset (V_MOV_B32, V_MIN_U16, EXP, no-effect SOPP). Anything
// else is *withheld*: the text still contains the signature, followed by
// "// entry point withheld: <reason>", so there is no entry point to compile.
// That is deliberate -- a refusal that names the instruction is the work item.

#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SCARAB_EMIT_OK = 0,        // text written; it may hold the withheld marker
    SCARAB_EMIT_REFUSED = 1,   // nothing emitted, `why` says what was unreadable
    SCARAB_EMIT_NO_ROOM = 2,   // `*out_len` is the required size, including the NUL
};

// `container` is the DXBC-shaped console container (the one carrying ISG1/OSG1,
// HASH and the DXIL part): the interface lives there, and an emitter with no
// interface cannot declare anything. `fssm` is that container's unwrapped code
// payload, passed separately so this unit needs no zlib -- the caller already
// has to inflate 'XBCH' to get here.
int scarab_shader_emit_hlsl(const void* container, size_t container_size,
                            const void* fssm, size_t fssm_size,
                            char* out, size_t out_capacity, size_t* out_len,
                            char* why, size_t why_capacity);

// The marker the text carries when the body was withheld. A caller that compiles
// the output must test for it: without it the text has no entry point.
extern const char* const scarab_shader_emit_withheld;

#ifdef __cplusplus
}
#endif
