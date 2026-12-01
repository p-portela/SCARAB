// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_resource_test.cpp -- gate G26: the used-resource -> root-param join
// ============================================================================
// Phase C3. The record's used-resource table says which descriptors a shader
// reads; its root-layout table says which root parameters carry them. The join
// (scarab_shader_resource_trace) is what lets a translated shader's descriptor
// reads be re-pointed at a PC root signature.
//
// The join key is measured against the corpus, not assumed. A used resource
// resolves to the root parameters whose `root_slot` equals its own *where one of
// them agrees on `root_type`* -- several layout entries share a slot by design (a
// descriptor table plus its immediate samplers), so the match is "some entry at
// that slot carries this type", never "the entry at that index". Over a 3,000
// payload sample every one of 106,328 used resources resolved this way. The
// synthetic cases below pin that rule down; tests/shader_resource_check.py
// asserts it over the real corpus.
//
// Payloads are built in this process (no game data, no GPU), the same way G21
// builds the record it feeds the decoder.
//
// `--trace <fssm>...` prints per-payload resolution counts for the corpus half.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "shader_record.h"
#include "shader_resource.h"

static int g_failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

namespace {

constexpr std::size_t kHeader = 0x10;
constexpr std::size_t kLayoutOff = 0x100;
constexpr std::uint64_t kAbsent = 0xDEADBEEFDEADBEEFull;

void put_u32(std::vector<unsigned char>& b, std::size_t o, std::uint32_t v) {
    b[o] = (unsigned char)v; b[o + 1] = (unsigned char)(v >> 8);
    b[o + 2] = (unsigned char)(v >> 16); b[o + 3] = (unsigned char)(v >> 24);
}
void put_u64(std::vector<unsigned char>& b, std::size_t o, std::uint64_t v) {
    put_u32(b, o, (std::uint32_t)v); put_u32(b, o + 4, (std::uint32_t)(v >> 32));
}

struct Root { std::uint32_t type, slot, base; };
struct Used { std::uint32_t res, rtype, slot, lower; };

// A minimal one-record FSSM payload whose root-layout and used-resource tables
// hold exactly the entries given. Offsets are payload-relative, as the format is.
std::vector<unsigned char> make_payload(const std::vector<Root>& layout,
                                        const std::vector<Used>& used) {
    const std::uint32_t used_off = (std::uint32_t)kLayoutOff + (std::uint32_t)layout.size() * 20;
    const std::size_t end = kHeader + used_off + used.size() * 20 + 16;
    std::vector<unsigned char> b(end, 0);
    std::memcpy(&b[0], "FSSM", 4);
    put_u32(b, 4, 0x101);
    put_u64(b, 8, b.size() - kHeader);

    const std::size_t p = kHeader;
    put_u64(b, p + 0x00, 6);
    for (std::size_t off = 0x08; off <= 0x60; off += 8) put_u64(b, p + off, kAbsent);
    const std::size_t rec = 0x80;
    put_u64(b, p + 0x30, rec);                     // the PS slot
    put_u64(b, p + rec + 0x00, 0x40);              // code offset
    put_u64(b, p + rec + 0x08, 0x10);              // code size
    put_u32(b, p + rec + 0x14, 1u << 5);           // wave32
    put_u32(b, p + rec + 0x50, 27u | (32u << 20));
    put_u64(b, p + rec + 0x28, kLayoutOff);
    put_u64(b, p + rec + 0x30, used_off);
    put_u32(b, p + rec + 0x38, (std::uint32_t)layout.size());
    put_u32(b, p + rec + 0x3C, (std::uint32_t)used.size());

    for (std::size_t i = 0; i < layout.size(); ++i) {
        const std::size_t e = p + kLayoutOff + i * 20;
        put_u32(b, e + 0, layout[i].type);
        put_u32(b, e + 4, (std::uint32_t)(8 * i));
        put_u32(b, e + 8, 1);
        put_u32(b, e + 12, layout[i].base);
        b[e + 16] = (unsigned char)(8 + i);
        b[e + 17] = (unsigned char)layout[i].slot;
    }
    for (std::size_t i = 0; i < used.size(); ++i) {
        const std::size_t e = p + used_off + i * 20;
        b[e + 0] = (unsigned char)used[i].res;
        b[e + 1] = (unsigned char)used[i].rtype;
        put_u32(b, e + 4, (std::uint32_t)(8 * i));
        put_u32(b, e + 8, used[i].lower);
        put_u32(b, e + 12, 16);
        b[e + 16] = 4;
        b[e + 17] = (unsigned char)i;
        b[e + 18] = (unsigned char)used[i].slot;
    }
    return b;
}

int trace(const std::vector<unsigned char>& b, ScarabResourceBinding* out, std::size_t cap,
          std::size_t* n, std::string& why) {
    char w[256] = {0};
    const int r = scarab_shader_resource_trace(b.data(), b.size(), 0, out, cap, n, w, sizeof(w));
    why = w;
    return r;
}

}  // namespace

static int trace_file(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); return 2; }
    std::vector<unsigned char> b;
    unsigned char buf[1 << 16];
    for (std::size_t got; (got = std::fread(buf, 1, sizeof(buf), f)) > 0;)
        b.insert(b.end(), buf, buf + got);
    std::fclose(f);

    std::printf("file %s\n", path);
    std::vector<ScarabResourceBinding> out(SCARAB_MAX_BINDING_ENTRIES);
    std::size_t n = 0;
    char w[1024] = {0};
    const int r = scarab_shader_resource_trace(b.data(), b.size(), 0, out.data(), out.size(),
                                               &n, w, sizeof(w));
    if (r == SCARAB_TRACE_OK) return 0;
    if (r == SCARAB_TRACE_UNRESOLVED) { std::printf("unresolved %zu %s\n", n, w); return 1; }
    std::printf("refused %d %s\n", r, scarab_shader_resource_refusal_text(r));
    return 1;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 2 && std::strcmp(argv[1], "--trace") == 0) {
        int rc = 0;
        for (int i = 2; i < argc; ++i) rc |= trace_file(argv[i]);
        return rc;
    }

    std::printf("resource trace:\n");

    // 1. every used resource resolves, and the binding carries one field from each
    //    side of the join: the root parameter's register, the resource's bound.
    {
        const std::vector<Root> layout = {{3, 0, 10}, {4, 1, 12}, {5, 2, 14}};
        const std::vector<Used> used = {{0, 3, 0, 5}, {1, 4, 1, 6}, {2, 5, 2, 7}};
        const std::vector<unsigned char> b = make_payload(layout, used);
        std::vector<ScarabResourceBinding> out(8);
        std::size_t n = 0;
        std::string why;
        const int r = trace(b, out.data(), out.size(), &n, why);
        check(r == SCARAB_TRACE_OK && n == 3, "three used resources resolve");
        check(out[0].base_register == 10 && out[0].lower_bound == 5 && out[0].resolved == 1 &&
                  out[0].root_slot == 0 && out[0].root_type == 3,
              "a binding carries the root register and the resource's lower bound");
        check(out[2].root_type == 5 && out[2].root_slot == 2 && out[2].base_register == 14,
              "the third binding joins the third root parameter");
    }

    // 2. several layout entries can share a slot (a table plus its immediate
    //    samplers), so the match is on the TYPE at that slot, not the first entry.
    {
        const std::vector<Root> layout = {{4, 0, 8}, {3, 0, 20}};   // sampler first, table second
        const std::vector<Used> used = {{0, 3, 0, 3}};
        const std::vector<unsigned char> b = make_payload(layout, used);
        std::vector<ScarabResourceBinding> out(4);
        std::size_t n = 0;
        std::string why;
        const int r = trace(b, out.data(), out.size(), &n, why);
        check(r == SCARAB_TRACE_OK && n == 1 && out[0].base_register == 20,
              "a slot shared by a sampler and a table resolves on the type");
    }

    // 3. a used resource whose slot carries no matching type is refused by name,
    //    with the slot in the message -- never matched to the nearest entry.
    {
        const std::vector<Root> layout = {{3, 0, 10}};
        const std::vector<Used> used = {{0, 9, 0, 3}};
        const std::vector<unsigned char> b = make_payload(layout, used);
        ScarabResourceBinding out[4];
        std::size_t n = 0;
        std::string why;
        const int r = trace(b, out, 4, &n, why);
        check(r == SCARAB_TRACE_UNRESOLVED && why.find("root slot 0") != std::string::npos &&
                  why.find("no root parameter") != std::string::npos,
              "an unmatched descriptor is refused, naming the slot");
    }

    // 4. a shader that reads nothing resolves to nothing, and that is not a failure
    {
        const std::vector<Root> layout = {{3, 0, 10}};
        const std::vector<Used> used;
        const std::vector<unsigned char> b = make_payload(layout, used);
        ScarabResourceBinding out[1];
        std::size_t n = 99;
        std::string why;
        const int r = trace(b, out, 1, &n, why);
        check(r == SCARAB_TRACE_OK && n == 0, "no descriptor reads resolves to zero bindings");
    }

    // 5. a too-small array is refused by name, and still reports the size needed
    {
        const std::vector<Root> layout = {{3, 0, 10}, {3, 1, 11}, {3, 2, 12}};
        const std::vector<Used> used = {{0, 3, 0, 1}, {0, 3, 1, 2}, {0, 3, 2, 3}};
        const std::vector<unsigned char> b = make_payload(layout, used);
        ScarabResourceBinding out[2];
        std::size_t n = 0;
        std::string why;
        const int r = trace(b, out, 2, &n, why);
        check(r == SCARAB_TRACE_NO_ROOM && n == 3, "a small array is refused, with the count");
    }

    std::printf("refusals:\n");
    {
        ScarabResourceBinding out[1];
        std::size_t n = 0;
        char w[128] = {0};
        check(scarab_shader_resource_trace(nullptr, 0, 0, out, 1, &n, w, sizeof(w)) ==
                  SCARAB_TRACE_BAD_ARGS,
              "a null payload is refused");
        const std::vector<Root> layout = {{3, 0, 10}};
        const std::vector<Used> used = {{0, 3, 0, 1}};
        const std::vector<unsigned char> b = make_payload(layout, used);
        check(scarab_shader_resource_trace(b.data(), b.size(), 0, nullptr, 0, &n, w, sizeof(w)) ==
                  SCARAB_TRACE_NO_ROOM,
              "a null output array is refused, not written through");
        check(scarab_shader_resource_trace(b.data(), b.size(), 7, out, 1, &n, w, sizeof(w)) ==
                  SCARAB_TRACE_NO_RECORD,
              "a record index past the stages present is refused");
        bool named = true;
        for (int c = 0; c <= 4; ++c) {
            const char* t = scarab_shader_resource_refusal_text(c);
            named = named && t && *t;
        }
        check(named, "every refusal code has text");
    }

    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
