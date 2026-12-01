// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_resource.cpp -- see include/shader_resource.h
// ============================================================================
// Phase C3. The join, and nothing else: shader_record.{h,cpp} owns reading the
// record, so this only pairs its two tables and refuses by name when the pairing
// does not exist. The rule (a used resource matches a root parameter on
// root_slot plus root_type, because several entries share a slot) is measured --
// see the header.

#include "shader_resource.h"

#include "shader_record.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void write_why(char* why, std::size_t cap, const char* fmt, ...) {
    if (!why || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

}  // namespace

extern "C" const char* scarab_shader_resource_refusal_text(int code) {
    switch (code) {
    case SCARAB_TRACE_OK: return "ok";
    case SCARAB_TRACE_BAD_ARGS: return "refused: a null payload, or an empty one";
    case SCARAB_TRACE_NO_RECORD: return "refused: the stage record does not decode";
    case SCARAB_TRACE_NO_ROOM:
        return "refused: the binding array is smaller than the used-resource table";
    case SCARAB_TRACE_UNRESOLVED:
        return "refused: a descriptor the shader reads resolves to no root parameter";
    default: return "refused: unknown resource-trace failure";
    }
}

extern "C" int scarab_shader_resource_trace(const void* fssm, std::size_t fssm_size,
                                            std::size_t record_index,
                                            ScarabResourceBinding* out, std::size_t out_capacity,
                                            std::size_t* out_count, char* why,
                                            std::size_t why_capacity) {
    if (out_count) *out_count = 0;
    if (why && why_capacity) why[0] = '\0';
    if (!fssm || fssm_size == 0) {
        write_why(why, why_capacity, "null or empty payload");
        return SCARAB_TRACE_BAD_ARGS;
    }

    // The tables cap at SCARAB_MAX_BINDING_ENTRIES by the record decoder's own
    // sanity bound, so a buffer that size always fits and the count is exact
    // rather than a retry.
    std::vector<ScarabUsedResource> used(SCARAB_MAX_BINDING_ENTRIES);
    std::vector<ScarabRootParam> roots(SCARAB_MAX_BINDING_ENTRIES);
    std::size_t used_n = 0, roots_n = 0;
    char rec_why[256] = {0};

    int r = scarab_shader_used_resources(fssm, fssm_size, record_index, used.data(),
                                         used.size(), &used_n, rec_why, sizeof(rec_why));
    if (r != SCARAB_RECORD_OK) {
        write_why(why, why_capacity, "%s",
                  rec_why[0] ? rec_why : scarab_shader_record_refusal_text(r));
        return SCARAB_TRACE_NO_RECORD;
    }
    r = scarab_shader_root_params(fssm, fssm_size, record_index, roots.data(), roots.size(),
                                  &roots_n, rec_why, sizeof(rec_why));
    if (r != SCARAB_RECORD_OK) {
        write_why(why, why_capacity, "%s",
                  rec_why[0] ? rec_why : scarab_shader_record_refusal_text(r));
        return SCARAB_TRACE_NO_RECORD;
    }

    if (out_count) *out_count = used_n;
    if (used_n == 0) return SCARAB_TRACE_OK;      // reads nothing; resolves trivially
    if (!out || out_capacity < used_n) {
        write_why(why, why_capacity, "%zu used resources, capacity %zu", used_n, out_capacity);
        return SCARAB_TRACE_NO_ROOM;
    }

    for (std::size_t i = 0; i < used_n; ++i) {
        const ScarabUsedResource& u = used[i];
        const ScarabRootParam* hit = nullptr;
        for (std::size_t k = 0; k < roots_n; ++k) {
            if (roots[k].root_slot == u.root_slot && roots[k].root_type == u.root_type) {
                hit = &roots[k];
                break;
            }
        }
        if (!hit) {
            write_why(why, why_capacity,
                      "used resource %zu (root slot %u, root type %u) matches no root "
                      "parameter; %zu root entries present",
                      i, (unsigned)u.root_slot, (unsigned)u.root_type, roots_n);
            return SCARAB_TRACE_UNRESOLVED;
        }
        ScarabResourceBinding& b = out[i];
        std::memset(&b, 0, sizeof(b));
        b.resource_type = u.resource_type;
        b.root_type = u.root_type;
        b.descriptor_dwords = u.descriptor_dwords;
        b.resolved = 1;
        b.lower_bound = u.lower_bound;
        b.stride = u.stride;
        b.table_offset_dwords = u.table_offset_dwords;
        b.base_register = hit->base_register;
        b.root_slot = u.root_slot;
        b.first_user_dword = u.first_user_dword;
    }
    return SCARAB_TRACE_OK;
}
