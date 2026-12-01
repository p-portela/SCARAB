// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_record_test.cpp -- gate G21: the FSSM per-stage record decoder
// ============================================================================
// No game data, no GPU. The payload is built in this process, so the gate runs
// everywhere and asserts the decoder's own behaviour rather than a corpus's:
//
//   1. a well-formed payload decodes to the fields that were written into it
//      (stage, wave width, register counts, code span, both binding tables);
//   2. a table with hundreds of entries decodes -- a root-layout table holds one
//      entry per immediate sampler, so real counts run into the hundreds and a
//      fixed in-record array would silently truncate them;
//   3. every malformed payload is *refused by name*: bad magic, wrong version,
//      wrong slot count, a record or a table past the end, a count past the
//      sanity bound, a too-small output array, an index past the stages present,
//      and a payload with no stage at all. A decoder that guesses or truncates
//      here would translate a shader that reads the wrong resource.
//
// `--dump <file>...` prints canonical lines, which the parity gate
// (tests/fssm_record_parity.py, G22) diffs against tools/fssm_record.py.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "shader_record.h"

static int g_failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

namespace {

constexpr std::size_t kHeader = 0x10;
constexpr std::uint64_t kAbsent = 0xDEADBEEFDEADBEEFull;
constexpr std::size_t kLayoutOff = 0x100;

void put_u32(std::vector<unsigned char>& b, std::size_t o, std::uint32_t v) {
    b[o] = (unsigned char)v; b[o + 1] = (unsigned char)(v >> 8);
    b[o + 2] = (unsigned char)(v >> 16); b[o + 3] = (unsigned char)(v >> 24);
}
void put_u64(std::vector<unsigned char>& b, std::size_t o, std::uint64_t v) {
    put_u32(b, o, (std::uint32_t)v); put_u32(b, o + 4, (std::uint32_t)(v >> 32));
}

// A minimal but honest FSSM payload: one PS record, `layout_n` root params and
// `used_n` used resources. Offsets are payload-relative, as the format is.
std::vector<unsigned char> make_payload(std::uint32_t layout_n = 1,
                                        std::uint32_t used_n = 1) {
    const std::uint32_t used_off = (std::uint32_t)kLayoutOff + layout_n * 20;
    const std::size_t end = kHeader + used_off + (std::size_t)used_n * 20 + 16;
    std::vector<unsigned char> b(end, 0);
    std::memcpy(&b[0], "FSSM", 4);
    put_u32(b, 4, 0x101);
    put_u64(b, 8, b.size() - kHeader);

    const std::size_t p = kHeader;
    put_u64(b, p + 0x00, 6);
    for (std::size_t off = 0x08; off <= 0x60; off += 8) put_u64(b, p + off, kAbsent);
    const std::size_t rec = 0x80;
    put_u64(b, p + 0x30, rec);                     // PS slot

    put_u64(b, p + rec + 0x00, 0x40);              // code offset
    put_u64(b, p + rec + 0x08, 0x10);              // code size
    put_u32(b, p + rec + 0x14, 1u << 5);           // wave32
    put_u32(b, p + rec + 0x4C, 0x100);             // LDS
    put_u32(b, p + rec + 0x50, 27u | (32u << 20)); // 27 VGPRs, 32 SGPRs
    put_u64(b, p + rec + 0x28, kLayoutOff);
    put_u64(b, p + rec + 0x30, used_off);
    put_u32(b, p + rec + 0x38, layout_n);
    put_u32(b, p + rec + 0x3C, used_n);

    for (std::uint32_t i = 0; i < layout_n; ++i) {
        const std::size_t e = p + kLayoutOff + (std::size_t)i * 20;
        put_u32(b, e + 0, 3 + (i % 3)); put_u32(b, e + 4, 8 * i); put_u32(b, e + 8, 1);
        put_u32(b, e + 12, 25 + i); b[e + 16] = (unsigned char)(8 + i); b[e + 17] = (unsigned char)i;
    }
    for (std::uint32_t i = 0; i < used_n; ++i) {
        const std::size_t e = p + used_off + (std::size_t)i * 20;
        b[e + 0] = (unsigned char)(i % 4); b[e + 1] = 3;
        put_u32(b, e + 4, 8 * i); put_u32(b, e + 8, 4 + i); put_u32(b, e + 12, 16);
        b[e + 16] = 4; b[e + 17] = (unsigned char)i; b[e + 18] = (unsigned char)i;
    }
    return b;
}

int records(const std::vector<unsigned char>& b, ScarabStageRecord* out, std::size_t cap,
            std::size_t* n, std::string& why) {
    char w[256] = {0};
    int r = scarab_shader_records(b.data(), b.size(), out, cap, n, w, sizeof(w));
    why = w;
    return r;
}

}  // namespace

static int dump_one(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); return 2; }
    std::vector<unsigned char> b;
    unsigned char buf[1 << 16];
    for (std::size_t got; (got = std::fread(buf, 1, sizeof(buf), f)) > 0;)
        b.insert(b.end(), buf, buf + got);
    std::fclose(f);

    std::printf("file %s\n", path);
    ScarabStageRecord recs[SCARAB_MAX_STAGE_RECORDS];
    std::size_t n = 0;
    char why[256] = {0};
    int r = scarab_shader_records(b.data(), b.size(), recs, SCARAB_MAX_STAGE_RECORDS,
                                 &n, why, sizeof(why));
    if (r != SCARAB_RECORD_OK) {
        std::printf("refused %d %s\n", r, scarab_shader_record_refusal_text(r));
        return 1;
    }
    std::vector<ScarabRootParam> roots(SCARAB_MAX_BINDING_ENTRIES);
    std::vector<ScarabUsedResource> used(SCARAB_MAX_BINDING_ENTRIES);
    for (std::size_t i = 0; i < n; ++i) {
        const ScarabStageRecord& s = recs[i];
        std::printf("stage %s wave32=%u vgprs=%u sgprs=%u lds=%u code_off=%u code_size=%u\n",
                    s.stage, s.wave32, s.vgprs, s.sgprs, s.lds_bytes,
                    s.code_offset, s.code_size);
        std::size_t rn = 0, un = 0;
        if (scarab_shader_root_params(b.data(), b.size(), i, roots.data(),
                                      roots.size(), &rn, why, sizeof(why)) != SCARAB_RECORD_OK ||
            scarab_shader_used_resources(b.data(), b.size(), i, used.data(),
                                         used.size(), &un, why, sizeof(why)) != SCARAB_RECORD_OK) {
            std::printf("refused %s\n", why);
            return 1;
        }
        for (std::size_t j = 0; j < rn; ++j) {
            const ScarabRootParam& p = roots[j];
            std::printf("root %u %u %u %u %u %u\n", p.root_type, p.table_offset_dwords,
                        p.user_sgprs, p.base_register, p.first_user_dword, p.root_slot);
        }
        for (std::size_t j = 0; j < un; ++j) {
            const ScarabUsedResource& u = used[j];
            std::printf("used %u %u %u %u %u %u %u %u\n", u.resource_type, u.root_type,
                        u.table_offset_dwords, u.lower_bound, u.stride,
                        u.descriptor_dwords, u.first_user_dword, u.root_slot);
        }
    }
    return 0;
}

static int dump(int argc, char** argv) {
    int rc = 0;
    for (int i = 2; i < argc; ++i)
        if (dump_one(argv[i]) != 0) rc = 1;
    return rc;
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--dump") == 0) return dump(argc, argv);

    std::printf("G21 shader record decoder\n");
    ScarabStageRecord recs[SCARAB_MAX_STAGE_RECORDS];
    std::size_t n = 0;
    std::string why;

    // 1. the well-formed payload decodes to what was written into it
    {
        const std::vector<unsigned char> b = make_payload();
        int r = records(b, recs, SCARAB_MAX_STAGE_RECORDS, &n, why);
        check(r == SCARAB_RECORD_OK, "a well-formed payload decodes");
        check(n == 1 && std::strcmp(recs[0].stage, "ps") == 0, "one stage record, the ps one");
        check(recs[0].wave32 == 1, "the wave width comes from the flags word");
        check(recs[0].vgprs == 27 && recs[0].sgprs == 32, "VGPRs and SGPRs are split out");
        check(recs[0].lds_bytes == 0x100, "LDS bytes are read");
        check(recs[0].code_offset == 0x40 && recs[0].code_size == 0x10 &&
              recs[0].code_end == 0x50, "the code span is payload-relative");
        check(recs[0].root_param_count == 1 && recs[0].used_resource_count == 1,
              "both binding tables are counted");

        ScarabRootParam p{};
        std::size_t pn = 0;
        int rr = scarab_shader_root_params(b.data(), b.size(), 0, &p, 1, &pn, nullptr, 0);
        check(rr == SCARAB_RECORD_OK && pn == 1 && p.root_type == 3 &&
              p.table_offset_dwords == 0 && p.user_sgprs == 1 && p.base_register == 25 &&
              p.first_user_dword == 8 && p.root_slot == 0,
              "the root parameter decodes field for field");

        ScarabUsedResource u{};
        std::size_t un = 0;
        rr = scarab_shader_used_resources(b.data(), b.size(), 0, &u, 1, &un, nullptr, 0);
        check(rr == SCARAB_RECORD_OK && un == 1 && u.resource_type == 0 && u.root_type == 3 &&
              u.table_offset_dwords == 0 && u.lower_bound == 4 && u.stride == 16 &&
              u.descriptor_dwords == 4 && u.first_user_dword == 0 && u.root_slot == 0,
              "the used resource decodes field for field");
    }

    // 1b. an empty binding table carries the absent marker as its offset and must
    //     still decode: refusing a shader over a placeholder in an *empty* table
    //     would refuse a shader that is fine (634 corpus payloads, measured).
    {
        std::vector<unsigned char> b = make_payload();
        put_u64(b, kHeader + 0x80 + 0x30, kAbsent);   // used table offset: absent
        put_u32(b, kHeader + 0x80 + 0x3C, 0);         // ...with zero entries
        int r = records(b, recs, SCARAB_MAX_STAGE_RECORDS, &n, why);
        check(r == SCARAB_RECORD_OK && recs[0].root_param_count == 1 &&
              recs[0].used_resource_count == 0,
              "an empty binding table with the absent marker decodes, not refused");
        std::size_t un = 1;
        ScarabUsedResource dummy{};
        check(scarab_shader_used_resources(b.data(), b.size(), 0, &dummy, 0, &un,
                                           nullptr, 0) == SCARAB_RECORD_OK && un == 0,
              "the empty table's accessor reports zero entries");
    }

    // 2. hundreds of entries decode (the immediate-sampler case), and a caller
    //    with too small a buffer is refused with the count, not truncated
    {
        const std::uint32_t big = 300, big_u = 109;
        const std::vector<unsigned char> b = make_payload(big, big_u);
        int r = records(b, recs, SCARAB_MAX_STAGE_RECORDS, &n, why);
        check(r == SCARAB_RECORD_OK && recs[0].root_param_count == big &&
              recs[0].used_resource_count == big_u, "a 300-entry root table is decoded");

        std::vector<ScarabRootParam> got(big);
        std::size_t pn = 0;
        r = scarab_shader_root_params(b.data(), b.size(), 0, got.data(), got.size(), &pn,
                                      nullptr, 0);
        check(r == SCARAB_RECORD_OK && pn == big && got[299].base_register == 25 + 299,
              "the last root entry of 300 decodes, none truncated");

        std::size_t small = 0;
        char w[160] = {0};
        r = scarab_shader_root_params(b.data(), b.size(), 0, got.data(), 4, &small, w, sizeof(w));
        check(r == SCARAB_RECORD_NO_ROOM && small == big && w[0] != '\0',
              "a too-small root buffer is refused, with the count");
    }

    // 3. malformed payloads are refused by name, never guessed
    {
        const std::vector<unsigned char> base = make_payload();
        std::vector<unsigned char> bad = base; bad[0] = 'X';
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_NOT_FSSM, "bad magic refused");
    }
    {
        std::vector<unsigned char> bad = make_payload(); put_u32(bad, 4, 0x102);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_NOT_FSSM, "wrong version refused");
    }
    {
        std::vector<unsigned char> bad = make_payload(); put_u64(bad, kHeader, 5);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_BAD_SLOT_TABLE,
              "wrong slot count refused");
    }
    {
        std::vector<unsigned char> bad = make_payload(); put_u64(bad, kHeader + 0x30, 0x1F0);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_BAD_RECORD,
              "a record past the payload refused");
    }
    {
        std::vector<unsigned char> bad = make_payload(); put_u64(bad, kHeader + 0x80 + 0x28, 0x1F0);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_BAD_TABLE,
              "a table past the payload refused");
    }
    {
        std::vector<unsigned char> bad = make_payload();
        put_u32(bad, kHeader + 0x80 + 0x38, SCARAB_MAX_BINDING_ENTRIES + 1);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_TOO_MANY,
              "a count past the sanity bound refused, not sized for");
    }
    {
        std::vector<unsigned char> bad = make_payload();
        for (std::size_t off = 0x08; off <= 0x60; off += 8) put_u64(bad, kHeader + off, kAbsent);
        check(records(bad, recs, 8, &n, why) == SCARAB_RECORD_NONE, "no stage record refused");
    }
    {
        std::size_t got = 0; char w[64] = {0};
        const std::vector<unsigned char> b = make_payload();
        int r = scarab_shader_records(b.data(), b.size(), recs, 0, &got, w, sizeof(w));
        check(r == SCARAB_RECORD_NO_ROOM && got == 1,
              "too small a stage array refused, with the count");
    }
    {
        const std::vector<unsigned char> b = make_payload();
        ScarabRootParam p{};
        std::size_t pn = 0; char w[64] = {0};
        int r = scarab_shader_root_params(b.data(), b.size(), 5, &p, 1, &pn, w, sizeof(w));
        check(r == SCARAB_RECORD_BAD_INDEX, "an index past the stages present refused");
    }
    {
        std::size_t got = 0; char w[64] = {0};
        const std::vector<unsigned char> b = make_payload();
        int r = scarab_shader_records(b.data(), 8, recs, 8, &got, w, sizeof(w));
        check(r == SCARAB_RECORD_NOT_FSSM, "a truncated blob refused, not read past");
    }
    check(scarab_shader_record_refusal_text(SCARAB_RECORD_BAD_TABLE) != nullptr &&
          scarab_shader_record_refusal_text(999) != nullptr,
          "every refusal code has text, unknown ones included");

    std::printf("%s G21 shader record decoder (%d failure%s)\n",
                g_failures ? "FAIL" : "ok  ", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
