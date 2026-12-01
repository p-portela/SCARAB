// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_resource.h -- which root parameter each descriptor read resolves to
// ===========================================================================
// Phase C3 of docs/plans/2026-12-01-shader-translation-layer.md. The FSSM
// record's *used-resource* table says which descriptors a shader reads; its
// *root-layout* table says which root parameters carry them. This joins the two,
// which is what lets a translated shader's descriptor reads be re-pointed at a PC
// root signature instead of guessed at.
//
// The join key is measured against the corpus, not assumed. A used resource
// resolves to the root parameters whose `root_slot` equals its own **where one of
// them agrees on `root_type`**: several layout entries share a slot by design (a
// descriptor table plus its immediate samplers), so the match is "some entry at
// that slot carries this type", never "the entry at that index". Over a 3,000
// payload corpus sample every one of 106,328 used resources resolved this way. A
// resource that does not resolve is refused by name -- never matched to the
// nearest slot.
//
// The tables are decoded by shader_record.h; this does not re-read the record.

#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SCARAB_TRACE_OK = 0,
    SCARAB_TRACE_BAD_ARGS = 1,       // a null payload, or an empty one
    SCARAB_TRACE_NO_RECORD = 2,      // the record does not decode (shader_record.h)
    SCARAB_TRACE_NO_ROOM = 3,        // the output array is smaller than the table
    SCARAB_TRACE_UNRESOLVED = 4,     // a used resource names no root parameter
};

// One descriptor read, and the root parameter it resolves to. `resolved` is
// always 1 on a returned binding -- a failure is a refusal, not a row with a
// guess in it -- but it is carried so a caller can serialise the array as-is.
typedef struct ScarabResourceBinding {
    uint8_t  resource_type;         // SCARAB_RES_* (shader_record.h)
    uint8_t  root_type;             // SCARAB_ROOT_* of the matched root parameter
    uint8_t  descriptor_dwords;     // 4 or 8
    uint8_t  resolved;
    uint32_t lower_bound;           // shader register of the first descriptor read
    uint32_t stride;                // dwords between consecutive descriptors
    uint32_t table_offset_dwords;   // of the range within its table
    uint32_t base_register;         // the root parameter's shader register
    uint8_t  root_slot;             // the root signature slot
    uint8_t  first_user_dword;      // index into the user-data bank
} ScarabResourceBinding;

// Resolve every used resource of the `record_index`-th stage record (as
// scarab_shader_records numbered them) against that record's root-layout table.
// `*out_count` receives the size the table needs, so a NO_ROOM refusal still
// tells the caller how big to make the array. Returns SCARAB_TRACE_OK, or a
// refusal code with a named reason in `why`.
int scarab_shader_resource_trace(const void* fssm, size_t fssm_size, size_t record_index,
                                 ScarabResourceBinding* out, size_t out_capacity,
                                 size_t* out_count, char* why, size_t why_capacity);

// Human-readable refusal reason for a code above. Never NULL.
const char* scarab_shader_resource_refusal_text(int code);

#ifdef __cplusplus
}
#endif
