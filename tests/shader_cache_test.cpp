// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_cache_test.cpp -- gate G15: the shader warm-up pass and its cache
// ============================================================================
// No game data, no GPU. The archive is built in this process with the vendored
// deflate, in the framing docs/shader-library.md records, so the gate exercises
// the real reader rather than a stand-in:
//
//   [u8 strlen+1][name][0x00][0x32][sizes][raw deflate of a DXBC container]
//   the container carries 'DXIL' -> 'XBCH' -> zlib -> 'FSSM'
//
// What it asserts, in order:
//   1. the walk finds every record, and the same payload twice yields one key;
//   2. a warm pass writes a cache, counts the duplicate, and a second pass is a
//      cache hit;
//   3. scarab_shader_translate answers *from the cache* -- proved by seeding a
//      refusal code the fresh path never returns;
//   4. a truncated, mis-magicked or stale cache is refused with a named reason,
//      never treated as empty -- and the version it carries is the translator's
//      build-time identity, so a cache from a different translator goes stale
//      by construction rather than by someone remembering to bump a number;
//   5. the content key is stable and changes with the payload;
//   6. progress counts only ever move forward and end at the total.

#include <windows.h>
#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "scarab_build_info.h"
#include "shader_bridge.h"
#include "shader_cache.h"
#include "shader_library.h"
#include "shader_warmup.h"

static int g_failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %-62s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

// ----------------------------- byte helpers --------------------------------
static void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
    b[at + 0] = (uint8_t)v;
    b[at + 1] = (uint8_t)(v >> 8);
    b[at + 2] = (uint8_t)(v >> 16);
    b[at + 3] = (uint8_t)(v >> 24);
}

static void put64(std::vector<uint8_t>& b, size_t at, uint64_t v) {
    put32(b, at, (uint32_t)v);
    put32(b, at + 4, (uint32_t)(v >> 32));
}

static void append32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)v);
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 24));
}

static void append(std::vector<uint8_t>& b, const char* s, size_t n) {
    b.insert(b.end(), s, s + n);
}

static uint32_t get32(const std::vector<uint8_t>& b, size_t at) {
    return (uint32_t)b[at] | ((uint32_t)b[at + 1] << 8) | ((uint32_t)b[at + 2] << 16) |
           ((uint32_t)b[at + 3] << 24);
}

static std::vector<uint8_t> read_all(const std::wstring& path) {
    std::vector<uint8_t> b;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) b.insert(b.end(), buf, buf + n);
    fclose(f);
    return b;
}

static std::vector<uint8_t> zlib_compress(const std::vector<uint8_t>& in) {
    uLongf out_len = compressBound((uLong)in.size());
    std::vector<uint8_t> out(out_len);
    if (compress2(out.data(), &out_len, in.data(), (uLong)in.size(), 6) != Z_OK) return {};
    out.resize(out_len);
    return out;
}

static std::vector<uint8_t> raw_deflate(const std::vector<uint8_t>& in) {
    z_stream z{};
    if (deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
    std::vector<uint8_t> out(deflateBound(&z, (uLong)in.size()));
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = (uInt)in.size();
    z.next_out = out.data();
    z.avail_out = (uInt)out.size();
    const int rc = deflate(&z, Z_FINISH);
    const size_t produced = out.size() - z.avail_out;
    deflateEnd(&z);
    if (rc != Z_STREAM_END) return {};
    out.resize(produced);
    return out;
}

// --------------------------- synthetic payloads -----------------------------
// A minimal FSSM the real unwrap/stage/tail code accepts: header, code span
// (s_endpgm + s_code_end pad), then the tail with the name record.
static std::vector<uint8_t> make_fssm(const char* name) {
    const size_t code_off = 0x100;
    const size_t code_words = 4;
    const size_t code_end = code_off + 0x10 + code_words * 4;
    const size_t name_len = std::strlen(name);

    std::vector<uint8_t> b(code_end + 64, 0);
    std::memcpy(b.data(), "FSSM", 4);
    put32(b, 4, 0x101);
    put64(b, 0xC0, code_off);
    put64(b, 0xC8, code_words * 4);
    put64(b, 0xE8, code_end);
    put32(b, code_off + 0x10, 0xBF810000u);        // s_endpgm
    put32(b, code_off + 0x14, 0xBF9F0000u);        // s_code_end padding
    put32(b, code_off + 0x18, 0xBF9F0000u);
    put32(b, code_off + 0x1C, 0xBF9F0000u);

    size_t at = code_end;
    put32(b, at, 0xBF9F0000u);                     // tail padding the reader strips
    at += 4;
    put32(b, at, 0xBF9F0000u);
    at += 4;
    put32(b, at, 0xFFFFFFFFu);                     // name record marker
    put32(b, at + 4, 0);
    b[at + 8] = 0;
    b[at + 9] = 0;
    b[at + 10] = (uint8_t)name_len;
    b[at + 11] = (uint8_t)(name_len >> 8);
    std::memcpy(b.data() + at + 12, name, name_len);
    b.resize(at + 12 + name_len);
    return b;
}

// FSSM -> the DXBC-shaped container a record's deflate stream holds.
static std::vector<uint8_t> make_container(const std::vector<uint8_t>& fssm, uint32_t hash_tag) {
    const std::vector<uint8_t> packed = zlib_compress(fssm);

    std::vector<uint8_t> dxil(24 + 24 + packed.size(), 0);
    std::memcpy(dxil.data() + 8, "DXIL", 4);
    std::memcpy(dxil.data() + 24, "XBCH", 4);
    put32(dxil, 28, 3);                            // version
    put32(dxil, 32, (uint32_t)packed.size());      // compressedSize
    put32(dxil, 36, 0);
    put32(dxil, 40, (uint32_t)fssm.size());        // uncompressedSize
    put32(dxil, 44, 0);
    std::memcpy(dxil.data() + 48, packed.data(), packed.size());

    const size_t hash_at = 40;
    const size_t dxil_at = hash_at + 8 + 20;
    std::vector<uint8_t> c(dxil_at + 8 + dxil.size(), 0);
    std::memcpy(c.data(), "DXBC", 4);
    put32(c, 24, (uint32_t)c.size());
    put32(c, 28, 2);                               // chunk count
    put32(c, 32, (uint32_t)hash_at);
    put32(c, 36, (uint32_t)dxil_at);
    std::memcpy(c.data() + hash_at, "HASH", 4);
    put32(c, hash_at + 4, 20);
    put32(c, hash_at + 8, 0);                      // flags
    put32(c, hash_at + 12, hash_tag);              // 16-byte console hash
    put32(c, hash_at + 16, 0x12345678u);
    put32(c, hash_at + 20, 0);
    std::memcpy(c.data() + dxil_at, "DXIL", 4);
    put32(c, dxil_at + 4, (uint32_t)dxil.size());
    std::memcpy(c.data() + dxil_at + 8, dxil.data(), dxil.size());
    return c;
}

struct Record {
    std::string name;
    std::vector<uint8_t> container;
};

static std::vector<uint8_t> build_archive(const std::vector<Record>& records) {
    std::vector<uint8_t> a(64, 0);
    std::memcpy(a.data(), "9FPR", 4);              // RPF9, as it sits on disk
    for (const Record& r : records) {
        a.push_back((uint8_t)(r.name.size() + 1));
        append(a, r.name.data(), r.name.size());
        a.push_back(0x00);
        a.push_back(0x32);
        const std::vector<uint8_t> deflated = raw_deflate(r.container);
        for (int i = 0; i < 3; ++i) append32(a, (uint32_t)deflated.size());
        append32(a, (uint32_t)r.container.size());
        a.insert(a.end(), deflated.begin(), deflated.end());
    }
    return a;
}

// ------------------------------- temp files --------------------------------
static std::wstring temp_file(const wchar_t* name) {
    wchar_t dir[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, dir);
    return std::wstring(dir) + name;
}

static bool write_all(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    fclose(f);
    return ok;
}

// ------------------------------- visitors ----------------------------------
struct Gathered {
    std::vector<std::string> names;
    std::vector<std::vector<uint8_t>> keys;
    unsigned bad_visits = 0;
};

static int gather(void* user, const char* name, const uint8_t key[SCARAB_SHADER_KEY_BYTES],
                  const void* container, size_t container_size,
                  const void* fssm, size_t fssm_size) {
    Gathered* g = (Gathered*)user;
    g->names.push_back(name);
    g->keys.emplace_back(key, key + SCARAB_SHADER_KEY_BYTES);
    // Both views must arrive and be non-empty: the warm-up pass translates from
    // the container, so a walker that only hands over the payload would leave the
    // emitter with no interface.
    if (!container || !container_size || !fssm || !fssm_size) g->bad_visits++;
    return 0;
}

struct ProgressLog {
    unsigned calls = 0;
    bool monotonic = true;
    unsigned last = 0;
    unsigned final_done = 0;
    unsigned final_total = 0;
};

static void on_progress(void* user, const ScarabWarmupProgress* p, int final) {
    ProgressLog* l = (ProgressLog*)user;
    ++l->calls;
    if (p->done < l->last) l->monotonic = false;
    l->last = p->done;
    if (final) {
        l->final_done = p->done;
        l->final_total = p->total;
    }
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring archive_path = temp_file(L"scarab_g15_shaders.rpf");
    const std::wstring cache_path = temp_file(L"scarab_g15_shaders.scache");
    const std::wstring cache_b = temp_file(L"scarab_g15_seeded.scache");

    const std::string name_ps = "PS_CacheTest_One_Wrapped";
    const std::string name_vs = "VS_CacheTest_Two_Wrapped";
    const std::vector<uint8_t> fssm_ps = make_fssm(name_ps.c_str());
    const std::vector<uint8_t> fssm_vs = make_fssm(name_vs.c_str());

    std::vector<Record> records = {
        {name_ps, make_container(fssm_ps, 0xAABBCCDDu)},
        {name_vs, make_container(fssm_vs, 0x11223344u)},
        {name_ps, make_container(fssm_ps, 0xAABBCCDDu)},   // same program, again
    };
    check(write_all(archive_path, build_archive(records)), "fixture archive written");

    // --- 1. the walk -------------------------------------------------------
    std::puts("walk:");
    Gathered g;
    ScarabLibraryStats stats{};
    char diag[256] = {0};
    const int walk = scarab_shader_library_walk(archive_path.c_str(), gather, &g, &stats,
                                                diag, sizeof(diag));
    check(walk == 0, "walk reports success");
    check(stats.name_hits == 3, "3 name records seen");
    check(stats.containers == 3, "3 records inflated to a DXBC container");
    check(stats.payloads == 3 && g.keys.size() == 3, "3 payloads reached the visitor");
    check(stats.bad_records == 0, "no unreadable records");
    check(g.bad_visits == 0, "every visit carried both the container and the payload");
    check(g.names.size() == 3 && g.names[0] == name_ps && g.names[1] == name_vs,
          "names come back in archive order and unmangled");
    check(g.keys[0] == g.keys[2], "the repeated payload yields the same key");
    check(g.keys[0] != g.keys[1], "a different payload yields a different key");

    unsigned counted = 0;
    check(scarab_shader_library_count(archive_path.c_str(), &counted, diag, sizeof(diag)) == 0 &&
              counted == 3,
          "the count pass agrees with the walk (progress denominator)");

    // --- 2. the warm pass and its cache ------------------------------------
    std::puts("warm:");
    ProgressLog log;
    ScarabWarmupResult r{};
    int rc = scarab_shader_warmup(archive_path.c_str(), cache_path.c_str(), on_progress, &log, &r);
    check(rc == 0, "cold pass completes");
    check(r.cache_hit == 0, "cold pass did not report a cache hit");
    check(r.translated == 0, "nothing translates yet (the decoder gap is real)");
    check(r.refused == 2, "2 distinct payloads refused");
    check(r.duplicates == 1, "the repeated payload is counted as a duplicate");
    check(r.cache_entries == 2, "2 cache entries written");
    check(log.calls >= 1 && log.monotonic, "progress counts only move forward");
    check(log.final_done == 3 && log.final_total == 3, "progress ends at the total records");

    {
        FILE* names = _wfopen((cache_path + L".txt").c_str(), L"rb");
        int lines = 0;
        char line[512];
        while (names && fgets(line, sizeof(line), names)) ++lines;
        if (names) fclose(names);
        check(lines == 2, "the sidecar names the 2 distinct payloads");
    }

    {
        // What the header carries is the translator's build-time identity, and
        // that is exactly what the stale check below compares -- so a cache from
        // a translator that has changed cannot load, without anyone remembering
        // to bump a number for it to hold.
        const std::vector<uint8_t> cache_bytes = read_all(cache_path);
        check(cache_bytes.size() >= 16 && std::memcmp(cache_bytes.data(), "SCSH", 4) == 0 &&
                  get32(cache_bytes, 4) == (uint32_t)SCARAB_TRANSLATOR_HASH,
              "the cache names the translator that wrote it (its build-time hash)");
    }

    ScarabWarmupResult r2{};
    rc = scarab_shader_warmup(archive_path.c_str(), cache_path.c_str(), nullptr, nullptr, &r2);
    check(rc == 0 && r2.cache_hit == 1, "second pass is a cache hit");
    check(r2.cache_entries == 2, "the hit reports the entries it loaded");

    // --- 3. the seam answers from the cache --------------------------------
    // The seeded cache holds a refusal code the live path cannot produce, so a
    // hit and a fresh refusal cannot be confused for one another.
    std::puts("seam:");
    uint8_t key_ps[SCARAB_SHADER_KEY_BYTES];
    scarab_shader_key(fssm_ps.data(), fssm_ps.size(), key_ps);
    ScarabShaderCacheWriter* w = scarab_shader_cache_writer_open(cache_b.c_str(), diag, sizeof(diag));
    check(w != nullptr, "seeded cache opened for writing");
    check(w && scarab_shader_cache_add(w, key_ps, SCARAB_SHADER_REFUSED, 11, SCARAB_SHADER_STAGE_PS,
                                       nullptr, 0) == 0,
          "seeded entry added");
    check(w && scarab_shader_cache_commit(w, diag, sizeof(diag)) == 0, "seeded cache committed");

    SetEnvironmentVariableW(L"SCARAB_SHADER_CACHE", cache_b.c_str());
    void* blob = nullptr;
    size_t blob_size = 12345;
    char blob_diag[512] = {0};
    const int hit = scarab_shader_translate(fssm_ps.data(), fssm_ps.size(),
                                            SCARAB_SHADER_STAGE_PS, nullptr, 0, &blob, &blob_size,
                                            blob_diag, sizeof(blob_diag));
    check(hit == 11, "translate returns the cached refusal code, not a fresh 10");
    check(blob == nullptr && blob_size == 0, "a refused entry hands back no blob");
    check(std::strcmp(blob_diag, scarab_shader_refusal_text(11)) == 0,
          "the cached refusal reads exactly like a live one");

    char live_diag[512] = {0};
    const int live = scarab_shader_translate(fssm_vs.data(), fssm_vs.size(),
                                             SCARAB_SHADER_STAGE_VS, nullptr, 0, &blob, &blob_size,
                                             live_diag, sizeof(live_diag));
    check(live == 14, "a payload absent from the cache refuses on the live path");
    check(std::strcmp(live_diag, scarab_shader_refusal_text(14)) == 0,
          "the live refusal names the interface a bare payload does not carry");

    // A caller with a small buffer gets a truncated, terminated diagnostic --
    // never an overrun, and never a silent success.
    char tight[24];
    std::memset(tight, 0x7F, sizeof(tight));
    const int tight_rc = scarab_shader_translate(fssm_vs.data(), fssm_vs.size(),
                                                 SCARAB_SHADER_STAGE_VS, nullptr, 0, &blob,
                                                 &blob_size, tight, sizeof(tight));
    check(tight_rc == 14, "a small diagnostic buffer still refuses");
    check(tight[sizeof(tight) - 1] == '\0' && std::strlen(tight) == sizeof(tight) - 1,
          "the diagnostic is truncated to the buffer and terminated");

    // --- 4. a cache that does not validate is refused, not served ----------
    std::puts("corrupt:");
    ScarabShaderCache* c = scarab_shader_cache_open(cache_path.c_str(), diag, sizeof(diag));
    check(c && scarab_shader_cache_count(c) == 2, "the warm cache loads with 2 entries");
    scarab_shader_cache_close(c);

    std::vector<uint8_t> junk(8, 0x5A);
    check(write_all(cache_b + L".short", junk), "truncated fixture written");
    check(scarab_shader_cache_open((cache_b + L".short").c_str(), diag, sizeof(diag)) == nullptr &&
              std::strstr(diag, "shorter") != nullptr,
          "a truncated cache is refused by name");

    junk.assign(16, 0x5A);
    check(write_all(cache_b + L".magic", junk), "bad-magic fixture written");
    check(scarab_shader_cache_open((cache_b + L".magic").c_str(), diag, sizeof(diag)) == nullptr &&
              std::strstr(diag, "magic") != nullptr,
          "a wrong-magic cache is refused by name");

    std::vector<uint8_t> stale(16, 0);
    std::memcpy(stale.data(), "SCSH", 4);
    put32(stale, 4, 99);   // a version this build does not write
    check(write_all(cache_b + L".stale", stale), "stale-version fixture written");
    check(scarab_shader_cache_open((cache_b + L".stale").c_str(), diag, sizeof(diag)) == nullptr &&
              std::strstr(diag, "stale") != nullptr,
          "a stale-version cache is refused by name");

    // Every refusal code the offline builder can write has to read as something.
    std::puts("codes:");
    bool named = true;
    for (int c = 1; c <= 13; ++c) {
        const char* text = scarab_shader_refusal_text(c);
        named = named && text && std::strlen(text) > 10;
    }
    check(named, "every refusal code 1..13 has a named diagnostic");
    check(std::strcmp(scarab_shader_refusal_text(12), scarab_shader_refusal_text(13)) != 0,
          "the emitter and the compiler refusals are different answers");

    // --- 5. key stability --------------------------------------------------
    std::puts("keys:");
    uint8_t k1[SCARAB_SHADER_KEY_BYTES], k2[SCARAB_SHADER_KEY_BYTES];
    scarab_shader_key(fssm_ps.data(), fssm_ps.size(), k1);
    scarab_shader_key(fssm_ps.data(), fssm_ps.size(), k2);
    check(std::memcmp(k1, k2, sizeof(k1)) == 0, "the same bytes hash the same way twice");
    std::vector<uint8_t> flipped = fssm_ps;
    flipped[0x30] ^= 0x01;
    scarab_shader_key(flipped.data(), flipped.size(), k2);
    check(std::memcmp(k1, k2, sizeof(k1)) != 0, "one flipped byte changes the key");
    scarab_shader_key(fssm_ps.data(), fssm_ps.size() - 1, k2);
    check(std::memcmp(k1, k2, sizeof(k1)) != 0, "a prefix of the payload is a different key");

    DeleteFileW(archive_path.c_str());
    DeleteFileW(cache_path.c_str());
    DeleteFileW((cache_path + L".txt").c_str());
    DeleteFileW(cache_b.c_str());
    DeleteFileW((cache_b + L".short").c_str());
    DeleteFileW((cache_b + L".magic").c_str());
    DeleteFileW((cache_b + L".stale").c_str());

    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
