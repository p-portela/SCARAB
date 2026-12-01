// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_isa.cpp -- the shared gfx10 decode layer (see shader_isa.h)
// ===========================================================================
// Moved verbatim out of shader_emit.cpp on 2026-12-01 so the IR and the emitter
// share one boundary model. Nothing here changed in the move; G16 is the proof.

#include "shader_isa.h"

#include <cstdio>
#include <cstring>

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

namespace {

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

}  // namespace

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

namespace {

struct IsaName {
    uint32_t opcode;
    const char* name;
};

#include "../generated/isa_names.inc"

template <size_t N>
const char* lookup(const IsaName (&table)[N], uint32_t opcode) {
    for (size_t i = 0; i < N; ++i)
        if (table[i].opcode == opcode) return table[i].name;
    return nullptr;
}

}  // namespace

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

// VOP3's opcode is 10 bits at 16; VOP1/VOP2's are 7 and 6 bits elsewhere.
uint32_t vop3_opcode(uint32_t w) { return (w >> 16) & 0x3FFu; }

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
