// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_record.h -- the FSSM record: code span and bindings, in the layer
// ===========================================================================
// The FSSM payload is not only a code span. After the sentinel table it holds one
// 0x54-byte record per stage, and in each record two tables that say where the
// shader's **root signature parameters** and **used resources** arrive. This is
// the answer to the question docs/shader-abi-notes.md left open -- where an
// console shader's bindings live -- and it is what scarab_shader_synthesise_bindings
// will be built on.
//
// The port of tools/fssm_record.py. The layouts are recovered from the record
// itself and are the same shape the sibling translator that renders this title
// reads (VIctory, GPL-3.0: crates/victory-shader/src/native.rs), so they are data,
// not inference. Parity is gated: tests/fssm_record_parity.py runs both decoders
// over the corpus and fails on any difference.
//
// Every offset in the record is **payload-relative**: the payload starts after the
// 16-byte FSSM header (magic, version, u64 size), so payload offset 0 is byte 0x10
// of the blob. That is why `code_offset + 0x10` is where the ISA begins.
//
// The tables are read in two steps on purpose. A root-layout table holds one entry
// per **immediate sampler** as well as one per root parameter, so counts in the
// hundreds are normal (measured: 310 root entries, 109 used, over the corpus) --
// embedding fixed arrays in the record would either truncate them or put hundreds
// of kilobytes on the caller's stack. So: scarab_shader_records fills a small
// metadata record (counts included), and the two accessors decode entries into a
// buffer the caller sizes. A count larger than the caller's buffer is refused by
// name with the count still reported, never truncated.

#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SCARAB_RECORD_OK = 0,
    SCARAB_RECORD_NOT_FSSM = 1,        // magic, size or version is wrong
    SCARAB_RECORD_BAD_SLOT_TABLE = 2,  // the slot count is not the expected 6
    SCARAB_RECORD_BAD_RECORD = 3,      // a stage record runs past the payload
    SCARAB_RECORD_BAD_TABLE = 4,       // a root/used table runs past the payload
    SCARAB_RECORD_TOO_MANY = 5,        // more entries than the hard sanity bound
    SCARAB_RECORD_NO_ROOM = 6,         // the output array is too small
    SCARAB_RECORD_NONE = 7,            // no stage record at all
    SCARAB_RECORD_BAD_INDEX = 8,       // record_index past the stages present
};

#define SCARAB_MAX_STAGE_RECORDS 8
// A hard sanity bound, not a format limit: a count that claims more entries than
// any real root signature is refused by name rather than sized for.
#define SCARAB_MAX_BINDING_ENTRIES 4096

// Root parameter types, from the record's own values (native.rs RootType).
enum {
    SCARAB_ROOT_CONSTANTS = 0,          // root constants
    SCARAB_ROOT_DESCRIPTOR = 1,         // a 64-bit buffer address
    SCARAB_ROOT_TABLE = 3,              // heap address of a descriptor-table range
    SCARAB_ROOT_IMMEDIATE_SAMPLER = 4,  // a sampler the root signature fixes
    SCARAB_ROOT_RESOURCE_HEAP = 5,      // the CBV/SRV/UAV heap address (SM 6.6)
    SCARAB_ROOT_SAMPLER_HEAP = 6,       // the sampler heap address
};

// Resource types in a used-resource entry (native.rs ResourceType).
enum {
    SCARAB_RES_SRV = 0,
    SCARAB_RES_SAMPLER = 1,
    SCARAB_RES_CBV = 2,
    SCARAB_RES_UAV = 3,
};

typedef struct ScarabRootParam {
    uint32_t root_type;            // SCARAB_ROOT_*
    uint32_t table_offset_dwords;  // of the range within its table
    uint32_t user_sgprs;           // user SGPRs from `first_user_dword` on
    uint32_t base_register;        // shader register of the first descriptor
    uint8_t first_user_dword;      // index into the user-data bank
    uint8_t root_slot;             // index of the parameter in the root signature
} ScarabRootParam;

typedef struct ScarabUsedResource {
    uint8_t resource_type;         // SCARAB_RES_*
    uint8_t root_type;             // SCARAB_ROOT_*
    uint32_t table_offset_dwords;
    uint32_t lower_bound;          // shader register of the first descriptor read
    uint32_t stride;
    uint8_t descriptor_dwords;     // 4 or 8
    uint8_t first_user_dword;
    uint8_t root_slot;
} ScarabUsedResource;

typedef struct ScarabStageRecord {
    char stage[8];                 // "ls","hs","es","gs","vs","ps","ms","cs"
    uint32_t wave32;               // 1 when the program runs 32 lanes per wave
    uint32_t vgprs;
    uint32_t sgprs;
    uint32_t lds_bytes;
    uint32_t code_offset;          // payload-relative
    uint32_t code_size;            // bytes
    uint32_t code_end;             // code_offset + code_size
    uint32_t root_param_count;     // entries in the root-layout table
    uint32_t used_resource_count;  // entries in the used-resource table
} ScarabStageRecord;

// Decode the per-stage metadata of an FSSM payload. `out` holds up to
// `out_capacity` records; `*out_count` receives how many are present, in slot
// order (the same order the accessors index by). Returns SCARAB_RECORD_OK, or a
// refusal code with a named reason in `why`. `out_count` is written whenever the
// header is readable, so a NO_ROOM refusal still tells the caller the size.
int scarab_shader_records(const void* fssm, size_t fssm_size,
                          ScarabStageRecord* out, size_t out_capacity,
                          size_t* out_count, char* why, size_t why_capacity);

// Decode the root-layout table of the `record_index`-th stage record (as
// scarab_shader_records numbered them). `*out_count` is the table's own count;
// when it is larger than `out_capacity` nothing is written and the return is
// SCARAB_RECORD_NO_ROOM, so the caller can size and retry.
int scarab_shader_root_params(const void* fssm, size_t fssm_size, size_t record_index,
                              ScarabRootParam* out, size_t out_capacity, size_t* out_count,
                              char* why, size_t why_capacity);

// The used-resource table of the same record. Same contract.
int scarab_shader_used_resources(const void* fssm, size_t fssm_size, size_t record_index,
                                 ScarabUsedResource* out, size_t out_capacity,
                                 size_t* out_count, char* why, size_t why_capacity);

// Human-readable refusal reason for a code above. Never NULL.
const char* scarab_shader_record_refusal_text(int code);

#ifdef __cplusplus
}
#endif
