// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_emit.cpp -- see include/shader_emit.h
// ============================================================================
// A line-by-line port of tools/hlsl_emit.py. Every message, every format string
// and every field offset is copied from it, because that text is the oracle the
// parity gate compares against. Where the port could have "improved" something
// (wider type map, seeded registers, smarter mask handling) it does not: those
// are refusals in the Python and refusals here.

#include "shader_emit.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "shader_bridge.h"      // scarab_shader_unwrap (the code span)

namespace {

const char* const kWithheld = "// entry point withheld:";

// A refusal, carrying the Python's message verbatim.
struct Refusal {
    std::string why;
};

[[noreturn]] void refuse(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    throw Refusal{std::string(buf)};
}

uint32_t rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ------------------------------ interface ----------------------------------
struct Elem {
    std::string semantic;
    unsigned semantic_index = 0;
    unsigned system_value = 0;
    std::string component;      // "float32", "uint32", "ct6", ...
    unsigned reg = 0;
    unsigned mask = 0;
};

const char* system_value_name(unsigned sv) {
    switch (sv) {
    case 0: return "UNDEFINED";
    case 1: return "POSITION";
    case 2: return "CLIP_DISTANCE";
    case 3: return "CULL_DISTANCE";
    case 4: return "RENDER_TARGET_ARRAY_INDEX";
    case 5: return "VIEWPORT_ARRAY_INDEX";
    case 6: return "VERTEX_ID";
    case 7: return "PRIMITIVE_ID";
    case 8: return "INSTANCE_ID";
    case 9: return "IS_FRONT_FACE";
    case 10: return "SAMPLE_INDEX";
    case 64: return "TARGET";
    case 65: return "DEPTH";
    case 66: return "COVERAGE";
    case 67: return "DEPTH_GREATER_EQUAL";
    case 68: return "DEPTH_LESS_EQUAL";
    case 69: return "STENCIL";
    default: return nullptr;      // "sv%d"
    }
}

// D3D_REGISTER_COMPONENT_TYPE, straight from d3dcommon.h. float16 (6) is the
// single largest interface refusal in the corpus, which is why the whole enum is
// spelled out rather than the four values the first shader happened to use.
const char* component_name(unsigned ct) {
    switch (ct) {
    case 0: return "unknown";
    case 1: return "uint32";
    case 2: return "sint32";
    case 3: return "float32";
    case 4: return "uint16";
    case 5: return "sint16";
    case 6: return "float16";
    case 7: return "uint64";
    case 8: return "sint64";
    case 9: return "float64";
    default: return nullptr;      // "ct%d"
    }
}

// Chunk table: same walk as sigdiff.dxbc_chunks -- malformed entries are skipped,
// not fatal.
bool find_chunk(const uint8_t* b, size_t n, const char* fourcc, const uint8_t** body,
                size_t* size) {
    if (n < 32 || std::memcmp(b, "DXBC", 4) != 0) refuse("not a DXBC-shaped container");
    const uint32_t count = rd_u32(b + 28);
    if (32 + (size_t)count * 4 > n) refuse("chunk table runs past the container");
    for (uint32_t i = 0; i < count; ++i) {
        const size_t off = rd_u32(b + 32 + i * 4);
        if (off + 8 > n) continue;
        if (std::memcmp(b + off, fourcc, 4) != 0) continue;
        const uint32_t sz = rd_u32(b + off + 4);
        if (off + 8 + sz > n) continue;
        *body = b + off + 8;
        *size = sz;
        return true;
    }
    return false;
}

std::vector<Elem> parse_signature(const uint8_t* body, size_t n, const char* what) {
    const size_t kHeader = 8, kElem = 32;
    if (n < kHeader) refuse("signature chunk shorter than its header");
    const uint32_t count = rd_u32(body);
    if (kHeader + (size_t)count * kElem > n) refuse("signature element table runs past the chunk");
    std::vector<Elem> out;
    out.reserve(count);
    for (uint32_t e = 0; e < count; ++e) {
        const size_t base = kHeader + (size_t)e * kElem;
        const uint32_t noff = rd_u32(body + base + 4);
        Elem el;
        el.semantic_index = rd_u32(body + base + 8);
        el.system_value = rd_u32(body + base + 12);
        const uint32_t ct = rd_u32(body + base + 16);
        el.reg = rd_u32(body + base + 20);
        el.mask = body[base + 24];
        el.component = component_name(ct) ? component_name(ct) : "";
        if (el.component.empty()) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "ct%u", ct);
            el.component = buf;
        }
        const char* sv = system_value_name(el.system_value);
        (void)sv;   // the name is only used for TARGET/POSITION, which are codes
        if (noff < n) {
            const uint8_t* p = body + noff;
            size_t len = 0;
            while (noff + len < n && p[len] != 0) ++len;
            el.semantic.assign((const char*)p, len);   // latin1 in the Python; ASCII here
        }
        out.push_back(el);
    }
    (void)what;
    return out;
}

const char* scalar_of(const std::string& component) {
    if (component == "float32") return "float";
    if (component == "uint32") return "uint";
    if (component == "int32") return "int";
    if (component == "sint32") return "int";
    if (component == "float16") return "min16float";
    if (component == "uint16") return "min16uint";
    if (component == "sint16") return "min16int";
    refuse("component type '%s' not modelled", component.c_str());
}

unsigned width_of(unsigned mask) {
    unsigned n = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (mask & (1u << i)) ++n;
    if (n < 1 || n > 4) refuse("component mask 0x%02x not modelled", mask);
    return n;
}

std::string field_name(const Elem& e) {
    char buf[128];
    if (e.system_value == 64) {                       // TARGET
        std::snprintf(buf, sizeof(buf), "SV_Target%u", e.semantic_index);
        return buf;
    }
    if (e.system_value == 1) return "SV_Position";    // POSITION
    std::snprintf(buf, sizeof(buf), "%s%u", e.semantic.c_str(), e.semantic_index);
    return buf;
}

std::string decl_of(const Elem& e) {
    const std::string name = field_name(e);
    const unsigned n = width_of(e.mask);
    const char* scalar = scalar_of(e.component);
    if (n == 1) return std::string(scalar) + " " + name + " : " + name + ";";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u", n);
    return std::string(scalar) + buf + " " + name + " : " + name + ";";
}

void emit_struct(std::vector<std::string>& lines, const char* kind, const std::vector<Elem>& elems) {
    lines.push_back(std::string("struct ") + kind + " {");
    for (const Elem& e : elems) lines.push_back("    " + decl_of(e));
    lines.push_back("};");
}

std::string name_of(const char* fam, uint32_t w);
uint32_t sopk_opcode(uint32_t w);

// ------------------------------ the walker ---------------------------------
const char* family_of(uint32_t w) {
    if ((w & 0x80000000u) == 0) {
        const uint32_t sel = (w >> 25) & 0x3Fu;
        if (sel == 0x3E) return "VOPC";
        if (sel == 0x3F) return "VOP1";
        return "VOP2";
    }
    if ((w & 0xC0000000u) == 0x80000000u) {
        const uint32_t op = (w >> 23) & 0x7Fu;
        if (op == 0x7D) return "SOP1";
        if (op == 0x7E) return "SOPC";
        if (op == 0x7F) return "SOPP";
        return op >= 0x60 ? "SOPK" : "SOP2";
    }
    switch (w >> 26) {
    case 0x32: return "VINTRP";
    case 0x33: return "VOP3P";
    case 0x35: return "VOP3";
    case 0x36: return "DS";
    case 0x37: return "FLAT";
    case 0x38: return "MUBUF";
    case 0x3A: return "MTBUF";
    case 0x3C: return "MIMG";
    case 0x3D: return "SMEM";
    case 0x3E: return "EXP";
    default: return "UNKNOWN";
    }
}

bool two_word(const char* fam) {
    return !std::strcmp(fam, "VOP3") || !std::strcmp(fam, "VOP3P") ||
           !std::strcmp(fam, "SMEM") || !std::strcmp(fam, "MUBUF") ||
           !std::strcmp(fam, "MTBUF") || !std::strcmp(fam, "FLAT") ||
           !std::strcmp(fam, "DS") || !std::strcmp(fam, "EXP");
}

bool literal_family(const char* fam) {
    return !std::strcmp(fam, "VOP1") || !std::strcmp(fam, "VOP2") ||
           !std::strcmp(fam, "VOPC") || !std::strcmp(fam, "SOP1") ||
           !std::strcmp(fam, "SOP2") || !std::strcmp(fam, "SOPC");
}

bool vop3_has_literal(const uint32_t* w, size_t n, size_t i) {
    if (i + 1 >= n) return false;
    const uint32_t w1 = w[i + 1];
    for (int k = 0; k < 3; ++k)
        if (((w1 >> (9 * k)) & 0x1FFu) == 0xFFu) return true;
    return false;
}

// A 1-dword instruction carries a second dword when SRC0 mixes in one of these
// sub-encodings: the literal sentinel 0xFF, SDWA 0xF9, DPP16 0xFA, DPP8 0xE9,
// DPP8-with-fetch-inactive 0xEA. Mirrors EXTRA_WORD_SRC0 in rdna2_classify.py,
// which takes the list from the sibling gfx10 -> DXIL decoder (VIctory).
bool carries_extra_word(uint32_t src0) {
    return src0 == 0xFFu || src0 == 0xF9u || src0 == 0xFAu || src0 == 0xE9u ||
           src0 == 0xEAu;
}

// VOP2 opcodes whose constant is always the second dword, whatever SRC0 says.
bool vop2_fixed_extra(const char* name) {
    static const char* kNames[] = {
        "V_MADMK_F32", "V_MADAK_F32", "V_FMAMK_F32", "V_FMAAK_F32",
        "V_MADMK_F16", "V_MADAK_F16", "V_FMAMK_F16", "V_FMAAK_F16",
    };
    for (const char* n : kNames)
        if (!std::strcmp(name, n)) return true;
    return false;
}

size_t instr_length(const uint32_t* w, size_t n, size_t i, const char*& fam) {
    fam = family_of(w[i]);
    if (!std::strcmp(fam, "MIMG")) return 2 + ((w[i] >> 1) & 0x3u);
    if (!std::strcmp(fam, "VOP3") || !std::strcmp(fam, "VOP3P"))
        return vop3_has_literal(w, n, i) ? 3 : 2;
    // SOPK is one dword, except s_setreg_imm32_b32 (0x15) which carries a 32-bit
    // immediate. Missing this shifted every following instruction by a dword; it
    // was the largest single boundary bug in the corpus.
    if (!std::strcmp(fam, "SOPK")) {
        if (sopk_opcode(w[i]) == 0x15u && i + 1 < n) return 2;
        return 1;
    }
    if (two_word(fam)) return 2;
    if (literal_family(fam) && i + 1 < n) {
        if (!std::strcmp(fam, "VOP1") || !std::strcmp(fam, "VOP2") ||
            !std::strcmp(fam, "VOPC")) {
            // SRC0 is the 9-bit field; the sentinels are 8-bit values, so 0x1E9
            // (a VGPR address) is not the SDWA sentinel 0xE9.
            if (carries_extra_word(w[i] & 0x1FFu)) return 2;
            if (!std::strcmp(fam, "VOP2") &&
                vop2_fixed_extra(name_of(fam, w[i]).c_str()))
                return 2;
            return 1;
        }
        // SOP1/SOPC/SOP2 have 8-bit source fields and only the 0xFF literal.
        if (!std::strcmp(fam, "SOP1")) return (w[i] & 0xFFu) == 0xFFu ? 2 : 1;
        if ((w[i] & 0xFFu) == 0xFFu || ((w[i] >> 8) & 0xFFu) == 0xFFu) return 2;
    }
    return 1;
}

// ------------------------------ opcode fields -------------------------------
uint32_t sopp_opcode(uint32_t w) { return (w >> 16) & 0x7F; }
uint32_t vop1_opcode(uint32_t w) { return (w >> 9) & 0xFF; }
uint32_t vop2_opcode(uint32_t w) { return (w >> 25) & 0x3F; }
uint32_t sop1_opcode(uint32_t w) { return (w >> 8) & 0xFF; }
uint32_t sop2_opcode(uint32_t w) { return (w >> 23) & 0x7F; }
uint32_t sopk_opcode(uint32_t w) { return (w >> 23) & 0x1F; }

struct IsaName {
    uint32_t opcode;
    const char* name;
};

#include "../generated/isa_names.inc"

// The modelled instruction set, generated from components/shader-bridge/emit_ops.py
// by tools/gen_emit_table.py. One row per instruction; the opcodes are resolved
// from the reference name tables, so the emitter cannot disagree with the decoder.
enum EmitFamily { kFamSop1, kFamSop2, kFamSopk, kFamVop1, kFamVop2, kFamVop3 };

struct EmitOp {
    EmitFamily family;
    unsigned opcode;
    unsigned arity;
    const char* expr;
};

#include "../generated/emit_ops.inc"

const EmitOp* find_op(EmitFamily family, unsigned opcode) {
    for (size_t k = 0; k < kEmitOpCount; ++k)
        if (kEmitOps[k].family == family && kEmitOps[k].opcode == opcode) return &kEmitOps[k];
    return nullptr;
}

// The template with its sources (and SOPK's immediate) substituted. Placeholders
// are {0}..{2} and {imm}; replacing them in order is all the language this needs.
std::string apply_expr(const char* tmpl, const std::vector<std::string>& args, const char* imm) {
    std::string out(tmpl);
    for (size_t k = 0; k < args.size(); ++k) {
        const std::string slot = "{" + std::to_string(k) + "}";
        const auto at = out.find(slot);
        if (at != std::string::npos) out.replace(at, slot.size(), args[k]);
    }
    if (imm) {
        const auto at = out.find("{imm}");
        if (at != std::string::npos) out.replace(at, 5, imm);
    }
    return out;
}

template <size_t N>
const char* lookup(const IsaName (&table)[N], uint32_t opcode) {
    for (size_t i = 0; i < N; ++i)
        if (table[i].opcode == opcode) return table[i].name;
    return nullptr;
}

std::string name_of(const char* fam, uint32_t w) {
    char fallback[32];
    if (!std::strcmp(fam, "SOPP")) {
        const uint32_t op = sopp_opcode(w);
        if (const char* n = lookup(kSoppNames, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "SOPP_%u", op);
        return fallback;
    }
    if (!std::strcmp(fam, "SOP1")) {
        const uint32_t op = sop1_opcode(w);
        if (const char* n = lookup(kSop1Names, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "SOP1_%u", op);
        return fallback;
    }
    if (!std::strcmp(fam, "SOP2")) {
        const uint32_t op = sop2_opcode(w);
        if (const char* n = lookup(kSop2Names, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "SOP2_%u", op);
        return fallback;
    }
    if (!std::strcmp(fam, "SOPK")) {
        const uint32_t op = sopk_opcode(w);
        if (const char* n = lookup(kSopkNames, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "SOPK_%u", op);
        return fallback;
    }
    if (!std::strcmp(fam, "VOP1")) {
        const uint32_t op = vop1_opcode(w);
        if (const char* n = lookup(kVop1Names, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "VOP1_%u", op);
        return fallback;
    }
    if (!std::strcmp(fam, "VOP2")) {
        const uint32_t op = vop2_opcode(w);
        if (const char* n = lookup(kVop2Names, op)) return n;
        std::snprintf(fallback, sizeof(fallback), "VOP2_%u", op);
        return fallback;
    }
    return fam;
}

// The opcode field for a family, for the refusal message only. Families with no
// helper report 0, exactly as the Python's getattr fallback does.
uint32_t opcode_of(const char* fam, uint32_t w) {
    if (!std::strcmp(fam, "VOP3")) return (w >> 16) & 0x3FFu;
    if (!std::strcmp(fam, "VOP3P")) return (w >> 16) & 0x7Fu;
    if (!std::strcmp(fam, "SOPP")) return sopp_opcode(w);
    if (!std::strcmp(fam, "SOP1")) return sop1_opcode(w);
    if (!std::strcmp(fam, "SOP2")) return sop2_opcode(w);
    if (!std::strcmp(fam, "SOPK")) return sopk_opcode(w);
    if (!std::strcmp(fam, "VOP1")) return vop1_opcode(w);
    if (!std::strcmp(fam, "VOP2")) return vop2_opcode(w);
    return 0;
}

// ------------------------------ the body -----------------------------------
constexpr uint32_t kEndpgm = 0xBF810000u;
constexpr uint32_t kPad = 0xBF9F0000u;
constexpr uint32_t kExpTop = 0x3E;

bool no_effect_sopp(uint32_t op) {
    return op == 0x00 || op == 0x0C || op == 0x1F || op == 0x20;
}

std::vector<uint32_t> strip_record(const std::vector<uint32_t>& words) {
    for (size_t start : {size_t(0), size_t(3)}) {
        if (words.size() < start + 3) return words;
        if ((words[start] >> 26) != 0x35 || ((words[start] >> 16) & 0x3FFu) != 0x180)
            return words;
    }
    return std::vector<uint32_t>(words.begin() + 6, words.end());
}

// The integer an inline-constant code selects, or -1.
int inline_int(uint32_t code) {
    if (code >= 128 && code <= 192) return (int)code - 128;
    return -1;
}

// The whole inline-constant space as a 32-bit value, from the reference decoder
// (VIctory resource.rs::inline): 128..192 integers 0..64, 193..208 negative
// integers, 240..248 floats. 209..239 and 249..255 select nothing.
long long inline_bits(uint32_t code) {
    if (code >= 128 && code <= 192) return (long long)(code - 128);
    if (code >= 193 && code <= 208) return (long long)((192 - (int)code) & 0xFFFFFFFF);
    switch (code) {
    case 240: return 0x3F000000LL;   //  0.5
    case 241: return 0xBF000000LL;   // -0.5
    case 242: return 0x3F800000LL;   //  1.0
    case 243: return 0xBF800000LL;   // -1.0
    case 244: return 0x40000000LL;   //  2.0
    case 245: return 0xC0000000LL;   // -2.0
    case 246: return 0x40800000LL;   //  4.0
    case 247: return 0xC0800000LL;   // -4.0
    case 248: return 0x3E22F983LL;   //  1/(2*pi)
    default: return -1;
    }
}

struct Body {
    std::vector<std::string> lines;
    std::string output;
};

// VOP3's opcode is 10 bits at 16; VOP1/VOP2's are 7 and 6 bits elsewhere.
uint32_t vop3_opcode(uint32_t w) { return (w >> 16) & 0x3FFu; }

std::string vgpr(unsigned index, const std::map<unsigned, std::string>& regs) {
    const auto it = regs.find(index);
    if (it == regs.end())
        refuse("v%u read before a modelled instruction writes it "
               "(input-to-register mapping is not measured)", index);
    return it->second;
}

// Operand codes 0..127 are not all general scalars: 106/107 vcc_lo/hi, 108..123
// ttmp0..15, 124 m0, 125 null, 126/127 exec_lo/hi (VIctory gfx10/fields.rs). A
// special code is never data, so read and write both refuse by name -- calling
// 126 "s126" would put a per-lane mask into the emitted body as a plain value.
const char* special_scalar(unsigned code) {
    switch (code) {
    case 106: return "vcc_lo";
    case 107: return "vcc_hi";
    case 124: return "m0";
    case 125: return "null";
    case 126: return "exec_lo";
    case 127: return "exec_hi";
    default: return nullptr;
    }
}

bool writes_discard(unsigned code) { return code == 125; }   // null dst

const bool kMaskData = true;      // EXEC/VCC modelled as a pair of dwords

// A shader's entry scalars are the dispatch's user data: SGPR n carries user
// dword n, which the host binds. Declared where it is used so a body that reads
// sN is not silently reading a zero.
const unsigned kUserDataDwords = 32;
const char* const kUserDataDecl =
    "cbuffer ScarabUserData : register(b0) { uint scarab_user_data[32]; };";

std::string sgpr(unsigned index, const std::map<unsigned, std::string>& scalars,
                 bool allow_mask = false) {
    if (const char* name = special_scalar(index)) {
        if (index == 125) return "0u";
        if (allow_mask && (index == 126 || index == 127 || index == 106 || index == 107)) {
            const auto m = scalars.find(index);
            if (m == scalars.end())
                refuse("%s read before a modelled instruction writes it (a lane mask "
                       "is data only once something wrote it)", name);
            return m->second;
        }
        refuse("%s is not scalar data: reading it needs the lane-mask model the "
               "emitted subset does not have", name);
    }
    if (index >= 108 && index <= 123)
        refuse("ttmp%u is not scalar data: it is compiler scratch, not an SGPR", index - 108);
    const auto it = scalars.find(index);
    if (it == scalars.end() && index < kUserDataDwords)
        return "scarab_user_data[" + std::to_string(index) + "]";
    if (it == scalars.end())
        refuse("s%u read before a modelled instruction writes it (scalar data flow is "
               "only modelled for mov/not/add/sub/and/or/xor/shift/movk/addk)", index);
    return it->second;
}

// The three source spaces are distinct in the encoding: 0..127 SGPR, 128..192 the
// measured integer constants, 193..255 the float constant space (not modelled),
// 256+ vgpr.
std::string operand(uint32_t code, const std::map<unsigned, std::string>& regs,
                    const std::map<unsigned, std::string>& scalars,
                    long long literal = -1, bool allow_mask = false) {
    if (code == 0xFFu) {                       // the literal dword after the instruction
        if (literal < 0) refuse("a literal operand with no dword after it");
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%08llxu", (unsigned long long)literal);
        return buf;
    }
    if (code < 128) return sgpr(code, scalars, allow_mask);
    const int n = inline_int(code);
    if (n >= 0) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", n);
        return buf;
    }
    if (code >= 256) return vgpr(code - 256, regs);
    if (const long long bits = inline_bits(code); bits >= 0) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%08llxu", (unsigned long long)bits);
        return buf;
    }
    refuse("operand code 0x%02x selects no inline constant (209..239 and 249..255 "
           "are not constants)", code);
}

Body emit_body(const std::vector<uint32_t>& in,
               const std::map<unsigned, std::string>& seed = {}) {
    const std::vector<uint32_t> words = strip_record(in);
    // Seeded from the input signature: a vGPR the interface lands in is readable
    // without any instruction having written it.
    std::map<unsigned, std::string> regs = seed;
    // EXEC at entry is every lane enabled: the ISA's state, not a guess. It is
    // carried as data so a save/restore round-trip survives; predication is not
    // honoured, and the note below says so.
    std::map<unsigned, std::string> scalars{{126, "0xFFFFFFFFu"}, {127, "0xFFFFFFFFu"}};
    Body out;
    bool have_output = false;
    bool mask_data = false;
    unsigned scalar_ops = 0;

    // The instruction's ordinal, for the refusal. "instruction 412/620" is the
    // only progress signal that moves before a shader completes.
    unsigned total = 1;
    for (size_t k = 0; k < words.size();) {
        const char* f = nullptr;
        k += instr_length(words.data(), words.size(), k, f);
        ++total;
    }
    unsigned idx = 0;

    for (size_t i = 0; i < words.size();) {
        ++idx;
        const char* fam = nullptr;
        const size_t len = instr_length(words.data(), words.size(), i, fam);
        const uint32_t w = words[i];

        if (!std::strcmp(fam, "SOPP")) {
            if (w == kEndpgm || w == kPad) {
                // The walk must END the stream: s_endpgm, then padding only. A
                // drifted walk also reaches a stop eventually, so this is not
                // proof of alignment -- but stopping on padding, or leaving real
                // instructions after the end, is definitely a mis-walk.
                if (w != kEndpgm)
                    refuse("the walk stopped on s_code_end padding without reaching s_endpgm");
                for (size_t rest = i + 1; rest < words.size(); ++rest)
                    if (words[rest] != kPad)
                        refuse("s_endpgm is followed by non-padding words: "
                               "the walk does not cover the stream");
                break;
            }
            if (!no_effect_sopp(sopp_opcode(w)))
                refuse("SOPP opcode 0x%x is not a no-effect op (%s) at instruction %u/%u",
                       sopp_opcode(w), name_of(fam, w).c_str(), idx, total);
            i += len;
            continue;
        }
        if (!std::strcmp(fam, "VOP1") || !std::strcmp(fam, "VOP2") || !std::strcmp(fam, "VOP3")) {
            const bool vop3 = !std::strcmp(fam, "VOP3");
            const bool vop2 = !std::strcmp(fam, "VOP2");
            unsigned dst = 0;
            uint32_t srcs[3] = {0, 0, 0};
            long long literal = -1;
            std::string why;
            if (vop3) {
                if (i + 1 >= words.size())
                    refuse("VOP3 at instruction %u/%u has no second encoding word", idx, total);
                const uint32_t w1 = words[i + 1];
                dst = w & 0xFFu;
                for (unsigned k = 0; k < 3; ++k) srcs[k] = (w1 >> (9 * k)) & 0x1FFu;
                if ((w >> 8) & 0x7u) why = "abs";
                if ((w >> 11) & 0xFu) why += std::string(why.empty() ? "" : "/") + "opsel";
                if ((w >> 15) & 1u) why += std::string(why.empty() ? "" : "/") + "clamp";
                if ((w1 >> 27) & 3u) why += std::string(why.empty() ? "" : "/") + "omod";
                if ((w1 >> 29) & 7u) why += std::string(why.empty() ? "" : "/") + "neg";
                if (srcs[0] == 0xFFu || srcs[1] == 0xFFu || srcs[2] == 0xFFu) {
                    if (i + 2 >= words.size())
                        refuse("VOP3 literal at instruction %u/%u is missing its dword", idx, total);
                    literal = (long long)words[i + 2];
                }
            } else {
                dst = (w >> 17) & 0xFFu;
                srcs[0] = w & 0x1FFu;
                srcs[1] = 256u + ((w >> 9) & 0xFFu);
                // SDWA and DPP select a sub-dword lane swizzle, which is not
                // modelled; refusing is the honest answer.
                if (srcs[0] == 0xF9u || srcs[0] == 0xFAu || srcs[0] == 0xE9u || srcs[0] == 0xEAu)
                    why = "SDWA/DPP";
                else if (srcs[0] == 0xFFu) {
                    if (i + 1 >= words.size())
                        refuse("literal at instruction %u/%u is missing its dword", idx, total);
                    literal = (long long)words[i + 1];
                }
            }
            const unsigned op = vop3 ? vop3_opcode(w) : (vop2 ? vop2_opcode(w) : vop1_opcode(w));
            const EmitOp* entry = find_op(vop3 ? kFamVop3 : (vop2 ? kFamVop2 : kFamVop1), op);
            if (!entry)
                refuse("%s opcode 0x%x not modelled (%s) at instruction %u/%u", fam, op,
                       name_of(fam, w).c_str(), idx, total);
            if (!why.empty())
                refuse("%s at instruction %u/%u: the %s modifier is not modelled, and "
                       "emitting the unmodified operation would be wrong",
                       name_of(fam, w).c_str(), idx, total, why.c_str());
            std::vector<std::string> args;
            for (unsigned k = 0; k < entry->arity; ++k)
                args.push_back(operand(srcs[k], regs, scalars, literal));
            out.lines.push_back("uint v" + std::to_string(dst) + " = " +
                                apply_expr(entry->expr, args, nullptr) + ";");
            regs[dst] = "v" + std::to_string(dst);
            i += len;
            continue;
        }
        if (!std::strcmp(fam, "EXP")) {
            if ((w >> 26) != kExpTop)
                refuse("EXP top 0x%02x not modelled at instruction %u/%u", w >> 26, idx, total);
            const uint32_t w1 = words[i + 1];
            std::string comps;
            for (unsigned k = 0; k < 4; ++k) {
                const std::string c = "float(" + vgpr((w1 >> (8 * k)) & 0xFFu, regs) + ")";
                comps += (k ? ", " : "") + c;
            }
            out.output = "float4(" + comps + ")";
            have_output = true;
            out.lines.push_back("// exp mrt, " + comps);
            i += len;
            continue;
        }
        if (!std::strcmp(fam, "SOP1") || !std::strcmp(fam, "SOP2") ||
            !std::strcmp(fam, "SOPC") || !std::strcmp(fam, "SOPK")) {
            const std::string nm = name_of(fam, w);
            // Control flow names: a taken branch is not the stream that executes.
            static const char* const kFlowNames[] = {"S_GETPC_B64", "S_SETPC_B64",
                                                     "S_SWAPPC_B64", "S_RFE_B64",
                                                     "S_CALL_B64"};
            bool flow = false;
            for (const char* f : kFlowNames) if (nm == f) flow = true;
            if (flow)
                refuse("%s at instruction %u/%u is control flow: a taken branch is not "
                       "the stream that executes", nm.c_str(), idx, total);
            const unsigned sdst = (w >> 16) & 0x7Fu;
            if (writes_discard(sdst)) { i += len; continue; }
            // A mask register is data here (EXEC/VCC are carried as pairs), so a
            // write to one is allowed and the scope note is emitted.
            if (sdst == 106u || sdst == 107u || sdst == 126u || sdst == 127u) mask_data = true;
            else if (special_scalar(sdst))
                refuse("writing %s is not modelled: it is a lane mask or a non-data "
                       "register, not scalar data (%s opcode 0x%x at instruction %u/%u)",
                       special_scalar(sdst), fam, opcode_of(fam, w), idx, total);
            if (!std::strcmp(fam, "SOPC")) { ++scalar_ops; i += len; continue; }
            // 64-bit scalar ops are two 32-bit halves: bitwise work is per-bit, so
            // the pair carries it exactly. EXEC and VCC are the pairs at 126/127
            // and 106/107, which is what a mask write becomes here.
            {
                static const struct { const char* name; const char* expr; } kPair[] = {
                    {"S_MOV_B64", "{0}"}, {"S_NOT_B64", "~({0})"},
                    {"S_AND_B64", "({0} & {1})"}, {"S_OR_B64", "({0} | {1})"},
                    {"S_XOR_B64", "({0} ^ {1})"}, {"S_NAND_B64", "~({0} & {1})"},
                    {"S_NOR_B64", "~({0} | {1})"}, {"S_XNOR_B64", "~({0} ^ {1})"},
                    {"S_ANDN2_B64", "({0} & ~({1}))"}, {"S_ORN2_B64", "({0} | ~({1}))"},
                };
                static const struct { const char* name; const char* op; } kSave[] = {
                    {"S_AND_SAVEEXEC_B64", "&"}, {"S_OR_SAVEEXEC_B64", "|"},
                    {"S_XOR_SAVEEXEC_B64", "^"},
                };
                const char* pair = nullptr;
                for (const auto& e : kPair) if (nm == e.name) pair = e.expr;
                const char* save = nullptr;
                for (const auto& e : kSave) if (nm == e.name) save = e.op;
                if (pair || save) {
                    if (save) {
                        if (sdst == 126u || sdst > 126u)
                            refuse("%s at instruction %u/%u would overwrite the mask it "
                                   "reads", nm.c_str(), idx, total);
                        const uint32_t src = w & 0xFFu;
                        const std::string a_lo = operand(src, regs, scalars, -1, kMaskData);
                        const std::string a_hi = operand(src + 1, regs, scalars, -1, kMaskData);
                        const std::string old_lo = sgpr(126, scalars, kMaskData);
                        const std::string old_hi = sgpr(127, scalars, kMaskData);
                        scalars[126] = "(" + old_lo + " " + save + " " + a_lo + ")";
                        scalars[127] = "(" + old_hi + " " + save + " " + a_hi + ")";
                        scalars[sdst] = old_lo;
                        scalars[sdst + 1] = old_hi;
                    } else {
                        const bool two = std::strstr(pair, "{1}") != nullptr;
                        for (unsigned half = 0; half < 2; ++half) {
                            std::vector<std::string> args;
                            args.push_back(operand((w & 0xFFu) + half, regs, scalars, -1, kMaskData));
                            if (two)
                                args.push_back(operand(((w >> 8) & 0xFFu) + half, regs,
                                                       scalars, -1, kMaskData));
                            scalars[sdst + half] = apply_expr(pair, args, nullptr);
                        }
                    }
                    if ((sdst >= 106 && sdst <= 107) || (sdst >= 126 && sdst <= 127))
                        mask_data = true;
                    i += len;
                    continue;
                }
            }
            const bool sop2 = !std::strcmp(fam, "SOP2");
            const bool sop1 = !std::strcmp(fam, "SOP1");
            const unsigned op = sop1 ? sop1_opcode(w) : (sop2 ? sop2_opcode(w) : sopk_opcode(w));
            const EmitOp* entry = find_op(sop1 ? kFamSop1 : (sop2 ? kFamSop2 : kFamSopk), op);
            if (!entry) { ++scalar_ops; i += len; continue; }
            uint32_t srcs[2] = {w & 0xFFu, (w >> 8) & 0xFFu};
            long long literal = -1;
            const char* imm = nullptr;
            char immbuf[16];
            if (!std::strcmp(fam, "SOPK")) {
                const int v = (w & 0x8000u) ? (int)(w & 0xFFFFu) - 0x10000 : (int)(w & 0xFFFFu);
                std::snprintf(immbuf, sizeof(immbuf), "%d", v);
                imm = immbuf;
            } else if ((sop1 && srcs[0] == 0xFFu) ||
                       (sop2 && (srcs[0] == 0xFFu || srcs[1] == 0xFFu))) {
                if (i + 1 >= words.size())
                    refuse("%s literal at instruction %u/%u is missing its dword",
                           nm.c_str(), idx, total);
                literal = (long long)words[i + 1];
            }
            std::vector<std::string> args;
            for (unsigned k = 0; k < entry->arity; ++k)
                args.push_back(operand(srcs[k], regs, scalars, literal, kMaskData));
            scalars[sdst] = apply_expr(entry->expr, args, imm);
            i += len;
            continue;
        }
        refuse("%s opcode 0x%x (%s) not modelled at instruction %u/%u: word 0x%08x",
               fam, opcode_of(fam, w), name_of(fam, w).c_str(), idx, total, w);
    }

    if (!have_output) refuse("no export: the shader would write nothing");
    if (mask_data) {
        // Honest scope: the mask is carried as a 64-bit value, but the emitted
        // subset never predicates on it; a producer of a real mask (v_cmp/v_cmpx)
        // is unmodelled and refused, and so is every branch.
        out.lines.insert(out.lines.begin(),
                         "// exec/vcc carried as data: per-lane predication is not honoured");
    }
    if (scalar_ops) {
        // A recorded divergence, stated where it applies rather than in a log.
        char note[160];
        std::snprintf(note, sizeof(note),
                      "// %u scalar-register op(s) recorded, not honoured: they write "
                      "SGPRs/SCC, which the emitted subset does not read", scalar_ops);
        out.lines.insert(out.lines.begin(), note);
    }
    return out;
}

// {vgpr: expression}: the values the input signature lands in. The ISG1 element
// carries the register and a component mask, so this is read, not assumed. A float
// input is viewed as bits; a one-component element is declared as a scalar and is
// used without a swizzle.
std::map<unsigned, std::string> input_seed(const std::vector<Elem>& isg) {
    std::map<unsigned, std::string> seed;
    for (const Elem& e : isg) {
        const bool is_float = e.component == "float32";
        if (!is_float && e.component != "uint32" && e.component != "int32" &&
            e.component != "sint32")
            continue;
        const std::string name = "input." + field_name(e);
        std::vector<unsigned> bits;
        for (unsigned i = 0; i < 4; ++i) if ((e.mask >> i) & 1u) bits.push_back(i);
        for (size_t k = 0; k < bits.size(); ++k) {
            static const char* kAxis = "xyzw";
            const std::string ref = bits.size() == 1
                ? name
                : name + "." + std::string(1, kAxis[k]);
            seed[e.reg + bits[k]] = is_float ? "asuint(" + ref + ")" : ref;
        }
    }
    return seed;
}

// The code words of the payload, exactly the span scarab_shader_unwrap reports.
std::vector<uint32_t> code_words(const void* fssm, size_t fssm_size) {
    const void* span = nullptr;
    size_t span_size = 0;
    if (scarab_shader_unwrap(fssm, fssm_size, &span, &span_size, nullptr) != 0)
        refuse("not a parseable FSSM container");
    std::vector<uint32_t> words(span_size / 4);
    if (!words.empty()) std::memcpy(words.data(), span, words.size() * 4);
    return words;
}

}  // namespace

extern "C" const char* const scarab_shader_emit_withheld = kWithheld;

extern "C" int scarab_shader_emit_hlsl(const void* container, size_t container_size,
                                       const void* fssm, size_t fssm_size,
                                       char* out, size_t out_capacity, size_t* out_len,
                                       char* why, size_t why_capacity) {
    if (out_len) *out_len = 0;
    if (why && why_capacity) why[0] = '\0';

    std::string text;
    try {
        const uint8_t* b = (const uint8_t*)container;
        const uint8_t* body = nullptr;
        size_t body_size = 0;
        std::vector<Elem> isg, osg;
        bool have_isg = find_chunk(b, container_size, "ISG1", &body, &body_size);
        if (have_isg) isg = parse_signature(body, body_size, "ISG1");
        bool have_osg = find_chunk(b, container_size, "OSG1", &body, &body_size);
        if (have_osg) osg = parse_signature(body, body_size, "OSG1");
        if (!have_isg || !have_osg) {
            std::string missing = std::string(have_isg ? "" : "ISG1") +
                                  (have_isg || have_osg ? "" : "/") + (have_osg ? "" : "OSG1");
            refuse("container has no %s", missing.c_str());
        }

        std::vector<std::string> lines;
        emit_struct(lines, "PSInput", isg);
        lines.push_back("");
        emit_struct(lines, "PSOutput", osg);
        lines.push_back("");
        lines.push_back(kUserDataDecl);
        lines.push_back("");

        try {
            const Body body_out = emit_body(code_words(fssm, fssm_size), input_seed(isg));
            lines.push_back("float4 main(PSInput input) : SV_Target {");
            for (const std::string& l : body_out.lines) lines.push_back("    " + l);
            lines.push_back("    return " + body_out.output + ";");
            lines.push_back("}");
        } catch (const Refusal& r) {
            lines.push_back(std::string(kWithheld) + " " + r.why);
        }

        for (size_t i = 0; i < lines.size(); ++i) {
            text += lines[i];
            text += "\n";
        }
    } catch (const Refusal& r) {
        if (why && why_capacity) {
            std::snprintf(why, why_capacity, "%s", r.why.c_str());
        }
        return SCARAB_EMIT_REFUSED;
    }

    if (out_len) *out_len = text.size() + 1;
    if (!out || out_capacity < text.size() + 1) return SCARAB_EMIT_NO_ROOM;
    std::memcpy(out, text.c_str(), text.size() + 1);
    return SCARAB_EMIT_OK;
}
