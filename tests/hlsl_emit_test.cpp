// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  hlsl_emit_test.cpp -- the C++ emitter, one container or a whole corpus
// ============================================================================
// The parity harness's other half: tools/hlsl_parity.py runs this and
// tools/hlsl_emit.py over the same containers and requires identical text.
//
//   hlsl_emit_test <container.dxbc>                 # HLSL on stdout
//   hlsl_emit_test --batch <list> <out>             # one process for a corpus
//
// --batch exists because starting a wine process per container costs more than
// the emit itself, and 25,889 of them is an afternoon. The record format is
// framed by length, not by a sentinel, so no shader's text can be mistaken for
// the next record's header:
//
//   @@ <path> <ok|refused|unreadable> <byte-count>\n<payload bytes>\n

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "shader_bridge.h"
#include "shader_emit.h"
#include "shader_library.h"

static std::vector<unsigned char> read_file(const char* path, bool& ok) {
    ok = false;
    FILE* f = std::fopen(path, "rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) { std::fclose(f); return {}; }
    std::vector<unsigned char> bytes((size_t)n);
    ok = std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size();
    std::fclose(f);
    return bytes;
}

// 0 = emitted (text in `out`), 1 = refused (reason in `why`), 2 = unreadable.
// `g_payload` overrides the FSSM payload: the container still supplies the
// interface, but the span the emitter walks comes from a file. That is how
// tests/emit_ir_refusal_check.py feeds it a stream the corpus does not contain.
static std::string g_payload;

static int emit_one(const char* path, std::string& out, std::string& why) {
    bool ok = false;
    const std::vector<unsigned char> container = read_file(path, ok);
    if (!ok) { why = "cannot read the file"; return 2; }

    std::vector<unsigned char> fssm;
    if (!g_payload.empty()) {
        fssm = read_file(g_payload.c_str(), ok);
        if (!ok) { why = "cannot read the payload override"; return 2; }
    } else {
        size_t fssm_size = 0;
        scarab_shader_fssm_from_container(container.data(), container.size(), nullptr, 0, &fssm_size);
        if (!fssm_size) { why = "no FSSM payload"; return 1; }
        fssm.resize(fssm_size);
        if (scarab_shader_fssm_from_container(container.data(), container.size(), fssm.data(),
                                              fssm.size(), &fssm_size) != 0) {
            why = "the FSSM payload does not extract";
            return 1;
        }
    }

    char diag[512] = {0};
    size_t need = 0;
    scarab_shader_emit_hlsl(container.data(), container.size(), fssm.data(), fssm.size(),
                            nullptr, 0, &need, diag, sizeof(diag));
    if (!need) { why = diag; return 1; }
    std::vector<char> text(need);
    if (scarab_shader_emit_hlsl(container.data(), container.size(), fssm.data(), fssm.size(),
                                text.data(), text.size(), &need, diag, sizeof(diag)) != SCARAB_EMIT_OK) {
        why = diag[0] ? diag : "buffer too small";
        return 1;
    }
    out.assign(text.data());
    return 0;
}

static int batch(const char* list_path, const char* out_path) {
    FILE* list = std::fopen(list_path, "rb");
    if (!list) { std::fprintf(stderr, "cannot read %s\n", list_path); return 2; }
    FILE* out = std::fopen(out_path, "wb");
    if (!out) { std::fclose(list); std::fprintf(stderr, "cannot write %s\n", out_path); return 2; }

    int emitted = 0, refused = 0, unreadable = 0;
    char line[4096];
    while (std::fgets(line, sizeof(line), list)) {
        size_t n = std::strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n) continue;
        std::string text, why;
        const int rc = emit_one(line, text, why);
        const char* status = rc == 0 ? "ok" : (rc == 1 ? "refused" : "unreadable");
        const std::string& payload = rc == 0 ? text : why;
        std::fprintf(out, "@@ %s %s %zu\n", line, status, payload.size());
        std::fwrite(payload.data(), 1, payload.size(), out);
        std::fputc('\n', out);
        (rc == 0 ? emitted : (rc == 1 ? refused : unreadable))++;
    }
    std::fclose(list);
    std::fclose(out);
    std::fprintf(stderr, "batch: %d emitted, %d refused, %d unreadable\n",
                 emitted, refused, unreadable);
    return 0;
}

// The layer's own path: scarab_shader_translate() over a container. Proves the
// seam end to end (unwrap -> emit -> DXC) without a device.
static int translate_one(const char* path) {
    bool ok = false;
    const std::vector<unsigned char> container = read_file(path, ok);
    if (!ok) { std::fprintf(stderr, "refused: cannot read %s\n", path); return 1; }
    void* blob = nullptr;
    size_t blob_size = 0;
    char why[512] = {0};
    const int rc = scarab_shader_translate(container.data(), container.size(),
                                           SCARAB_SHADER_STAGE_PS, nullptr, 0,
                                           &blob, &blob_size, why, sizeof(why));
    if (rc == 0) {
        std::printf("translated: %zu-byte container\n", blob_size);
        std::free(blob);
        return 0;
    }
    std::fprintf(stderr, "refused (%d): %s\n", rc, why);
    return 1;
}

int main(int argc, char** argv) {
    if (argc >= 3 && !std::strcmp(argv[1], "--translate")) return translate_one(argv[2]);
    if (argc >= 4 && !std::strcmp(argv[1], "--batch")) return batch(argv[2], argv[3]);
    // A hostile-input probe: emit the container's interface against a span the
    // corpus does not contain. tests/emit_ir_refusal_check.py drives this.
    if (argc >= 4 && !std::strcmp(argv[1], "--probe-payload")) {
        g_payload = argv[2];
        std::string text, why;
        if (emit_one(argv[3], text, why) != 0) {
            std::fprintf(stderr, "refused: %s\n", why.c_str());
            return 1;
        }
        std::fwrite(text.data(), 1, text.size(), stdout);
        return 0;
    }
    if (argc < 2) {
        std::fprintf(stderr, "usage: hlsl_emit_test <container.dxbc> | "
                             "--batch <list> <out> | "
                             "--probe-payload <fssm> <container>\n");
        return 2;
    }
    std::string text, why;
    const int rc = emit_one(argv[1], text, why);
    if (rc != 0) {
        std::fprintf(stderr, "refused: %s\n", why.c_str());
        return 1;
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}
