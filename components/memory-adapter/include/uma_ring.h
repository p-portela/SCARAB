// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  uma_ring.h -- persistent mapped upload ring (uma-plan item 2)
// ===========================================================================
//  The console never round-trips a resource through a staging copy per frame:
//  the title's memory *is* the GPU-visible memory, so a CPU write is a write in
//  place. On a discrete PC an allocation the GPU reads lives in VRAM, which is
//  not CPU-writable, so every CPU write becomes a map + copy into a UPLOAD
//  resource. Done per frame, per allocation, that is a fresh
//  CreateCommittedResource (or at best a fresh map) every time: PCIe traffic the
//  console never paid.
//
//  The fix is the ring the plans/doc calls for: allocate a UPLOAD-heap resource
//  **once** (CPU_PAGE_PROPERTY_WRITE_COMBINE, persistently mapped), hand out
//  aligned slices from it, and only rewrite a slice once the GPU has signalled
//  the fence for the work that read it. No per-lock allocation, no unbounded
//  map/unmap churn.
//
//  Honesty (house rule: real / recorded / refused):
//
//   * The ring is a *seam*. This shim has no device, so with no device bound the
//     ring records what it would have done and says so (grade=recorded) rather
//     than pretending to have created a resource.
//   * A hint the ring cannot honour is *refused by name*, never silently
//     degraded: `LockCopyFallback reason=RingSlotBusy|RingTooLarge|NoRing` is
//     the divergence line a per-lock copy emits. If we copy anyway, we say so.
//   * The fence is the host's to signal. The ring never assumes a slot is free
//     because time passed; it asks for the completed fence value.

#pragma once
#include <stdint.h>
#include "uma_tiering.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XTL_RING_MAX_SLOTS   8
#define XTL_RING_MIN_SLOT    (64ull * 1024ull)   // a slot smaller than a console page is useless

// The ring's device seam. A host binds this to a real ID3D12Device/queue; a
// CPU-side test binds a mock. When `create` is NULL the ring still runs and
// books every decision as recorded.
typedef struct XtlRingDevice {
    void* ctx;
    // Create the ring once: a UPLOAD-heap resource of `bytes`, persistently
    // mapped, CPU_PAGE_PROPERTY_WRITE_COMBINE. *out_cpu is the CPU base of the
    // mapping, *out_resource the resource the command list will copy from.
    int (*create)(void* ctx, uint64_t bytes, void** out_cpu, void** out_resource);
    void (*release)(void* ctx, void* resource);
    // The highest fence value the GPU has completed, as of now.
    int (*fence_value)(void* ctx, uint64_t* out_fence);
    // The CPU wrote `bytes` at `offset`: the host schedules the copy and returns
    // the fence value the GPU will signal once it has read that slice.
    int (*cpu_write)(void* ctx, void* resource, uint64_t offset, uint64_t bytes,
                     uint64_t* out_fence);
} XtlRingDevice;

// One handed-out slice. `cpu` aliases the ring's persistent mapping, so the
// caller writes straight into the ring -- there is no second buffer.
typedef struct XtlRingSlice {
    void*    cpu;     // CPU-writable base of the slice (NULL when recorded-only)
    uint64_t offset;  // byte offset of the slice inside the ring resource
    uint64_t size;    // bytes handed out
    uint32_t slot;    // which slot
    uint32_t grade;   // XTL_GRADE_* of the allocation
} XtlRingSlice;

typedef struct XtlRingSlot {
    uint64_t fence;   // the fence value guarding this slot's current contents
    uint64_t bytes;   // bytes written into the slot for that fence
    uint32_t in_use;  // 1 = contents not yet read by the GPU
} XtlRingSlot;

typedef struct XtlUploadRing {
    XtlRingDevice device;      // zeroed => recorded-only
    void*         cpu;         // persistent mapping (NULL when recorded-only)
    void*         resource;
    uint64_t      capacity;
    uint32_t      slots;
    uint64_t      slot_bytes;
    uint32_t      cursor;      // the slot the next allocation starts looking at
    uint64_t      fence_done;  // last GPU-completed fence value
    XtlRingSlot   slot[XTL_RING_MAX_SLOTS];
    uint64_t      creates;         // 1 after a successful init: the whole point
    uint64_t      allocs;
    uint64_t      reuses;          // slices handed out over an existing slot
    uint64_t      copy_fallbacks;  // locks the ring could not serve: a copy happens
    uint64_t      copy_fallbacks_suppressed;  // refusals whose log line was suppressed
    uint64_t      bytes_uploaded;  // this frame (item 4's upload choke point)
    uint64_t      uploaded_total;
    uint64_t      refusals;
    uint64_t      recorded;
} XtlUploadRing;

// Allocate the ring once, through the seam. Returns 0 on success (grade real
// when a device answered, recorded when the ring runs headless).
void scarab_ring_init(XtlUploadRing* r, const XtlRingDevice* device,
                      uint64_t capacity, uint32_t slots);

// Hand out an aligned slice of `bytes`. Returns 0 with `out` filled, or -1 on
// refusal (named in the log): RingTooLarge when one allocation cannot fit a
// slot, RingAlignUnfit when the alignment cannot be served inside a slot,
// RingSlotBusy when every slot is still awaiting its fence, NoRing when there is
// no capacity. Every refusal is a `LockCopyFallback` line -- the caller copies,
// and the divergence is recorded rather than hidden. No slice is ever returned
// outside the ring's mapping. Individual refusal lines are capped per frame
// (XTL_REFUSAL_LOG_LIMIT) and summarised by scarab_ring_frame_upload(); the
// counters are always exact.
int scarab_ring_alloc(XtlUploadRing* r, uint64_t bytes, uint64_t align,
                      XtlRingSlice* out);

// The host wrote a slice: schedule the copy and bind the fence that will guard
// it. Returns 0, or -1 for an unknown slot.
int scarab_ring_submit(XtlUploadRing* r, uint32_t slot, uint64_t fence);

// The GPU completed work up to `fence`: slots at or below it become reusable.
// Returns the number of slots freed.
int scarab_ring_advance(XtlUploadRing* r, uint64_t fence_done);

// Item 4: bytes uploaded through the ring this frame. Returns and clears the
// per-frame counter, so one call per presented frame.
uint64_t scarab_ring_frame_upload(XtlUploadRing* r);

#ifdef __cplusplus
}
#endif
