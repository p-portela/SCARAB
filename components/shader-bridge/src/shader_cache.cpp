// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_cache.cpp -- see include/shader_cache.h
// ============================================================================
// File layout (all little-endian, no padding beyond the 32-byte entry struct):
//
//   0  u32 magic 'SCSH'     4  u32 version
//   8  u32 entry_count     12  u32 table_offset
//   16 ... blob bytes ...  table_offset: entry_count * 32-byte entries
//
// Blobs first, table last, because the warm-up pass streams a translation into
// the file the moment it gets one and only learns where the table sits at the
// end. The header is patched last for the same reason.

#include "shader_cache.h"
#include "scarab_build_info.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

// The translator's identity, baked from the translator's sources at build time
// (tools/gen_build_info.py). This replaces the hand-bumped number it used to be,
// and with it the "forgetting to bump is silent" shortcut that came with it: a
// change to any source that decides what the translator emits moves this value,
// so an old cache is refused by name instead of serving the refusals of a
// translator that has since learned something. The entry layout is covered for
// the same reason -- it lives in these sources.
constexpr uint32_t kCacheVersion = (uint32_t)SCARAB_TRANSLATOR_HASH;
constexpr uint32_t kMagic = 0x48534353u;  // 'SCSH'
constexpr size_t kHeaderBytes = 16;
constexpr size_t kEntryBytes = 32;
constexpr uint32_t kMaxEntries = 1u << 22;   // 4M: far past the 25,889 in the library

static_assert(sizeof(ScarabShaderEntry) == kEntryBytes, "the on-disk table is this struct");

void set_diag(char* diag, size_t cap, const char* fmt, ...) {
    if (!diag || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(diag, cap, fmt, ap);
    va_end(ap);
}

uint32_t rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void wr_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int key_cmp(const void* a, const void* b) {
    return std::memcmp(a, b, SCARAB_SHADER_KEY_BYTES);
}

bool read_at(HANDLE h, uint64_t offset, void* out, size_t bytes) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)(offset & 0xFFFFFFFFu);
    ov.OffsetHigh = (DWORD)(offset >> 32);
    DWORD got = 0;
    // A synchronous handle plus an OVERLAPPED offset: no shared file position,
    // so two upload threads can read blobs at the same time.
    if (!ReadFile(h, out, (DWORD)bytes, &got, &ov)) return false;
    return got == bytes;
}

uint64_t hash_key(const uint8_t key[SCARAB_SHADER_KEY_BYTES]) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < SCARAB_SHADER_KEY_BYTES; ++i) {
        h ^= key[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

}  // namespace

// ------------------------------- key ---------------------------------------
void scarab_shader_key(const void* data, size_t size, uint8_t out[SCARAB_SHADER_KEY_BYTES]) {
    const uint8_t* p = (const uint8_t*)data;
    uint64_t a = 0xCBF29CE484222325ull;
    uint64_t b = 0x84222325CBF29CE4ull ^ (uint64_t)size;
    for (size_t i = 0; i < size; ++i) {
        a = (a ^ p[i]) * 0x100000001B3ull;
        b = (b ^ (uint8_t)(p[i] + (uint8_t)i)) * 0x100000001B3ull;
    }
    // The length goes in too: a prefix of a payload must not share its key.
    a ^= (uint64_t)size * 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < 8; ++i) out[i] = (uint8_t)(a >> (8 * i));
    for (size_t i = 0; i < 8; ++i) out[8 + i] = (uint8_t)(b >> (8 * i));
}

// ------------------------------- reader ------------------------------------
struct ScarabShaderCache {
    HANDLE file = INVALID_HANDLE_VALUE;
    ScarabShaderEntry* entries = nullptr;
    unsigned count = 0;
};

ScarabShaderCache* scarab_shader_cache_open(const wchar_t* path, char* diag, size_t cap) {
    if (!path || !path[0]) { set_diag(diag, cap, "no cache path"); return nullptr; }

    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) set_diag(diag, cap, "absent");
        else set_diag(diag, cap, "cannot open (error %lu)", (unsigned long)e);
        return nullptr;
    }

    auto refuse = [&](const char* why) -> ScarabShaderCache* {
        set_diag(diag, cap, "corrupt: %s", why);
        CloseHandle(h);
        return nullptr;
    };

    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li)) return refuse("cannot size the file");
    const uint64_t size = (uint64_t)li.QuadPart;

    uint8_t header[kHeaderBytes];
    if (size < kHeaderBytes) return refuse("shorter than its header");
    if (!read_at(h, 0, header, sizeof(header))) return refuse("header read failed");
    if (rd_u32(header) != kMagic) return refuse("wrong magic");
    const uint32_t version = rd_u32(header + 4);
    const uint32_t count = rd_u32(header + 8);
    const uint64_t table = rd_u32(header + 12);
    if (version != kCacheVersion) {
        set_diag(diag, cap, "stale: version %u, this build writes %u", version, kCacheVersion);
        CloseHandle(h);
        return nullptr;
    }
    if (count > kMaxEntries) return refuse("entry count is not credible");
    if (table < kHeaderBytes || table + (uint64_t)count * kEntryBytes > size)
        return refuse("entry table runs past the file");

    ScarabShaderCache* c = new (std::nothrow) ScarabShaderCache();
    if (!c) return refuse("out of memory");
    c->entries = (ScarabShaderEntry*)malloc((size_t)count * kEntryBytes + 1);
    if (!c->entries) { delete c; return refuse("out of memory"); }
    if (count && !read_at(h, table, c->entries, (size_t)count * kEntryBytes)) {
        free(c->entries);
        delete c;
        return refuse("entry table read failed");
    }
    for (uint32_t i = 0; i < count; ++i) {
        const ScarabShaderEntry& e = c->entries[i];
        if (e.status != SCARAB_SHADER_TRANSLATED && e.status != SCARAB_SHADER_REFUSED) {
            free(c->entries); delete c; return refuse("an entry has an unknown status");
        }
        if (e.blob_offset + e.blob_size > table) {
            free(c->entries); delete c; return refuse("an entry points past the blob region");
        }
        if (e.status == SCARAB_SHADER_TRANSLATED && e.blob_size == 0) {
            free(c->entries); delete c; return refuse("a translated entry has no blob");
        }
    }
    if (count) qsort(c->entries, count, kEntryBytes, key_cmp);
    c->file = h;
    c->count = count;
    if (diag && cap) diag[0] = '\0';
    return c;
}

void scarab_shader_cache_close(ScarabShaderCache* c) {
    if (!c) return;
    if (c->file != INVALID_HANDLE_VALUE) CloseHandle(c->file);
    free(c->entries);
    delete c;
}

unsigned scarab_shader_cache_count(const ScarabShaderCache* c) { return c ? c->count : 0; }

const ScarabShaderEntry* scarab_shader_cache_find(const ScarabShaderCache* c,
                                                  const uint8_t key[SCARAB_SHADER_KEY_BYTES]) {
    if (!c || !c->count || !key) return nullptr;
    const void* hit = bsearch(key, c->entries, c->count, kEntryBytes, key_cmp);
    return (const ScarabShaderEntry*)hit;
}

int scarab_shader_cache_read(const ScarabShaderCache* c, const ScarabShaderEntry* e,
                             void* out, size_t capacity) {
    if (!c || !e || !out) return 1;
    if (e->status != SCARAB_SHADER_TRANSLATED) return 2;
    if (e->blob_size > capacity) return 3;
    return read_at(c->file, e->blob_offset, out, e->blob_size) ? 0 : 4;
}

// ------------------------------- writer ------------------------------------
struct ScarabShaderCacheWriter {
    FILE* f = nullptr;
    std::wstring tmp;
    std::wstring path;
    std::vector<ScarabShaderEntry> entries;
    std::vector<uint32_t> seen;      // open addressing over entries[idx] + 1
    uint64_t pos = kHeaderBytes;
};

ScarabShaderCacheWriter* scarab_shader_cache_writer_open(const wchar_t* path,
                                                         char* diag, size_t cap) {
    if (!path || !path[0]) { set_diag(diag, cap, "no cache path"); return nullptr; }
    ScarabShaderCacheWriter* w = new (std::nothrow) ScarabShaderCacheWriter();
    if (!w) { set_diag(diag, cap, "out of memory"); return nullptr; }
    w->path = path;
    w->tmp = std::wstring(path) + L".tmp";
    w->f = _wfopen(w->tmp.c_str(), L"wb");
    if (!w->f) {
        set_diag(diag, cap, "cannot create %ls (error %lu)", w->tmp.c_str(),
                 (unsigned long)GetLastError());
        delete w;
        return nullptr;
    }
    uint8_t header[kHeaderBytes] = {0};
    wr_u32(header, kMagic);
    wr_u32(header + 4, kCacheVersion);
    if (fwrite(header, 1, sizeof(header), w->f) != sizeof(header)) {
        set_diag(diag, cap, "write failed");
        fclose(w->f);
        _wremove(w->tmp.c_str());
        delete w;
        return nullptr;
    }
    if (diag && cap) diag[0] = '\0';
    return w;
}

unsigned scarab_shader_cache_writer_count(const ScarabShaderCacheWriter* w) {
    return w ? (unsigned)w->entries.size() : 0;
}

int scarab_shader_cache_add(ScarabShaderCacheWriter* w, const uint8_t key[SCARAB_SHADER_KEY_BYTES],
                            uint8_t status, uint8_t code, uint8_t stage,
                            const void* blob, size_t blob_size) {
    if (!w || !w->f || !key) return -1;
    if (status == SCARAB_SHADER_TRANSLATED && (!blob || !blob_size)) return -2;

    if (w->seen.empty()) w->seen.assign(1u << 18, 0);   // 25k keys: ~10% load
    uint64_t slot = hash_key(key) & (w->seen.size() - 1);
    for (;;) {
        uint32_t at = w->seen[slot];
        if (!at) break;
        if (std::memcmp(w->entries[at - 1].key, key, SCARAB_SHADER_KEY_BYTES) == 0) return 1;
        slot = (slot + 1) & (w->seen.size() - 1);
    }

    ScarabShaderEntry e{};
    std::memcpy(e.key, key, SCARAB_SHADER_KEY_BYTES);
    e.status = status;
    e.code = code;
    e.stage = stage;
    e.blob_offset = w->pos;
    e.blob_size = (uint32_t)blob_size;
    if (blob_size) {
        if (fwrite(blob, 1, blob_size, w->f) != blob_size) return -3;
        w->pos += blob_size;
    }
    w->entries.push_back(e);
    w->seen[slot] = (uint32_t)w->entries.size();
    return 0;
}

int scarab_shader_cache_commit(ScarabShaderCacheWriter* w, char* diag, size_t cap) {
    if (!w || !w->f) { set_diag(diag, cap, "no writer"); return 1; }
    const uint32_t count = (uint32_t)w->entries.size();
    const uint64_t table = w->pos;
    if (count && fwrite(w->entries.data(), kEntryBytes, count, w->f) != count) {
        set_diag(diag, cap, "entry table write failed");
        scarab_shader_cache_writer_abort(w);
        return 2;
    }
    uint8_t header[kHeaderBytes] = {0};
    wr_u32(header, kMagic);
    wr_u32(header + 4, kCacheVersion);
    wr_u32(header + 8, count);
    wr_u32(header + 12, (uint32_t)table);
    bool ok = fflush(w->f) == 0 && fseek(w->f, 0, SEEK_SET) == 0 &&
              fwrite(header, 1, sizeof(header), w->f) == sizeof(header);
    ok = (fclose(w->f) == 0) && ok;
    w->f = nullptr;
    if (!ok) {
        set_diag(diag, cap, "cache write failed (disk full?)");
        _wremove(w->tmp.c_str());
        delete w;
        return 3;
    }
    if (!MoveFileExW(w->tmp.c_str(), w->path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        set_diag(diag, cap, "cannot publish %ls (error %lu)", w->path.c_str(),
                 (unsigned long)GetLastError());
        _wremove(w->tmp.c_str());
        delete w;
        return 4;
    }
    if (diag && cap) diag[0] = '\0';
    delete w;
    return 0;
}

void scarab_shader_cache_writer_abort(ScarabShaderCacheWriter* w) {
    if (!w) return;
    if (w->f) fclose(w->f);
    _wremove(w->tmp.c_str());
    delete w;
}
