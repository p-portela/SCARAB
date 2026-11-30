// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_warmup.h -- the first-boot pass
// ===========================================================================
// Walks the title's shader archive once, translates every payload it finds, and
// writes the result to the cache. Second boot: loads the cache and does no
// shader work at all.
//
// Silent by design. It reports through a callback so the caller owns the
// console; nothing here prints, and nothing here can stop a boot -- an
// incomplete warm-up returns non-zero and leaves whatever cache was already
// there in place.

#pragma once
#include <stddef.h>
#include <stdint.h>

#include "shader_bridge.h"
#include "shader_cache.h"
#include "shader_library.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCARAB_STAGE_SLOTS  (SCARAB_SHADER_STAGE_RAY + 1)
#define SCARAB_CODE_SLOTS   16

typedef struct ScarabWarmupProgress {
    unsigned done;
    unsigned total;
    unsigned translated;
    unsigned refused;
    unsigned duplicates;
    unsigned by_stage[SCARAB_STAGE_SLOTS];
    double seconds;
} ScarabWarmupProgress;

typedef void (*ScarabWarmupProgressFn)(void* user, const ScarabWarmupProgress* p, int final);

typedef struct ScarabWarmupResult {
    int cache_hit;              // 1 = an existing cache was loaded, nothing translated
    unsigned cache_entries;
    ScarabLibraryStats library;
    unsigned translated;
    unsigned refused;
    unsigned duplicates;
    unsigned by_stage[SCARAB_STAGE_SLOTS];
    unsigned by_code[SCARAB_CODE_SLOTS];   // translate() return codes when refused
    double seconds;
    char note[160];             // why the cache was rebuilt, or not written
} ScarabWarmupResult;

// 0 = a usable cache exists now (loaded or freshly written).
// 1 = warm-up could not finish; the boot continues on the cold path.
// 2 = the archive is unusable; nothing was attempted.
int scarab_shader_warmup(const wchar_t* archive, const wchar_t* cache_path,
                         ScarabWarmupProgressFn progress, void* user,
                         ScarabWarmupResult* out);

#ifdef __cplusplus
}
#endif
