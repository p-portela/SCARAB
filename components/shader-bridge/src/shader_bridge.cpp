// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_bridge.cpp -- the FSSM -> RDNA2 -> DXIL seam
// ============================================================================
// The declarations live in include/shader_bridge.h. This file implements the
// half that is done and refuses the half that is not, with a named reason each
// time -- the same "real / recorded / refused, never silent" rule as the rest of
// the layer.
//
//   unwrap       : done. FSSM header -> the raw RDNA2 word span + a structural
//                  walk. Mirrors components/shader-bridge/fssm_to_rdna2.py
//                  (parse_fssm + code_words), which produced and verified the
//                  25,321-stream corpus.
//   translate    : works for a console *container* (unwrap -> HLSL -> DXC), and
//                  refuses a bare FSSM payload by name: the interface the emitter
//                  needs lives in the container, not in the payload. Coverage is
//                  the body emitter, which models four opcode families today and
//                  names the instruction it would need for every other shader.
//   bindings     : the FSSM per-stage record decodes (shader_record.h), the used
//                  resources join to their root parameters (shader_resource.h,
//                  Phase C3), and scarab_shader_synthesise_bindings attaches a
//                  host root signature to the emitted container as its 'RTS0'
//                  part. What it does NOT do is serialise one from the record:
//                  that layout has to be measured against a reference blob, not
//                  inferred (docs/plans/2026-12-01-shader-translation-layer.md).
//
// The byte-level half (unwrap, stage, manifest) is host-independent: it touches
// bytes, never a driver, a compiler or a GPU. The one Windows dependency is the
// optional warm-up cache lookup in translate() -- a file and an environment
// variable, nothing that needs a device.

#include "shader_bridge.h"
#include "shader_record.h"

#include "cooked_pso.h"
#include "shader_cache.h"
#include "shader_dxc.h"
#include "shader_emit.h"
#include "shader_library.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr std::uint32_t kFssmMagic = 0x4D535346u;  // 'FSSM' little-endian
constexpr std::uint32_t kFssmVersionExpected = 0x101u;
constexpr std::uint32_t kCodeSubHeaderBytes = 0x10u;
constexpr std::uint32_t kEndpgm = 0xBF810000u;
constexpr std::uint32_t kCodeEnd = 0xBF9F0000u;
constexpr std::uint64_t kDeadSlot = 0xDEADBEEFDEADBEEFu;  // "unset" header slot

std::uint32_t rd_u32(const std::uint8_t* p) {
    return (std::uint32_t)p[0] | ((std::uint32_t)p[1] << 8) |
           ((std::uint32_t)p[2] << 16) | ((std::uint32_t)p[3] << 24);
}

std::uint64_t rd_u64(const std::uint8_t* p) {
    return (std::uint64_t)rd_u32(p) | ((std::uint64_t)rd_u32(p + 4) << 32);
}

// The code region's end. Usually read from the header, but on a minority of
// payloads (the shaders sharing the a250f417 hash, plus two others) that slot is
// the unset sentinel 0xDEADBEEFDEADBEEF; the real end is then code_off +
// code_size, the invariant docs/fssm-analysis.md records as holding in 99.9% of
// the corpus. Deriving it there is the reason those payloads -- not this code --
// used to be the corpus's odd ones out.
std::uint64_t resolve_code_end(const std::uint8_t* p, std::size_t fssm_size,
                               std::uint64_t code_off, std::uint64_t code_size) {
    const std::uint64_t code_end = rd_u64(p + 0xE8);
    if (code_end == kDeadSlot || code_end > fssm_size ||
        code_end < code_off + kCodeSubHeaderBytes)
        return code_off + code_size;
    return code_end;
}

// --- the RDNA2 length model, mirroring rdna2_classify.py ---------------------
// Kept in step with the Python walker deliberately: the two must agree or the
// corpus statistics (tools/rt_classify.py, xbsc_corpus_compare.py) and this
// runtime report would describe different streams.

enum class Family { One, Mimg, Vop3, Two, OneOrLiteral };

Family family_of(std::uint32_t w) {
    if ((w & 0x80000000u) == 0) {
        // VOP2 / VOP1 / VOPC -- one dword, or two when SRC0 is the literal sentinel.
        return Family::OneOrLiteral;
    }
    if ((w & 0xC0000000u) == 0x80000000u) {
        const std::uint32_t op = (w >> 23) & 0x7Fu;
        if (op == 0x7D) return Family::OneOrLiteral;  // SOP1
        if (op == 0x7E) return Family::OneOrLiteral;  // SOPC
        if (op == 0x7F) return Family::One;           // SOPP (no literal)
        if (op >= 0x60) return Family::One;           // SOPK (no literal)
        return Family::OneOrLiteral;                  // SOP2
    }
    switch (w >> 26) {
    case 0x32: return Family::One;       // VINTRP (no literal)
    case 0x33: return Family::Vop3;      // VOP3P
    case 0x35: return Family::Vop3;      // VOP3
    case 0x36: return Family::Two;       // DS
    case 0x37: return Family::Two;       // FLAT
    case 0x38: return Family::Two;       // MUBUF
    case 0x3A: return Family::Two;       // MTBUF
    case 0x3C: return Family::Mimg;      // MIMG
    case 0x3D: return Family::Two;       // SMEM
    case 0x3E: return Family::Two;       // EXP
    default:   return Family::One;
    }
}

bool vop3_has_literal(const std::uint32_t* w, std::size_t n, std::size_t i) {
    if (i + 1 >= n) return false;
    const std::uint32_t w1 = w[i + 1];
    return (w1 & 0x1FFu) == 0xFFu || ((w1 >> 9) & 0x1FFu) == 0xFFu ||
           ((w1 >> 18) & 0x1FFu) == 0xFFu;
}

std::uint32_t instr_length(const std::uint32_t* w, std::size_t n, std::size_t i) {
    const Family f = family_of(w[i]);
    switch (f) {
    case Family::Mimg:  return 2u + ((w[i] >> 1) & 0x3u);
    case Family::Vop3:  return vop3_has_literal(w, n, i) ? 3u : 2u;
    case Family::Two:   return 2u;
    case Family::OneOrLiteral:
        // A 1-dword family carries a second dword when SRC0 is the 0xFF sentinel.
        if ((w[i] & 0xFFu) == 0xFFu && i + 1 < n) return 2u;
        return 1u;
    default: return 1u;
    }
}

struct Walk {
    std::uint32_t instructions = 0;
    std::uint32_t endpgm = 0;
    std::uint32_t code_end_pad = 0;
};

Walk walk_stream(const std::uint32_t* w, std::size_t n) {
    Walk out;
    for (std::size_t i = 0; i < n;) {
        if (w[i] == kEndpgm) ++out.endpgm;
        if (w[i] == kCodeEnd) ++out.code_end_pad;
        const std::uint32_t len = instr_length(w, n, i);
        out.instructions++;
        i += len ? len : 1u;
    }
    return out;
}

}  // namespace

// ------------------------- the warm-up cache, lazily ------------------------
// Opened once, from the file the launcher names, and only when a translation is
// actually asked for. A process with no cache (the tests, an embedder) pays one
// failed CreateFile and nothing else.
namespace {

ScarabShaderCache* g_cache = nullptr;
std::wstring g_cache_env;          // the value g_cache was opened from
std::mutex g_cache_mutex;

// Not a call_once: the launcher's warm-up pass runs in this process too, and it
// translates before the cache exists. A latch on the first call would leave the
// process permanently cache-blind, so the environment value is compared instead
// and a change re-opens.
ScarabShaderCache* translate_cache() {
    wchar_t path[MAX_PATH] = L"";
    const bool configured =
        GetEnvironmentVariableW(L"SCARAB_SHADER_CACHE", path, MAX_PATH) != 0 && path[0] != 0;

    std::lock_guard<std::mutex> lock(g_cache_mutex);
    if (g_cache_env == (configured ? std::wstring(path) : std::wstring())) return g_cache;
    scarab_shader_cache_close(g_cache);
    g_cache = nullptr;
    g_cache_env = configured ? std::wstring(path) : std::wstring();
    if (configured) {
        char diag[160] = {0};
        g_cache = scarab_shader_cache_open(path, diag, sizeof(diag));
    }
    return g_cache;
}

void write_diag(char* out, std::size_t capacity, const char* msg) {
    if (!out || !capacity) return;
    std::size_t n = std::strlen(msg);
    if (n >= capacity) n = capacity - 1;
    std::memcpy(out, msg, n);
    out[n] = '\0';
}

}  // namespace

extern "C" int scarab_shader_unwrap(const void* fssm, std::size_t fssm_size,
                                    const void** out_rdna2, std::size_t* out_rdna2_size,
                                    XtlShaderTranslateStats* out_stats) {
    if (out_rdna2) *out_rdna2 = nullptr;
    if (out_rdna2_size) *out_rdna2_size = 0;
    if (out_stats) {
        XtlShaderTranslateStats z{};
        *out_stats = z;
    }
    if (!fssm || fssm_size < 0xF8) return 1;

    const std::uint8_t* p = (const std::uint8_t*)fssm;
    if (rd_u32(p) != kFssmMagic) return 2;   // not FSSM
    const std::uint32_t version = rd_u32(p + 4);
    if (version != kFssmVersionExpected) return 3;  // unexpected version

    const std::uint64_t code_off = rd_u64(p + 0xC0);
    const std::uint64_t code_size = rd_u64(p + 0xC8);
    const std::uint64_t code_end = resolve_code_end(p, fssm_size, code_off, code_size);

    // Structure the corpus was verified to hold: code_off is 8-aligned, the code
    // region starts 0x10 bytes into it, and it ends at code_end. Refuse rather
    // than guess when any of that is off.
    if (code_off < 0x10 || (code_off & 7u) != 0) return 4;
    if (code_end > fssm_size) return 5;
    const std::uint64_t start = code_off + kCodeSubHeaderBytes;
    if (code_end < start) return 6;

    const std::uint64_t span_bytes = (code_end - start) & ~(std::uint64_t)3u;

    const std::uint32_t* words = (const std::uint32_t*)(p + start);
    const Walk w = walk_stream(words, (std::size_t)(span_bytes / 4u));

    if (out_rdna2) *out_rdna2 = p + start;
    if (out_rdna2_size) *out_rdna2_size = (std::size_t)span_bytes;
    if (out_stats) {
        out_stats->fssm_version = version;
        out_stats->code_offset = (std::uint32_t)code_off;
        out_stats->code_size = (std::uint32_t)code_size;
        out_stats->instruction_count = w.instructions;
        out_stats->decoded = 0;                // nothing is translated yet
        out_stats->undecoded = w.instructions; // the whole stream, honestly
        out_stats->spirv_bytes = 0;
        out_stats->reserved = w.endpgm;        // s_endpgm count, for triage
    }
    return 0;
}

extern "C" int scarab_shader_translate(const void* fssm, std::size_t fssm_size,
                                       XtlShaderStage stage, const void* root_signature,
                                       std::size_t root_signature_size, void** out_pc_blob,
                                       std::size_t* out_pc_blob_size, char* out_diagnostic,
                                       std::size_t diagnostic_capacity) {
    (void)root_signature; (void)root_signature_size;
    if (out_pc_blob) *out_pc_blob = nullptr;
    if (out_pc_blob_size) *out_pc_blob_size = 0;

    // The warm-up cache is read-only here. It is written by the launcher's
    // first-boot pass, never by a draw call: rewriting a 500 MB file from
    // inside the runtime is not a trade anyone wants.
    if (fssm && fssm_size) {
        std::uint8_t key[SCARAB_SHADER_KEY_BYTES];
        scarab_shader_key(fssm, fssm_size, key);
        ScarabShaderCache* cache = translate_cache();
        if (const ScarabShaderEntry* e = scarab_shader_cache_find(cache, key)) {
            if (e->status == SCARAB_SHADER_TRANSLATED && out_pc_blob && out_pc_blob_size) {
                void* mem = std::malloc(e->blob_size);
                if (mem && scarab_shader_cache_read(cache, e, mem, e->blob_size) == 0) {
                    *out_pc_blob = mem;
                    *out_pc_blob_size = e->blob_size;
                    return 0;
                }
                std::free(mem);   // an entry that will not read is not a success
            } else if (e->status == SCARAB_SHADER_REFUSED) {
                const int code = e->code ? e->code : 15;
                write_diag(out_diagnostic, diagnostic_capacity, scarab_shader_refusal_text(code));
                return code;
            }
        }
    }

    if (!fssm || fssm_size < 4) {
        write_diag(out_diagnostic, diagnostic_capacity, scarab_shader_refusal_text(1));
        return 1;
    }

    // The interface (ISG1/OSG1) lives in the console container, not in the FSSM
    // payload. A container is translated end to end here; a bare payload is
    // refused by name, because an emitter with no signature cannot declare
    // anything and inventing one would be the silent success this layer forbids.
    const unsigned char* bytes = (const unsigned char*)fssm;
    if (std::memcmp(bytes, "DXBC", 4) != 0) {
        const int unwrapped = scarab_shader_unwrap(fssm, fssm_size, nullptr, nullptr, nullptr);
        const int code = unwrapped != 0 ? unwrapped : 14;
        write_diag(out_diagnostic, diagnostic_capacity, scarab_shader_refusal_text(code));
        return code;
    }

    // A container: unwrap 'XBCH' to the code payload, emit HLSL, compile.
    std::size_t payload_size = 0;
    if (scarab_shader_fssm_from_container(fssm, fssm_size, nullptr, 0, &payload_size) != 2 ||
        payload_size == 0) {
        write_diag(out_diagnostic, diagnostic_capacity, scarab_shader_refusal_text(1));
        return 1;
    }
    void* payload = std::malloc(payload_size);
    if (!payload) {
        write_diag(out_diagnostic, diagnostic_capacity, "refused: out of memory");
        return 15;
    }
    if (scarab_shader_fssm_from_container(fssm, fssm_size, payload, payload_size,
                                          &payload_size) != 0) {
        std::free(payload);
        write_diag(out_diagnostic, diagnostic_capacity, scarab_shader_refusal_text(1));
        return 1;
    }

    char why[512] = {0};
    std::size_t need = 0;
    scarab_shader_emit_hlsl(fssm, fssm_size, payload, payload_size, nullptr, 0, &need,
                            why, sizeof(why));
    if (!need) {
        std::free(payload);
        write_diag(out_diagnostic, diagnostic_capacity,
                   why[0] ? why : scarab_shader_refusal_text(12));
        return 12;
    }
    char* hlsl = (char*)std::malloc(need);
    if (!hlsl) {
        std::free(payload);
        write_diag(out_diagnostic, diagnostic_capacity, "refused: out of memory");
        return 15;
    }
    const int emitted = scarab_shader_emit_hlsl(fssm, fssm_size, payload, payload_size,
                                                hlsl, need, &need, why, sizeof(why));
    std::free(payload);
    if (emitted != SCARAB_EMIT_OK) {
        std::free(hlsl);
        write_diag(out_diagnostic, diagnostic_capacity,
                   why[0] ? why : scarab_shader_refusal_text(12));
        return 12;
    }
    if (std::strstr(hlsl, scarab_shader_emit_withheld)) {
        const char* reason = std::strstr(hlsl, scarab_shader_emit_withheld) +
                             std::strlen(scarab_shader_emit_withheld);
        while (*reason == ' ') ++reason;
        write_diag(out_diagnostic, diagnostic_capacity, reason);
        std::free(hlsl);
        return 12;   // the body was withheld: a named gap, not a compile failure
    }

    void* blob = nullptr;
    std::size_t blob_size = 0;
    const int compiled = scarab_shader_dxc_compile(hlsl, stage, nullptr, &blob, &blob_size,
                                                   why, sizeof(why));
    std::free(hlsl);
    if (compiled != 0) {
        write_diag(out_diagnostic, diagnostic_capacity,
                   why[0] ? why : scarab_shader_refusal_text(13));
        return 13;
    }
    if (out_pc_blob) *out_pc_blob = blob;
    else std::free(blob);
    if (out_pc_blob_size) *out_pc_blob_size = blob_size;
    return 0;
}

// Phase B3. On the console a shader's bindings arrive through the PSO's root
// signature; a PC shader carries them in its container as an 'RTS0' part. This
// attaches the host's root signature to the container DXC produced -- it does not
// invent one. Serialising a root signature from the FSSM record is the step that
// needs a reference blob to be measured against (see the plan); taking one in is
// the half that can be built and gated today.
extern "C" int scarab_shader_synthesise_bindings(const void* root_signature,
                                                 std::size_t root_signature_size,
                                                 const void* pc_blob, std::size_t pc_blob_size,
                                                 void** out_bound_blob,
                                                 std::size_t* out_bound_blob_size) {
    if (out_bound_blob) *out_bound_blob = nullptr;
    if (out_bound_blob_size) *out_bound_blob_size = 0;

    if (!root_signature || root_signature_size == 0) return 11;   // nothing to attach
    if (!pc_blob || pc_blob_size < SCARAB_COOKED_PSO_DXBC_HEADER_SIZE) return 15;

    const std::uint8_t* p = (const std::uint8_t*)pc_blob;
    if (rd_u32(p) != SCARAB_COOKED_PSO_FOURCC_DXBC) return 15;
    const std::uint32_t total = rd_u32(p + 24);
    const std::uint32_t part_count = rd_u32(p + 28);
    if (total > pc_blob_size) return 15;                          // the header overstates itself
    if ((std::uint64_t)SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (std::uint64_t)part_count * 4u >
        (std::uint64_t)total)
        return 15;
    // 64 is far past any real container (DXC emits 7); a bigger claim is a corrupt
    // header, not a shader to be resized for.
    if (part_count == 0 || part_count > 64) return 15;

    // A signed container carries a checksum over its parts; adding one would
    // invalidate it and re-signing is not something this can honestly do.
    for (std::size_t i = 4; i < 20; ++i)
        if (p[i]) return 17;

    XtlDxbcPartInfo parts[64];
    const std::uint32_t n = scarab_cooked_pso_enum_parts(pc_blob, (std::uint32_t)pc_blob_size,
                                                         parts, 64);
    if (n != part_count) return 15;
    for (std::uint32_t i = 0; i < n; ++i)
        if (parts[i].fourcc == SCARAB_COOKED_PSO_FOURCC_RTS0) return 16;

    const auto align4 = [](std::size_t v) { return (v + 3u) & ~(std::size_t)3u; };
    const std::size_t header = SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (std::size_t)(n + 1) * 4u;
    std::size_t need = header;
    for (std::uint32_t i = 0; i < n; ++i) need += align4(8u + parts[i].size);
    const std::size_t rts_at = need;
    need += align4(8u + root_signature_size);

    std::vector<std::uint8_t> out(need, 0);
    std::memcpy(out.data(), p, SCARAB_COOKED_PSO_DXBC_HEADER_SIZE);
    auto wr_u32 = [&](std::size_t o, std::uint32_t v) {
        out[o] = (std::uint8_t)v; out[o + 1] = (std::uint8_t)(v >> 8);
        out[o + 2] = (std::uint8_t)(v >> 16); out[o + 3] = (std::uint8_t)(v >> 24);
    };
    wr_u32(24, (std::uint32_t)need);
    wr_u32(28, n + 1);

    std::size_t at = header;
    for (std::uint32_t i = 0; i < n; ++i) {
        wr_u32(SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (std::size_t)i * 4u, (std::uint32_t)at);
        std::memcpy(out.data() + at, p + parts[i].offset, 8u + parts[i].size);
        at += align4(8u + parts[i].size);
    }
    wr_u32(SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (std::size_t)n * 4u, (std::uint32_t)rts_at);
    wr_u32(rts_at, SCARAB_COOKED_PSO_FOURCC_RTS0);
    wr_u32(rts_at + 4, (std::uint32_t)root_signature_size);
    std::memcpy(out.data() + rts_at + 8, root_signature, root_signature_size);

    void* copy = std::malloc(need);
    if (!copy) return 18;
    std::memcpy(copy, out.data(), need);
    if (out_bound_blob) *out_bound_blob = copy;
    if (out_bound_blob_size) *out_bound_blob_size = need;
    return 0;
}

extern "C" const char* scarab_shader_chain_status(void) {
    return "shader chain: FSSM unwrap=done; interface + IR->HLSL emit=done in the "
           "layer (body covers a measured opcode subset, docs/shader-phase1.md); "
           "HLSL->DXIL=done through dxcompiler; coverage=the body emitter, which is "
           "what the per-shader refusals name; binding attach=done (a host root "
           "signature onto the container); root-signature synthesis=needs a "
           "reference blob to be measured against";
}

extern "C" const char* scarab_shader_refusal_text(int code) {
    if (code >= 1 && code <= 6)
        return "refused: not a parseable FSSM container (see scarab_shader_unwrap)";
    if (code == 10)
        return "refused: no RDNA2 -> DXIL translator is wired into this seam yet. "
               "The corpus decodes with this repo's own decoder (25,321/25,321), "
               "but the upstream recompiler front end that would emit DXIL rejects "
               "RDNA2 native VOP3 source modifiers (docs/isa/decoder-gap.md), and "
               "the IR -> HLSL body emitter covers a measured opcode subset "
               "(docs/shader-phase1.md).";
    if (code == 11)
        return "refused: no host root signature was supplied, so the shader cannot "
               "be bound (scarab_shader_synthesise_bindings)";
    if (code == 12)
        return "refused: the IR -> HLSL emitter does not model an instruction in "
               "this shader yet (docs/shader-phase1.md, stage 3); the refusal names "
               "the family and opcode in the build log";
    if (code == 13)
        return "refused: the compiler produced no container from the emitted HLSL "
               "(gate G6's DXC path)";
    if (code == 14)
        return "refused: the microcode arrived without its interface. Translation "
               "needs the console container (ISG1/OSG1), not the bare FSSM payload; "
               "which of the two the title hands over is docs/ROADMAP.md Q3";
    if (code == 15)
        return "refused: the payload is not a DXBC container, so there is no part "
               "table to attach a root signature to";
    if (code == 16)
        return "refused: the container already carries a root signature ('RTS0'); "
               "replacing one silently would change the host contract";
    if (code == 17)
        return "refused: the container is signed, and attaching a part would "
               "invalidate its checksum";
    if (code == 18)
        return "refused: no memory to build the bound container";
    return "refused: the shader chain produced no blob";
}

// The verified tail structure after the code region:
//   code_end            s_code_end (0xBF9F0000) padding words
//   +padding            the binding region (variable length, layout not decoded)
//   +4                  u32 0xFFFFFFFF marker
//   +8                  u32 0, u16 0, u16 nameLength
//   +                   name bytes
// Verified against every FSSM payload in hand and against docs/fssm-analysis.md;
// tools/fssm_bindings.py is the same extraction in Python.

// The tail after the code region, with the trailing s_code_end padding stripped.
// `marker` is the byte offset of the name record's 0xFFFFFFFF marker within
// `body`, which is therefore also the binding region's byte length.
struct Tail {
    const std::uint8_t* body;
    std::size_t body_len;
    std::size_t marker;
};

// Resolve the tail and the name marker. false when the payload is not a
// recognizable FSSM with a name record. Shared by the manifest and the stage map
// so the two can never disagree about the boundaries.
static bool find_tail(const std::uint8_t* p, std::size_t fssm_size, Tail& t) {
    if (!p || fssm_size < 0xF8 || rd_u32(p) != kFssmMagic) return false;
    const std::uint64_t code_off = rd_u64(p + 0xC0);
    const std::uint64_t code_end = resolve_code_end(p, fssm_size, code_off, rd_u64(p + 0xC8));
    if (code_end > fssm_size || code_end < code_off + kCodeSubHeaderBytes) return false;

    const std::uint8_t* tail = p + code_end;
    const std::size_t tail_len = (std::size_t)(fssm_size - code_end);
    std::size_t pad = 0;
    while (pad * 4 + 4 <= tail_len && rd_u32(tail + pad * 4) == kCodeEnd) ++pad;

    t.body = tail + pad * 4;
    t.body_len = tail_len - pad * 4;
    t.marker = (std::size_t)-1;
    for (std::size_t i = 0; i + 4 <= t.body_len; i += 4) {
        if (rd_u32(t.body + i) == 0xFFFFFFFFu) { t.marker = i; break; }
    }
    return t.marker != (std::size_t)-1 && t.marker + 12 <= t.body_len;
}

// The length-prefixed shader name from the tail. nullptr on failure.
static const char* tail_name(const std::uint8_t* p, std::size_t fssm_size,
                             char* out, std::size_t out_capacity) {
    Tail t;
    if (!out || out_capacity == 0 || !find_tail(p, fssm_size, t)) return nullptr;
    const std::uint16_t name_len = (std::uint16_t)(t.body[t.marker + 10] |
                                                   ((std::uint16_t)t.body[t.marker + 11] << 8));
    if (t.marker + 12 + name_len > t.body_len) return nullptr;
    const std::size_t copy = name_len < out_capacity - 1 ? name_len : out_capacity - 1;
    std::memcpy(out, t.body + t.marker + 12, copy);
    out[copy] = '\0';
    return out;
}

extern "C" int scarab_shader_binding_manifest(const void* fssm, std::size_t fssm_size,
                                              char* out, std::size_t out_capacity) {
    if (out && out_capacity) out[0] = '\0';
    if (!out || out_capacity < 16) return 1;
    const std::uint8_t* p = (const std::uint8_t*)fssm;
    char name[128] = {0};
    Tail t;
    if (!tail_name(p, fssm_size, name, sizeof(name)) || !find_tail(p, fssm_size, t)) return 2;

    const std::uint64_t code_off = rd_u64(p + 0xC0);
    const std::uint64_t code_end = resolve_code_end(p, fssm_size, code_off, rd_u64(p + 0xC8));
    std::snprintf(out, out_capacity,
                  "version=0x%x stage=%s code_words=%zu binding_bytes=%zu name=%s",
                  rd_u32(p + 4),
                  scarab_shader_stage_name(scarab_shader_stage_of(fssm, fssm_size)),
                  (std::size_t)((code_end - (code_off + kCodeSubHeaderBytes)) / 4),
                  t.marker, name);

    // The per-stage record decodes to real binding counts now (shader_record.h),
    // and the tail boundaries above stay the manifest's other half. Appended, not
    // substituted: on a payload without a readable record (like the seam fixture)
    // the line is exactly what it was before.
    {
        ScarabStageRecord recs[SCARAB_MAX_STAGE_RECORDS];
        std::size_t n = 0;
        char why[160];
        if (scarab_shader_records(fssm, fssm_size, recs, SCARAB_MAX_STAGE_RECORDS,
                                  &n, why, sizeof(why)) == SCARAB_RECORD_OK && n > 0) {
            std::size_t used = std::strlen(out);
            if (used + 80 < out_capacity)
                std::snprintf(out + used, out_capacity - used,
                              " record=%s root_entries=%u used_entries=%u",
                              recs[0].stage, recs[0].root_param_count,
                              recs[0].used_resource_count);
        }
    }
    return 0;
}

extern "C" const char* scarab_shader_stage_name(XtlShaderStage stage) {
    switch (stage) {
    case SCARAB_SHADER_STAGE_VS:  return "vs";
    case SCARAB_SHADER_STAGE_PS:  return "ps";
    case SCARAB_SHADER_STAGE_GS:  return "gs";
    case SCARAB_SHADER_STAGE_HS:  return "hs";
    case SCARAB_SHADER_STAGE_DS:  return "ds";
    case SCARAB_SHADER_STAGE_CS:  return "cs";
    case SCARAB_SHADER_STAGE_MS:  return "ms";
    case SCARAB_SHADER_STAGE_AS:  return "as";
    case SCARAB_SHADER_STAGE_RAY: return "ray";
    default:                      return "unknown";
    }
}

extern "C" XtlShaderStage scarab_shader_stage_of(const void* fssm, std::size_t fssm_size) {
    char name[128] = {0};
    if (!tail_name((const std::uint8_t*)fssm, fssm_size, name, sizeof(name)))
        return SCARAB_SHADER_STAGE_UNKNOWN;

    // The stage is the name's first '_'-delimited token. Mapping per the corpus
    // prefixes (docs/shader-library.md); anything unrecognised is UNKNOWN rather
    // than guessed.
    char tok[8] = {0};
    std::size_t i = 0;
    while (i < sizeof(tok) - 1 && name[i] && name[i] != '_') { tok[i] = name[i]; ++i; }
    tok[i] = '\0';

    struct { const char* p; XtlShaderStage s; } table[] = {
        {"VS", SCARAB_SHADER_STAGE_VS}, {"PS", SCARAB_SHADER_STAGE_PS},
        {"GS", SCARAB_SHADER_STAGE_GS}, {"HS", SCARAB_SHADER_STAGE_HS},
        {"DS", SCARAB_SHADER_STAGE_DS}, {"CS", SCARAB_SHADER_STAGE_CS},
        {"MS", SCARAB_SHADER_STAGE_MS}, {"MSNC", SCARAB_SHADER_STAGE_MS},
        {"MSR", SCARAB_SHADER_STAGE_MS}, {"APS", SCARAB_SHADER_STAGE_AS},
        {"AMS", SCARAB_SHADER_STAGE_AS}, {"AMSNC", SCARAB_SHADER_STAGE_AS},
    };
    for (const auto& e : table) {
        if (std::strcmp(tok, e.p) == 0) return e.s;
    }
    return SCARAB_SHADER_STAGE_UNKNOWN;
}
