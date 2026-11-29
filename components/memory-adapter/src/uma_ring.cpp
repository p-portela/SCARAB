// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
//
// uma_ring.cpp -- the persistent mapped upload ring (uma-plan item 2). See
// include/uma_ring.h for the contract and what it refuses to claim.

#define _WIN32_WINNT 0x0A00
#include "uma_ring.h"
#include <windows.h>
#include <cstdio>
#include <cstring>

static const char* grade_name(uint32_t g) {
    switch (g) {
    case XTL_GRADE_REAL:     return "real";
    case XTL_GRADE_RECORDED: return "recorded";
    default:                 return "refused";
    }
}

static void ring_log(const char* action, uint32_t grade, uint32_t slot,
                     uint64_t bytes, const char* reason) {
    printf("[memory-adapter] ring action=%s grade=%s slot=%u bytes=%llu reason=%s\n",
           action, grade_name(grade), slot, (unsigned long long)bytes,
           reason ? reason : "-");
    fflush(stdout);
}

void scarab_ring_init(XtlUploadRing* r, const XtlRingDevice* device,
                      uint64_t capacity, uint32_t slots) {
    if (!r) return;
    memset(r, 0, sizeof(*r));
    if (device) r->device = *device;
    if (slots == 0) slots = 4;
    if (slots > XTL_RING_MAX_SLOTS) slots = XTL_RING_MAX_SLOTS;
    r->slots = slots;

    if (capacity < (uint64_t)slots * XTL_RING_MIN_SLOT)
        capacity = (uint64_t)slots * XTL_RING_MIN_SLOT;
    r->capacity = capacity;
    r->slot_bytes = capacity / slots;

    if (!r->device.create) {
        // No device: record the shape we would have asked for. Nothing is
        // allocated, so nothing is claimed (grade=recorded).
        r->recorded++;
        ring_log("Init", XTL_GRADE_RECORDED, 0, capacity,
                 "no device: ring shape recorded, no resource created");
        return;
    }

    void* cpu = nullptr;
    void* res = nullptr;
    if (r->device.create(r->device.ctx, capacity, &cpu, &res) != 0 || !res) {
        r->refusals++;
        ring_log("InitRefused", XTL_GRADE_REFUSED, 0, capacity,
                 "device refused the ring allocation");
        r->cpu = nullptr;
        r->resource = nullptr;
        return;
    }
    r->cpu = cpu;
    r->resource = res;
    r->creates = 1;   // the whole point: one allocation, reused every frame
    ring_log("Init", XTL_GRADE_REAL, 0, capacity, "-");
}

// A slot is reusable only once the GPU has signalled the fence that guards its
// current contents. Waiting is never assumed to have happened.
static int slot_free(const XtlUploadRing* r, uint32_t i) {
    return !r->slot[i].in_use || r->slot[i].fence <= r->fence_done;
}

int scarab_ring_alloc(XtlUploadRing* r, uint64_t bytes, uint64_t align,
                      XtlRingSlice* out) {
    if (!r || !out || bytes == 0) return -1;
    memset(out, 0, sizeof(*out));

    if (r->slot_bytes == 0 || bytes > r->slot_bytes) {
        // A hint we cannot honour: one allocation larger than a slot is copied
        // per lock instead of aliasing the ring. Logged, not silently degraded.
        r->refusals++;
        r->copy_fallbacks++;
        ring_log("LockCopyFallback", XTL_GRADE_REFUSED, 0, bytes, "RingTooLarge");
        return -1;
    }
    if (!r->cpu && !r->recorded) {
        r->refusals++;
        r->copy_fallbacks++;
        ring_log("LockCopyFallback", XTL_GRADE_REFUSED, 0, bytes, "NoRing");
        return -1;
    }

    // Round-robin from the cursor so consecutive allocations do not fight over
    // one slot; take the first slot the GPU has released.
    uint32_t chosen = UINT32_MAX;
    for (uint32_t n = 0; n < r->slots; n++) {
        uint32_t i = (r->cursor + n) % r->slots;
        if (slot_free(r, i)) { chosen = i; break; }
    }
    if (chosen == UINT32_MAX) {
        // Every slot is still awaiting its fence. This is the fence ordering the
        // plan asks the gate to prove: no slot is handed out twice before the
        // GPU is done with it.
        r->refusals++;
        r->copy_fallbacks++;
        ring_log("LockCopyFallback", XTL_GRADE_REFUSED, 0, bytes, "RingSlotBusy");
        return -1;
    }

    if (align == 0) align = 64;
    uint64_t off = (uint64_t)chosen * r->slot_bytes;
    off = (off + align - 1) & ~(align - 1);
    uint64_t room = ((uint64_t)(chosen + 1) * r->slot_bytes) - off;
    if (bytes > room) bytes = room;   // a slot's tail is used, never overrun

    const int held_contents = r->slot[chosen].bytes != 0;

    out->cpu = r->cpu ? (void*)((uint8_t*)r->cpu + off) : nullptr;
    out->offset = off;
    out->size = bytes;
    out->slot = chosen;
    out->grade = r->cpu ? XTL_GRADE_REAL : XTL_GRADE_RECORDED;

    r->slot[chosen].in_use = 1;
    r->slot[chosen].bytes = bytes;
    r->slot[chosen].fence = UINT64_MAX;   // guarded until the host binds a fence
    r->cursor = (chosen + 1) % r->slots;
    r->allocs++;
    r->bytes_uploaded += bytes;
    r->uploaded_total += bytes;
    // A slice handed out over a slot that already held contents is the ring
    // being reused rather than reallocated: the number item 2 exists to move.
    if (held_contents) r->reuses++;
    return 0;
}

int scarab_ring_submit(XtlUploadRing* r, uint32_t slot, uint64_t fence) {
    if (!r || slot >= r->slots) return -1;
    if (r->device.cpu_write && r->resource) {
        int rc = r->device.cpu_write(r->device.ctx, r->resource,
                                     (uint64_t)slot * r->slot_bytes,
                                     r->slot[slot].bytes, &fence);
        if (rc != 0) {
            r->refusals++;
            ring_log("SubmitRefused", XTL_GRADE_REFUSED, slot, r->slot[slot].bytes,
                     "device refused the copy");
            return -1;
        }
    }
    r->slot[slot].fence = fence;
    ring_log("Submit", r->cpu ? XTL_GRADE_REAL : XTL_GRADE_RECORDED, slot,
             r->slot[slot].bytes, "-");
    return 0;
}

int scarab_ring_advance(XtlUploadRing* r, uint64_t fence_done) {
    if (!r) return -1;
    r->fence_done = fence_done;
    int freed = 0;
    for (uint32_t i = 0; i < r->slots; i++) {
        if (r->slot[i].in_use && r->slot[i].fence <= fence_done) {
            r->slot[i].in_use = 0;
            freed++;
        }
    }
    return freed;
}

uint64_t scarab_ring_frame_upload(XtlUploadRing* r) {
    if (!r) return 0;
    uint64_t bytes = r->bytes_uploaded;
    r->bytes_uploaded = 0;
    return bytes;
}
