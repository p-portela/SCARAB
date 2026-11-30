// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_library.h -- read a title's shader archive at boot
// ===========================================================================
// The console shader library ships as one RPF9 file of plaintext records
// (docs/shader-library.md). Warm-up needs to know what is in it *before* the
// title asks for anything, so it reads that file the same way
// components/shader-bridge/extract_shaders.py does -- name scan, raw deflate,
// DXBC chunk table, XBCH -> zlib -> FSSM -- and hands each payload to a visitor.
//
// This is the one part of the layer that links zlib (third_party/zlib). It is
// not linked into the bridge DLL: at runtime the cache is what speaks.

#pragma once
#include <stddef.h>
#include <stdint.h>

#include "shader_cache.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ScarabLibraryStats {
    unsigned name_hits;      // name records the scan found (the progress total)
    unsigned containers;     // records that inflated to a readable DXBC container
    unsigned payloads;       // FSSM payloads handed to the visitor
    unsigned bad_records;    // inflated, but not a readable container / FSSM
} ScarabLibraryStats;

// Return non-zero to stop the walk (the visitor's value is passed back).
typedef int (*ScarabShaderVisitor)(void* user, const char* name,
                                   const uint8_t key[SCARAB_SHADER_KEY_BYTES],
                                   const void* fssm, size_t fssm_size);

// Name records only, nothing decompressed: the denominator for a progress line,
// so the first boot prints "512 / 26503" instead of a guessed total.
int scarab_shader_library_count(const wchar_t* archive, unsigned* out,
                                char* diag, size_t diag_cap);

// 0 on success; 1 cannot open/read; 2 not an RPF9 archive. A single record that
// will not decompress is counted in `bad_records` and skipped -- this runs while
// a game boots, so one bad shader must not be able to stop it.
int scarab_shader_library_walk(const wchar_t* archive, ScarabShaderVisitor visit, void* user,
                               ScarabLibraryStats* stats, char* diag, size_t diag_cap);

#ifdef __cplusplus
}
#endif
