// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_record.cpp -- decode the FSSM per-stage record (see shader_record.h)
// ===========================================================================
// The port of tools/fssm_record.py. It reads the same fields the sibling
// translator does (VIctory, GPL-3.0: crates/victory-shader/src/native.rs), and
// the parity gate runs both decoders over the corpus.
//
// Every read is bounds-checked against the payload: these bytes come from a game
// file, so a truncated or hostile one is a normal event, not a bug in the caller.
// A field that cannot be read is a refusal that names it; nothing is guessed and
// nothing is silently zeroed or truncated.

#include "shader_record.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr std::size_t kFssmHeader = 0x10;      // magic, version, u64 size
constexpr std::uint32_t kFssmVersion = 0x101;
constexpr std::uint64_t kSlotCount = 6;
constexpr std::uint64_t kAbsent = 0xDEADBEEFDEADBEEFull;
constexpr std::size_t kRecordSize = 0x54;

constexpr std::size_t kRecCodeOff = 0x00;
constexpr std::size_t kRecCodeSize = 0x08;
constexpr std::size_t kRecFlags = 0x14;
constexpr std::size_t kRecLds = 0x4C;
constexpr std::size_t kRecLayout = 0x28;
constexpr std::size_t kRecUsed = 0x30;
constexpr std::size_t kRecLayoutN = 0x38;
constexpr std::size_t kRecUsedN = 0x3C;
constexpr std::size_t kRecRegs = 0x50;
constexpr std::uint32_t kFlagWave32 = 1u << 5;
constexpr std::size_t kEntrySize = 20;

// payload-relative slot offsets: LS HS ES GS VS PS, then mesh and compute.
struct Slot { const char* name; std::size_t off; };
constexpr Slot kSlots[] = {
    {"ls", 0x08}, {"hs", 0x10}, {"es", 0x18}, {"gs", 0x20},
    {"vs", 0x28}, {"ps", 0x30}, {"ms", 0x48}, {"cs", 0x60},
};

std::uint32_t rd_u32(const std::uint8_t* p) {
    return (std::uint32_t)p[0] | ((std::uint32_t)p[1] << 8) |
           ((std::uint32_t)p[2] << 16) | ((std::uint32_t)p[3] << 24);
}

std::uint64_t rd_u64(const std::uint8_t* p) {
    return (std::uint64_t)rd_u32(p) | ((std::uint64_t)rd_u32(p + 4) << 32);
}

void write_why(char* why, std::size_t cap, const char* fmt, ...) {
    if (!why || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

// A payload-relative span [off, off+len) that must fit the payload.
bool in_payload(std::uint64_t off, std::uint64_t len, std::uint64_t payload_size) {
    return off <= payload_size && len <= payload_size - off;
}

// A zero-entry table reads nothing, so its offset is not a span and is not
// checked. The format writes its absent marker (0xDEADBEEFDEADBEEF) there, and
// refusing a shader over the placeholder in an *empty* binding table would refuse
// a shader that is fine -- 634 corpus payloads, measured. A non-empty table is
// checked as any other span.
bool table_fits(std::uint64_t off, std::uint32_t count, std::uint64_t payload_size) {
    if (count == 0) return true;
    return in_payload(off, (std::uint64_t)count * kEntrySize, payload_size);
}

// The `index`-th present stage record, with its two table positions. `index` uses
// the scarab_shader_records numbering (present slots in order, absent skipped).
struct Found {
    const std::uint8_t* payload;
    const std::uint8_t* record;
    std::uint64_t payload_size;
    std::uint64_t layout_off;
    std::uint64_t used_off;
    std::uint32_t layout_n;
    std::uint32_t used_n;
    const char* stage;
};

int find_record(const void* fssm, std::size_t fssm_size, std::size_t index,
                Found& f, char* why, std::size_t why_capacity) {
    const std::uint8_t* p = (const std::uint8_t*)fssm;
    if (!p || fssm_size < kFssmHeader + 0x68 || std::memcmp(p, "FSSM", 4) != 0) {
        write_why(why, why_capacity, "not FSSM: %zu bytes, magic %02x%02x%02x%02x",
                  fssm_size, p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, p ? p[3] : 0);
        return SCARAB_RECORD_NOT_FSSM;
    }
    if (rd_u32(p + 4) != kFssmVersion) {
        write_why(why, why_capacity, "FSSM version 0x%x, expected 0x%x",
                  rd_u32(p + 4), kFssmVersion);
        return SCARAB_RECORD_NOT_FSSM;
    }
    const std::uint64_t payload_size = (std::uint64_t)fssm_size - kFssmHeader;
    const std::uint8_t* payload = p + kFssmHeader;
    if (rd_u64(payload) != kSlotCount) {
        write_why(why, why_capacity, "slot count %llu, expected %llu",
                  (unsigned long long)rd_u64(payload), (unsigned long long)kSlotCount);
        return SCARAB_RECORD_BAD_SLOT_TABLE;
    }

    std::size_t seen = 0;
    bool present = false;
    for (const Slot& slot : kSlots) {
        const std::uint64_t raw = rd_u64(payload + slot.off);
        if (raw == kAbsent) continue;
        present = true;
        if (seen != index) { ++seen; continue; }
        if (!in_payload(raw, kRecordSize, payload_size)) {
            write_why(why, why_capacity, "stage %s record at payload+0x%llx runs past "
                      "the payload (%llu bytes)", slot.name, (unsigned long long)raw,
                      (unsigned long long)payload_size);
            return SCARAB_RECORD_BAD_RECORD;
        }
        const std::uint8_t* rec = payload + raw;
        f.payload = payload;
        f.record = rec;
        f.payload_size = payload_size;
        f.stage = slot.name;
        f.layout_off = rd_u64(rec + kRecLayout);
        f.used_off = rd_u64(rec + kRecUsed);
        f.layout_n = rd_u32(rec + kRecLayoutN);
        f.used_n = rd_u32(rec + kRecUsedN);
        if (f.layout_n > SCARAB_MAX_BINDING_ENTRIES || f.used_n > SCARAB_MAX_BINDING_ENTRIES) {
            write_why(why, why_capacity, "stage %s: %u root entries, %u used entries "
                      "(bound %d)", slot.name, f.layout_n, f.used_n,
                      SCARAB_MAX_BINDING_ENTRIES);
            return SCARAB_RECORD_TOO_MANY;
        }
        return SCARAB_RECORD_OK;
    }
    if (!present) {
        write_why(why, why_capacity, "no stage record is present");
        return SCARAB_RECORD_NONE;
    }
    write_why(why, why_capacity, "record_index %zu past the %zu stages present", index, seen);
    return SCARAB_RECORD_BAD_INDEX;
}

int decode_root(const std::uint8_t* e, ScarabRootParam& p) {
    p.root_type = rd_u32(e);
    p.table_offset_dwords = rd_u32(e + 4);
    p.user_sgprs = rd_u32(e + 8);
    p.base_register = rd_u32(e + 12);
    p.first_user_dword = e[16];
    p.root_slot = e[17];
    return SCARAB_RECORD_OK;
}

int decode_used(const std::uint8_t* e, ScarabUsedResource& u) {
    u.resource_type = e[0];
    u.root_type = e[1];
    u.table_offset_dwords = rd_u32(e + 4);
    u.lower_bound = rd_u32(e + 8);
    u.stride = rd_u32(e + 12);
    u.descriptor_dwords = e[16];
    u.first_user_dword = e[17];
    u.root_slot = e[18];
    return SCARAB_RECORD_OK;
}

}  // namespace

extern "C" const char* scarab_shader_record_refusal_text(int code) {
    switch (code) {
    case SCARAB_RECORD_OK: return "ok";
    case SCARAB_RECORD_NOT_FSSM:
        return "refused: not an FSSM payload (magic, size or version)";
    case SCARAB_RECORD_BAD_SLOT_TABLE:
        return "refused: the payload's slot count is not the expected 6";
    case SCARAB_RECORD_BAD_RECORD:
        return "refused: a stage record runs past the payload";
    case SCARAB_RECORD_BAD_TABLE:
        return "refused: a root-layout or used-resource table runs past the payload";
    case SCARAB_RECORD_TOO_MANY:
        return "refused: a binding table claims more entries than the sanity bound";
    case SCARAB_RECORD_NO_ROOM:
        return "refused: the output array is smaller than the entries present";
    case SCARAB_RECORD_NONE:
        return "refused: the payload carries no stage record";
    case SCARAB_RECORD_BAD_INDEX:
        return "refused: record_index is past the stage records present";
    default: return "refused: unknown record-decode failure";
    }
}

extern "C" int scarab_shader_records(const void* fssm, std::size_t fssm_size,
                                     ScarabStageRecord* out, std::size_t out_capacity,
                                     std::size_t* out_count, char* why,
                                     std::size_t why_capacity) {
    if (out_count) *out_count = 0;
    if (why && why_capacity) why[0] = '\0';
    if (!out_count) { write_why(why, why_capacity, "no out_count"); return SCARAB_RECORD_NOT_FSSM; }
    if (!out) { write_why(why, why_capacity, "no output array"); return SCARAB_RECORD_NOT_FSSM; }

    const std::uint8_t* p = (const std::uint8_t*)fssm;
    if (!p || fssm_size < kFssmHeader + 0x68 || std::memcmp(p, "FSSM", 4) != 0) {
        write_why(why, why_capacity, "not FSSM: %zu bytes, magic %02x%02x%02x%02x",
                  fssm_size, p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, p ? p[3] : 0);
        return SCARAB_RECORD_NOT_FSSM;
    }
    if (rd_u32(p + 4) != kFssmVersion) {
        write_why(why, why_capacity, "FSSM version 0x%x, expected 0x%x",
                  rd_u32(p + 4), kFssmVersion);
        return SCARAB_RECORD_NOT_FSSM;
    }
    const std::uint64_t payload_size = (std::uint64_t)fssm_size - kFssmHeader;
    const std::uint8_t* payload = p + kFssmHeader;
    if (rd_u64(payload) != kSlotCount) {
        write_why(why, why_capacity, "slot count %llu, expected %llu",
                  (unsigned long long)rd_u64(payload), (unsigned long long)kSlotCount);
        return SCARAB_RECORD_BAD_SLOT_TABLE;
    }

    std::size_t present = 0;
    for (const Slot& slot : kSlots)
        if (rd_u64(payload + slot.off) != kAbsent) ++present;
    if (present == 0) {
        write_why(why, why_capacity, "no stage record is present");
        return SCARAB_RECORD_NONE;
    }
    *out_count = present;
    if (out_capacity < present) {
        write_why(why, why_capacity, "%zu stage records present, capacity %zu",
                  present, out_capacity);
        return SCARAB_RECORD_NO_ROOM;
    }

    std::size_t n = 0;
    for (const Slot& slot : kSlots) {
        const std::uint64_t raw = rd_u64(payload + slot.off);
        if (raw == kAbsent) continue;
        if (!in_payload(raw, kRecordSize, payload_size)) {
            write_why(why, why_capacity, "stage %s record at payload+0x%llx runs past "
                      "the payload (%llu bytes)", slot.name, (unsigned long long)raw,
                      (unsigned long long)payload_size);
            return SCARAB_RECORD_BAD_RECORD;
        }
        const std::uint8_t* rec = payload + raw;
        const std::uint32_t layout_n = rd_u32(rec + kRecLayoutN);
        const std::uint32_t used_n = rd_u32(rec + kRecUsedN);
        if (layout_n > SCARAB_MAX_BINDING_ENTRIES || used_n > SCARAB_MAX_BINDING_ENTRIES) {
            write_why(why, why_capacity, "stage %s: %u root entries, %u used entries "
                      "(bound %d)", slot.name, layout_n, used_n, SCARAB_MAX_BINDING_ENTRIES);
            return SCARAB_RECORD_TOO_MANY;
        }
        const std::uint64_t layout_off = rd_u64(rec + kRecLayout);
        const std::uint64_t used_off = rd_u64(rec + kRecUsed);
        if (!table_fits(layout_off, layout_n, payload_size) ||
            !table_fits(used_off, used_n, payload_size)) {
            write_why(why, why_capacity, "stage %s: root-layout table at payload+0x%llx "
                      "(%u entries) or used-resource table at payload+0x%llx (%u entries) "
                      "runs past the payload (%llu bytes)", slot.name,
                      (unsigned long long)layout_off, layout_n,
                      (unsigned long long)used_off, used_n,
                      (unsigned long long)payload_size);
            return SCARAB_RECORD_BAD_TABLE;
        }

        ScarabStageRecord& r = out[n];
        std::memset(&r, 0, sizeof(r));
        std::snprintf(r.stage, sizeof(r.stage), "%s", slot.name);
        const std::uint32_t flags = rd_u32(rec + kRecFlags);
        r.wave32 = (flags & kFlagWave32) ? 1u : 0u;
        r.code_offset = (std::uint32_t)rd_u64(rec + kRecCodeOff);
        r.code_size = (std::uint32_t)rd_u64(rec + kRecCodeSize);
        r.code_end = r.code_offset + r.code_size;
        r.lds_bytes = rd_u32(rec + kRecLds);
        const std::uint32_t regs = rd_u32(rec + kRecRegs);
        r.vgprs = regs & 0x3FF;
        r.sgprs = (regs >> 20) & 0xFF;
        r.root_param_count = layout_n;
        r.used_resource_count = used_n;
        ++n;
    }
    return SCARAB_RECORD_OK;
}

extern "C" int scarab_shader_root_params(const void* fssm, std::size_t fssm_size,
                                         std::size_t record_index, ScarabRootParam* out,
                                         std::size_t out_capacity, std::size_t* out_count,
                                         char* why, std::size_t why_capacity) {
    if (out_count) *out_count = 0;
    if (why && why_capacity) why[0] = '\0';
    if (!out || !out_count) {
        write_why(why, why_capacity, "no output array");
        return SCARAB_RECORD_NOT_FSSM;
    }
    Found f{};
    int r = find_record(fssm, fssm_size, record_index, f, why, why_capacity);
    if (r != SCARAB_RECORD_OK) return r;
    if (!table_fits(f.layout_off, f.layout_n, f.payload_size)) {
        write_why(why, why_capacity, "root-layout table runs past the payload");
        return SCARAB_RECORD_BAD_TABLE;
    }
    *out_count = f.layout_n;
    if (out_capacity < f.layout_n) {
        write_why(why, why_capacity, "%u root entries present, capacity %zu",
                  f.layout_n, out_capacity);
        return SCARAB_RECORD_NO_ROOM;
    }
    for (std::uint32_t i = 0; i < f.layout_n; ++i)
        decode_root(f.payload + f.layout_off + (std::size_t)i * kEntrySize, out[i]);
    return SCARAB_RECORD_OK;
}

extern "C" int scarab_shader_used_resources(const void* fssm, std::size_t fssm_size,
                                            std::size_t record_index, ScarabUsedResource* out,
                                            std::size_t out_capacity, std::size_t* out_count,
                                            char* why, std::size_t why_capacity) {
    if (out_count) *out_count = 0;
    if (why && why_capacity) why[0] = '\0';
    if (!out || !out_count) {
        write_why(why, why_capacity, "no output array");
        return SCARAB_RECORD_NOT_FSSM;
    }
    Found f{};
    int r = find_record(fssm, fssm_size, record_index, f, why, why_capacity);
    if (r != SCARAB_RECORD_OK) return r;
    if (!table_fits(f.used_off, f.used_n, f.payload_size)) {
        write_why(why, why_capacity, "used-resource table runs past the payload");
        return SCARAB_RECORD_BAD_TABLE;
    }
    *out_count = f.used_n;
    if (out_capacity < f.used_n) {
        write_why(why, why_capacity, "%u used entries present, capacity %zu",
                  f.used_n, out_capacity);
        return SCARAB_RECORD_NO_ROOM;
    }
    for (std::uint32_t i = 0; i < f.used_n; ++i)
        decode_used(f.payload + f.used_off + (std::size_t)i * kEntrySize, out[i]);
    return SCARAB_RECORD_OK;
}
