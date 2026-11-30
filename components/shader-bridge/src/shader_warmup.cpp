// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_warmup.cpp -- see include/shader_warmup.h
// ============================================================================

#include "shader_warmup.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

struct Ctx {
    ScarabShaderCacheWriter* writer = nullptr;
    FILE* names = nullptr;                 // the human-readable sidecar
    ScarabWarmupResult* out = nullptr;
    ScarabWarmupProgress* prog = nullptr;
    ScarabWarmupProgressFn report = nullptr;
    void* user = nullptr;
    unsigned total = 0;
    LONGLONG start = 0;
    ULONGLONG last_report = 0;
    bool writer_failed = false;
};

double seconds_since(LONGLONG start) {
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const LONGLONG ticks = now.QuadPart - start;
    return freq.QuadPart ? (double)ticks / (double)freq.QuadPart : 0.0;
}

void flush_progress(Ctx& c, int final) {
    if (!c.report || !c.prog) return;
    c.prog->done = c.out->library.payloads + c.out->library.bad_records;
    c.prog->total = c.total;
    c.prog->translated = c.out->translated;
    c.prog->refused = c.out->refused;
    c.prog->duplicates = c.out->duplicates;
    std::memcpy(c.prog->by_stage, c.out->by_stage, sizeof(c.prog->by_stage));
    c.report(c.user, c.prog, final);
}

void write_name_line(Ctx& c, const char* name, const uint8_t key[SCARAB_SHADER_KEY_BYTES],
                     uint8_t stage) {
    if (!c.names) return;
    char hex[2 * SCARAB_SHADER_KEY_BYTES + 1];
    for (size_t i = 0; i < SCARAB_SHADER_KEY_BYTES; ++i)
        std::snprintf(hex + 2 * i, 3, "%02x", key[i]);
    std::fprintf(c.names, "%s %s %s\n", hex, scarab_shader_stage_name((XtlShaderStage)stage), name);
}

int visit(void* user, const char* name, const uint8_t key[SCARAB_SHADER_KEY_BYTES],
          const void* container, size_t container_size,
          const void* fssm, size_t fssm_size) {
    Ctx& c = *(Ctx*)user;
    ScarabWarmupResult& r = *c.out;

    const XtlShaderStage stage = scarab_shader_stage_of(fssm, fssm_size);
    void* blob = nullptr;
    size_t blob_size = 0;
    char diagnostic[256] = {0};
    // The container, not the payload: the emitter needs the signature, and the
    // seam unwraps the payload itself.
    const int rc = scarab_shader_translate(container, container_size, stage, nullptr, 0,
                                          &blob, &blob_size, diagnostic, sizeof(diagnostic));

    const uint8_t status = rc == 0 ? SCARAB_SHADER_TRANSLATED : SCARAB_SHADER_REFUSED;
    const uint8_t code = (uint8_t)(rc < 0 ? 15 : (rc > 15 ? 15 : rc));
    const int added = scarab_shader_cache_add(c.writer, key, status, code, (uint8_t)stage,
                                              rc == 0 ? blob : nullptr, blob_size);
    std::free(blob);   // translate() hands ownership to the caller

    if (added == 0) write_name_line(c, name, key, (uint8_t)stage);
    if (added < 0) {
        // Not fatal: the pass stops adding, the run is reported, the boot goes on.
        c.writer_failed = true;
        return 1;
    }
    if (added == 1) {
        ++r.duplicates;
    } else if (rc == 0) {
        ++r.translated;
        if (stage < SCARAB_STAGE_SLOTS) ++r.by_stage[stage];
    } else {
        ++r.refused;
        ++r.by_code[code];
        if (stage < SCARAB_STAGE_SLOTS) ++r.by_stage[stage];
    }

    const ULONGLONG now = GetTickCount64();
    if (c.report && (now - c.last_report >= 1000 ||
                     (r.library.payloads % 512) == 0)) {
        c.last_report = now;
        c.prog->seconds = seconds_since(c.start);
        flush_progress(c, 0);
    }
    return 0;
}

}  // namespace

extern "C" int scarab_shader_warmup(const wchar_t* archive, const wchar_t* cache_path,
                                    ScarabWarmupProgressFn progress, void* user,
                                    ScarabWarmupResult* out) {
    if (!archive || !cache_path || !out) return 2;
    std::memset(out, 0, sizeof(*out));

    LARGE_INTEGER start{};
    QueryPerformanceCounter(&start);

    // An existing cache is the whole point of the second boot.
    char diag[256] = {0};
    ScarabShaderCache* cache = scarab_shader_cache_open(cache_path, diag, sizeof(diag));
    if (cache) {
        out->cache_hit = 1;
        out->cache_entries = scarab_shader_cache_count(cache);
        out->seconds = seconds_since(start.QuadPart);
        scarab_shader_cache_close(cache);
        return 0;
    }
    if (diag[0] && std::strcmp(diag, "absent") != 0) {
        // Corrupt or stale is rebuilt, never served and never fatal.
        std::snprintf(out->note, sizeof(out->note), "cache %s, rebuilding", diag);
    }

    unsigned total = 0;
    if (scarab_shader_library_count(archive, &total, diag, sizeof(diag)) != 0) {
        std::snprintf(out->note, sizeof(out->note), "%s", diag);
        return 2;
    }

    Ctx ctx;
    ctx.out = out;
    ctx.total = total;
    ctx.report = progress;
    ctx.user = user;
    ScarabWarmupProgress prog{};
    ctx.prog = &prog;
    ctx.start = start.QuadPart;
    ctx.last_report = GetTickCount64();

    ctx.writer = scarab_shader_cache_writer_open(cache_path, diag, sizeof(diag));
    if (!ctx.writer) {
        std::snprintf(out->note, sizeof(out->note), "cannot write the cache: %s", diag);
        return 1;
    }

    // The sidecar is a convenience, not the cache: a name that cannot be written
    // costs the listing, never the warm-up.
    std::wstring names_path = std::wstring(cache_path) + L".txt";
    ctx.names = _wfopen(names_path.c_str(), L"wb");

    const int walk = scarab_shader_library_walk(archive, visit, &ctx, &out->library,
                                                diag, sizeof(diag));
    out->seconds = seconds_since(start.QuadPart);
    if (ctx.names) { std::fclose(ctx.names); ctx.names = nullptr; }
    if (walk != 0) {
        std::snprintf(out->note, sizeof(out->note), "%s", diag);
        scarab_shader_cache_writer_abort(ctx.writer);
        return 2;
    }
    if (ctx.writer_failed) {
        std::snprintf(out->note, sizeof(out->note), "cache write failed part-way in");
        scarab_shader_cache_writer_abort(ctx.writer);
        return 1;
    }

    if (scarab_shader_cache_commit(ctx.writer, diag, sizeof(diag)) != 0) {
        std::snprintf(out->note, sizeof(out->note), "%s", diag);
        return 1;
    }
    out->cache_entries = out->translated + out->refused;

    prog.seconds = out->seconds;
    flush_progress(ctx, 1);
    return 0;
}
