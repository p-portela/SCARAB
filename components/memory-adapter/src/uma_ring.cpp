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

// A refusal that the ring cannot serve is a `LockCopyFallback`: the caller copies
// per lock instead. The counter is always exact; the *log* is bounded, because a
// stress probe of 200k hostile allocations produced 22 MB of stdout from this one
// path, and an unbounded per-allocation log is its own defect in a shipping shim.
static void ring_refusal(XtlUploadRing* r, const char* reason, uint64_t bytes) {
    r->refusals++;
    r->copy_fallbacks++;
    if (r->copy_fallbacks <= XTL_REFUSAL_LOG_LIMIT) {
        ring_log("LockCopyFallback", XTL_GRADE_REFUSED, 0, bytes, reason);
    } else {
        r->copy_fallbacks_suppressed++;
    }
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
        ring_refusal(r, "RingTooLarge", bytes);
        return -1;
    }
    if (!r->cpu && !r->recorded) {
        ring_refusal(r, "NoRing", bytes);
        return -1;
    }

    // An alignment the ring cannot honour is refused by name. Relaxing it
    // silently is how a stress probe found this handing out offset 528 KiB of a
    // 256 KiB ring -- a CPU pointer past the end of the mapping, which a caller
    // would then have written through. Only a power of two no larger than a slot
    // can be served: every larger or non-power-of-two alignment would push the
    // slice out of its slot.
    if (align == 0) align = 64;
    if ((align & (align - 1)) != 0 || align > r->slot_bytes) {
        ring_refusal(r, "RingAlignUnfit", bytes);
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
        ring_refusal(r, "RingSlotBusy", bytes);
        return -1;
    }

    const uint64_t slot_start = (uint64_t)chosen * r->slot_bytes;
    const uint64_t slot_end = slot_start + r->slot_bytes;
    // align <= slot_bytes, so the rounded start is always inside its own slot
    // (<= slot_start + align - 1 < slot_end). The bound is still checked rather
    // than argued: this is the arithmetic the probe broke.
    uint64_t off = (slot_start + align - 1) & ~(align - 1);
    if (off < slot_start || off >= slot_end) {
        ring_refusal(r, "RingAlignUnfit", bytes);
        return -1;
    }
    uint64_t room = slot_end - off;
    if (bytes > room) bytes = room;   // a slot's tail is used, never overrun
    if (bytes == 0 || off + bytes > r->capacity) {
        ring_refusal(r, "RingAlignUnfit", bytes);
        return -1;
    }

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
    // One summary per frame for the refusals whose individual lines were
    // suppressed, so the volume is bounded without hiding the count.
    if (r->copy_fallbacks_suppressed) {
        ring_log("LockCopyFallbackSuppressed", XTL_GRADE_REFUSED, 0,
                 r->copy_fallbacks_suppressed, "further refusals this frame");
        r->copy_fallbacks_suppressed = 0;
    }
    return bytes;
}
