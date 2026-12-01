// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_isa.h -- the gfx10 decode layer the emitter and the IR share
// ===========================================================================
// Instruction family, boundaries, names, opcode fields and the constant space.
// One implementation on purpose: the emitter and the IR must not be able to
// disagree about where an instruction ends. A length model that differs between
// two consumers of the same bytes is the bug class every corpus gate here exists
// to catch, and it is invisible until a stream is re-split.
//
// Moved out of shader_emit.cpp on 2026-12-01, when the IR landed. The emitter's
// emitted text is unchanged by the move and gate G16 (byte-parity with
// tools/hlsl_emit.py) is what proves it.

#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// The family a dword starts, as the corpus classifier names it ("VOP3", "SOPP",
// ...). "UNKNOWN" for a dword that starts no known family.
const char* family_of(uint32_t w);

// The length in dwords of the instruction starting at w[i], plus its family.
// Mirrors rdna2_classify.instr_length, which gate G17 holds to the reference
// decoder's rule on every stream.
size_t instr_length(const uint32_t* w, size_t n, size_t i, const char*& fam);

// Opcode fields, one helper per family.
uint32_t sopp_opcode(uint32_t w);
uint32_t vop1_opcode(uint32_t w);
uint32_t vop2_opcode(uint32_t w);
uint32_t sop1_opcode(uint32_t w);
uint32_t sop2_opcode(uint32_t w);
uint32_t sopk_opcode(uint32_t w);
uint32_t vop3_opcode(uint32_t w);

// The mnemonic for an instruction, or a "FAMILY_<opcode>" fallback.
std::string name_of(const char* fam, uint32_t w);

// The opcode field for a family, for messages. 0 for families with no helper,
// exactly as the Python's getattr fallback does.
uint32_t opcode_of(const char* fam, uint32_t w);

// The integer an inline-constant code selects, or -1.
int inline_int(uint32_t code);

// The whole inline-constant space as a 32-bit value, from the reference decoder:
// 128..192 integers 0..64, 193..208 negative integers, 240..248 floats. 209..239
// and 249..255 select nothing (-1).
long long inline_bits(uint32_t code);

// The name of a special scalar code (vcc/m0/null/exec), or nullptr for a
// general SGPR.
const char* special_scalar(unsigned code);
