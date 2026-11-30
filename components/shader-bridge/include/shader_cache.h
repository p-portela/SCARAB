// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_cache.h -- the warm-up's on-disk result, and the runtime's lookup
// ===========================================================================
// One file holds the whole library's translation state. The first boot fills
// it; every later boot reads it. Keyed by a content hash of the FSSM payload,
// so the warm-up pass and the title's own upload of the same shader agree
// without anything having to name it.
//
// The file is written to `.tmp` and renamed, so a machine that loses power
// during the first boot has either the old cache or the new one, never a
// half-index. A file that does not validate is reported as corrupt, never
// silently treated as empty: an empty cache would look exactly like a library
// with nothing translatable in it.
//
// Not thread-safe for writing (one warm-up pass, one thread). Reading is: the
// blob reads carry their own file offsets, so two upload threads cannot
// trample each other's file position.

#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCARAB_SHADER_KEY_BYTES 16

enum {
    SCARAB_SHADER_UNCACHED   = 0,
    SCARAB_SHADER_TRANSLATED = 1,  // blob present and usable
    SCARAB_SHADER_REFUSED    = 2,  // no blob; `code` is translate()'s return
};

// Field order is the on-disk layout: the 64-bit offset sits first so the struct
// has no padding and the table can be written as a memcpy of the array.
typedef struct ScarabShaderEntry {
    uint8_t  key[SCARAB_SHADER_KEY_BYTES];
    uint64_t blob_offset;
    uint32_t blob_size;
    uint8_t  status;
    uint8_t  code;        // scarab_shader_translate() return value when refused
    uint8_t  stage;       // XtlShaderStage
    uint8_t  reserved;
} ScarabShaderEntry;      // 32 bytes; the on-disk table is this struct, exactly

// Content key for a payload. Same bytes -> same key, always, on every host.
// The cache is local data, so this is a fingerprint, not a MAC: 128 bits from
// two FNV-1a passes. shortcut: not collision-proof against an attacker who can
// write the game directory; upgrade to SHA-256 if the cache is ever shared.
void scarab_shader_key(const void* data, size_t size, uint8_t out[SCARAB_SHADER_KEY_BYTES]);

typedef struct ScarabShaderCache ScarabShaderCache;

// NULL when the file is absent (a miss: warm the library) or unusable. `diag`
// always says which, because "the cache did not load" has three different
// answers and only one of them is normal.
ScarabShaderCache* scarab_shader_cache_open(const wchar_t* path, char* diag, size_t diag_cap);
void scarab_shader_cache_close(ScarabShaderCache* cache);
unsigned scarab_shader_cache_count(const ScarabShaderCache* cache);
const ScarabShaderEntry* scarab_shader_cache_find(const ScarabShaderCache* cache,
                                                  const uint8_t key[SCARAB_SHADER_KEY_BYTES]);
// Copy a translated blob into `out` (`entry->blob_size` bytes). 0 on success.
// Non-zero when the entry is not a translation, or the read came up short --
// a short read is a corrupt file, not a shader that is allowed to go through.
int scarab_shader_cache_read(const ScarabShaderCache* cache, const ScarabShaderEntry* entry,
                             void* out, size_t capacity);

typedef struct ScarabShaderCacheWriter ScarabShaderCacheWriter;

ScarabShaderCacheWriter* scarab_shader_cache_writer_open(const wchar_t* path,
                                                         char* diag, size_t diag_cap);
// 0 added, 1 already present (same key seen earlier in this pass), <0 error.
int scarab_shader_cache_add(ScarabShaderCacheWriter* w, const uint8_t key[SCARAB_SHADER_KEY_BYTES],
                            uint8_t status, uint8_t code, uint8_t stage,
                            const void* blob, size_t blob_size);
unsigned scarab_shader_cache_writer_count(const ScarabShaderCacheWriter* w);
int scarab_shader_cache_commit(ScarabShaderCacheWriter* w, char* diag, size_t diag_cap);
void scarab_shader_cache_writer_abort(ScarabShaderCacheWriter* w);

#ifdef __cplusplus
}
#endif
