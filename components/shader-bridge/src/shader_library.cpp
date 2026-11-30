// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_library.cpp -- see include/shader_library.h
// ============================================================================
// A port of components/shader-bridge/extract_shaders.py and fssm_lib.py, kept
// deliberately close to them: the Python is what verified the format over the
// whole 411 MB archive (26,503 records, 25,889 distinct payloads), and a port
// that "improves" the walk is a port whose counts no longer agree with the
// documented ones. Same bounds checks, same 1 MB compressed cap, same 64 MB
// FSSM cap.
//
// The archive is mapped, not read: 411 MB of copy would be a second resident
// copy of a file the OS already has paged.

#include "shader_library.h"

#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr size_t kDescOffset = 18;        // deflate stream starts this far past the name
constexpr size_t kMaxCompressed = 1u << 20;
constexpr size_t kMaxContainer = 16u << 20;
constexpr size_t kMaxFssm = 64u << 20;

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

bool is_ident(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_alpha(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

struct Mapping {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE view = nullptr;
    const uint8_t* p = nullptr;
    uint64_t size = 0;

    ~Mapping() {
        if (p) UnmapViewOfFile(p);
        if (view) CloseHandle(view);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

bool map_archive(const wchar_t* path, Mapping& m, char* diag, size_t cap) {
    m.file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m.file == INVALID_HANDLE_VALUE) {
        set_diag(diag, cap, "cannot open %ls (error %lu)", path, (unsigned long)GetLastError());
        return false;
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(m.file, &li) || li.QuadPart < 64) {
        set_diag(diag, cap, "%ls is too small to be an RPF9 archive", path);
        return false;
    }
    m.size = (uint64_t)li.QuadPart;
    m.view = CreateFileMappingW(m.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m.view) {
        set_diag(diag, cap, "cannot map %ls (error %lu)", path, (unsigned long)GetLastError());
        return false;
    }
    m.p = (const uint8_t*)MapViewOfFile(m.view, FILE_MAP_READ, 0, 0, 0);
    if (!m.p) {
        set_diag(diag, cap, "cannot view %ls (error %lu)", path, (unsigned long)GetLastError());
        return false;
    }
    if (std::memcmp(m.p, "RPF9", 4) != 0) {   // on disk the magic reads '9FPR'
        if (std::memcmp(m.p, "9FPR", 4) != 0) {
            set_diag(diag, cap, "%ls is not an RPF9 archive (magic %02x%02x%02x%02x)",
                     path, m.p[0], m.p[1], m.p[2], m.p[3]);
            return false;
        }
    }
    return true;
}

// One deflate stream, `avail` bytes in, at most `max_out` bytes out.
bool inflate_stream(const uint8_t* src, size_t avail, size_t max_out, int window_bits,
                    std::vector<uint8_t>& out) {
    z_stream z{};
    if (inflateInit2(&z, window_bits) != Z_OK) return false;
    out.assign(std::min<size_t>(64 * 1024, max_out), 0);
    z.next_in = const_cast<Bytef*>(src);
    z.avail_in = (uInt)avail;

    size_t produced = 0;
    int rc = Z_OK;
    while (rc == Z_OK) {
        if (produced == out.size()) {
            if (out.size() >= max_out) { inflateEnd(&z); return false; }
            out.resize(std::min(out.size() * 2, max_out));
        }
        z.next_out = out.data() + produced;
        z.avail_out = (uInt)(out.size() - produced);
        const uInt in_before = z.avail_in;
        rc = inflate(&z, Z_NO_FLUSH);
        produced = out.size() - z.avail_out;
        if (rc == Z_OK && z.avail_in == in_before && z.avail_out != 0) {
            inflateEnd(&z);      // no progress and no stream end: truncated input
            return false;
        }
    }
    inflateEnd(&z);
    if (rc != Z_STREAM_END) return false;
    out.resize(produced);
    return true;
}

struct Chunk {
    const uint8_t* data;
    uint32_t size;
};

// The outer DXBC container: chunk count at 0x1C, offsets from 0x20. Bounds
// checked exactly as fssm_lib.dxbc_chunks() does, because these bytes come out
// of a game file and a truncated record is a normal event.
bool find_chunk(const uint8_t* b, size_t n, const char* fourcc, Chunk& out) {
    if (n < 32 || std::memcmp(b, "DXBC", 4) != 0) return false;
    const uint32_t count = rd_u32(b + 28);
    if (count == 0 || 32 + (size_t)count * 4 > n) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t off = rd_u32(b + 32 + i * 4);
        if ((size_t)off + 8 > n) return false;
        if (std::memcmp(b + off, fourcc, 4) != 0) continue;
        const uint32_t sz = rd_u32(b + off + 4);
        if ((size_t)off + 8 + sz > n) return false;
        out.data = b + off + 8;
        out.size = sz;
        return true;
    }
    return false;
}

// DXBC container -> DXIL part -> 'XBCH' -> zlib -> FSSM. Mirrors
// fssm_lib.fssm_from_dxbc(), including the declared-size cross-check.
bool fssm_from_container(const uint8_t* b, size_t n, std::vector<uint8_t>& fssm) {
    Chunk dxil;
    if (!find_chunk(b, n, "DXIL", dxil)) return false;
    const uint8_t* body = dxil.data;
    const size_t blen = dxil.size;
    if (blen < 24) return false;

    size_t at = (size_t)-1;
    for (size_t i = 0; i + 4 <= blen; i += 4) {
        if (std::memcmp(body + i, "XBCH", 4) == 0) { at = i; break; }
    }
    if (at == (size_t)-1 || at + 24 > blen) return false;

    const uint32_t csize = rd_u32(body + at + 8);
    const uint32_t usize = rd_u32(body + at + 16);
    if ((size_t)at + 24 + csize > blen) return false;
    const size_t cap = (usize > 0 && usize <= kMaxFssm) ? usize : kMaxFssm;
    if (!inflate_stream(body + at + 24, csize, cap + 64, MAX_WBITS, fssm)) return false;
    if (usize && fssm.size() != usize) return false;
    return fssm.size() >= 4 && std::memcmp(fssm.data(), "FSSM", 4) == 0;
}

// One pass over the mapped archive. `visit` may be null (count only).
int scan(const wchar_t* archive, ScarabShaderVisitor visit, void* user,
         ScarabLibraryStats* stats, unsigned* out_count, char* diag, size_t cap) {
    if (stats) {
        ScarabLibraryStats z{};
        *stats = z;
    }
    if (out_count) *out_count = 0;

    Mapping m;
    if (!map_archive(archive, m, diag, cap)) return 1;

    std::vector<uint8_t> container;
    std::vector<uint8_t> fssm;
    unsigned names = 0;

    // The record's name is the identifier that ends in "_Wrapped". Scanning for
    // the literal and walking back is the same match extract_shaders.py's
    // regex makes, and it costs one memchr per '_' instead of a byte-wise regex.
    for (size_t i = 0; i + 8 <= m.size;) {
        const void* hit = std::memchr(m.p + i, '_', m.size - i - 8);
        if (!hit) break;
        const size_t u = (size_t)((const uint8_t*)hit - m.p);
        i = u + 1;
        if (std::memcmp(m.p + u, "_Wrapped", 8) != 0) continue;

        size_t start = u;
        while (start > 0 && is_ident(m.p[start - 1])) --start;

        // Same leftmost match as extract_shaders.py's regex: the earliest start
        // that fits 6..91 characters and begins with a letter. The walk-back can
        // land on the record's length prefix, which is itself a digit for names
        // of 47..56, 64..89 or 96..121 characters -- skipped here, and kept when
        // it is a letter, exactly as the Python does.
        size_t begin = (size_t)-1;
        if (u >= 6) {
            size_t p = start;
            if (u - p > 91) p = u - 91;
            while (p < u && !is_alpha(m.p[p])) ++p;
            if (u - p >= 6) begin = p;
        }
        if (begin == (size_t)-1) continue;
        const size_t len = u - begin + 8;   // the name includes "_Wrapped"
        const size_t end = u + 8;                       // one past the name
        ++names;
        if (!visit) continue;

        if (end + kDescOffset >= m.size) { if (stats) ++stats->bad_records; continue; }
        const size_t avail = std::min(kMaxCompressed, (size_t)(m.size - (end + kDescOffset)));
        if (!inflate_stream(m.p + end + kDescOffset, avail, kMaxContainer, -MAX_WBITS, container) ||
            container.size() < 4 || std::memcmp(container.data(), "DXBC", 4) != 0) {
            if (stats) ++stats->bad_records;
            continue;
        }
        if (stats) ++stats->containers;
        if (!fssm_from_container(container.data(), container.size(), fssm)) {
            if (stats) ++stats->bad_records;
            continue;
        }

        char name[128];
        const size_t copy = len < sizeof(name) - 1 ? len : sizeof(name) - 1;
        std::memcpy(name, m.p + begin, copy);
        name[copy] = '\0';

        uint8_t key[SCARAB_SHADER_KEY_BYTES];
        scarab_shader_key(fssm.data(), fssm.size(), key);
        if (stats) ++stats->payloads;
        if (visit(user, name, key, container.data(), container.size(),
                  fssm.data(), fssm.size()) != 0) break;
    }

    if (out_count) *out_count = names;
    if (stats) stats->name_hits = names;
    if (diag && cap) diag[0] = '\0';
    return 0;
}

}  // namespace

extern "C" int scarab_shader_fssm_from_container(const void* container, size_t size,
                                                 void* out, size_t capacity,
                                                 size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!container || size < 32) return 1;
    std::vector<uint8_t> fssm;
    if (!fssm_from_container((const uint8_t*)container, size, fssm)) return 1;
    if (out_len) *out_len = fssm.size();
    if (!out || capacity < fssm.size()) return 2;
    std::memcpy(out, fssm.data(), fssm.size());
    return 0;
}

extern "C" int scarab_shader_library_count(const wchar_t* archive, unsigned* out,
                                           char* diag, size_t cap) {
    if (!archive || !out) return 1;
    return scan(archive, nullptr, nullptr, nullptr, out, diag, cap);
}

extern "C" int scarab_shader_library_walk(const wchar_t* archive, ScarabShaderVisitor visit,
                                          void* user, ScarabLibraryStats* stats,
                                          char* diag, size_t cap) {
    if (!archive || !visit) return 1;
    return scan(archive, visit, user, stats, nullptr, diag, cap);
}
