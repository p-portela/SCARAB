// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  uma_access.h -- the per-frame reference stream (uma-plan items 1, 3, 4)
// ===========================================================================
//  M7 (hot-promotion, `uma_tiering.h`) counts GPU references to a Standard-band
//  allocation, promotes the hot ones into VRAM and demotes them when they go
//  idle. The logic was gated before this file existed; what was missing is the
//  *producer*: nothing observed who read or wrote what, so `scarab_residency_
//  touch()` was only ever called from the self-test and M7 counted nothing in a
//  real frame.
//
//  This is that producer, and the two things that hang off it.
//
//  SIGNAL SOURCE (item 1; decided in order of cost, as the plan requires):
//
//   a) **shader reflection** -- exact, and *not available here*: the DXIL
//      reflection path needs translated DXIL, and the recompiler does not cover
//      the corpus yet (docs/shader-phase1.md, components/shader-bridge). Naming
//      an unavailable source and building on it anyway is how a "done" lands
//      that counts nothing.
//   b) **command-list binding/barrier tracking** -- the source this file is
//      built for. The console takes bindings from the PSO root signature, so the
//      layer that sets descriptor tables and issues ResourceBarriers knows the
//      resource behind every binding. One call per choke point:
//      `scarab_frame_reference()`.
//   c) **BeginEvent-scoped heuristics** -- accepted as `XTL_SIGNAL_EVENT`, the
//      coarsest grade, for a title whose bindings we cannot yet decode. A scope
//      says "these resources were live", not "these were read": it is booked
//      recorded, and the promotion decision it feeds is labelled with it.
//
//  ONE PRODUCER, THREE CONSUMERS:
//
//   1. M7 promotion  -- references are routed to `scarab_residency_touch_bytes()`
//      so the threshold can be rate-aware (item 6: bytes, not just touch count).
//   2. Dirty ranges  -- written extents are unioned per resource, so a lock
//      flushes only what changed and skips the transition entirely when nothing
//      did (item 3).
//   3. The counter   -- bytes that actually crossed PCIe this frame, at the
//      reference and ring choke points (item 4). This is the number that turns
//      "we think it is faster" into an assertion.
//
//  What "crossed" means here is a *model*, stated rather than assumed: a
//  reference to a Standard-band (system-RAM) allocation crosses PCIe, because
//  the GPU has to reach it over the link; a reference to an Optimal-band (VRAM)
//  allocation does not; and bytes written through the upload ring always do. It
//  is a policy number -- the honest use is comparing one frame to the next, not
//  claiming a PCIe counter we cannot read.

#pragma once
#include <stdint.h>
#include "uma_tiering.h"
#include "uma_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

// --- the signal a reference set came from (item 1) --------------------------
enum {
    XTL_SIGNAL_NONE       = 0,
    XTL_SIGNAL_REFLECTION = 1,  // DXIL bindings: exact (unavailable today)
    XTL_SIGNAL_DESCRIPTOR = 2,  // root-signature/barrier tracking: the chosen source
    XTL_SIGNAL_EVENT      = 3   // BeginEvent scopes: coarsest, recorded
};

// --- item 6: the promotion decision must be rate-aware, not count-aware ------
// The policy constants live with the residency manager that applies them
// (XTL_HOT_COVERAGE_PERCENT, XTL_HOT_RATE_CAP_BYTES in uma_tiering.h); this
// header is where the byte extents that feed them are counted.

// --- item 4: the CI number --------------------------------------------------
// Policy, not hardware: a 16-lane PCIe 4.0 link moves about 25 GB/s, a 60 Hz
// frame is 16.7 ms (~416 MB), and the link is shared with the OS/driver traffic
// exactly as VRAM is (the same reasoning as XTL_BUDGET_HEADROOM_PERCENT). A
// tenth of one frame's link budget is the title's allowance; over it, the frame
// is refused loudly rather than quietly declared fast.
#define XTL_BYTES_CROSSED_PER_FRAME_BUDGET (64ull << 20)

#define XTL_FRAME_ACCESS_MAX 256

typedef struct XtlFrameAccessEntry {
    uint64_t id;
    uint32_t touches;         // references counted this frame
    uint32_t writes;          // references that wrote
    uint64_t bytes_touched;   // bytes referenced this frame (rate awareness)
    uint64_t write_lo;        // union of written extents: first byte
    uint64_t write_hi;        // one past the last written byte (0 = never written)
    uint32_t grade;           // XTL_GRADE_* of the last reference into this entry
    uint64_t crossing;        // bytes of this entry's traffic that crossed PCIe
} XtlFrameAccessEntry;

typedef struct XtlFrameAccess {
    XtlResidencyManager* rm;      // where references are routed (NULL = count only)
    XtlUploadRing*       ring;    // upload-ring traffic folded in at frame end
    XtlFrameAccessEntry  entries[XTL_FRAME_ACCESS_MAX];
    uint32_t count;
    uint32_t signal;              // XTL_SIGNAL_*, best source reached this run
    uint64_t routed;              // references resolved to a residency id
    uint64_t unrouted;            // references for ids the manager does not know
    uint64_t refusals_suppressed; // refused references whose log line was suppressed
    uint64_t frames;
    uint64_t bytes_crossed;       // this frame
    uint64_t bytes_crossed_total;
    uint64_t over_budget_frames;  // frames that broke the item-4 budget
} XtlFrameAccess;

// The dirty-range plan for one resource (item 3): flush only what the CPU or
// GPU actually wrote, and skip the transition when nothing did.
typedef struct XtlDirtyPlan {
    uint64_t lo;                // first dirty byte
    uint64_t bytes;             // length of the dirty span; 0 = nothing to flush
    uint32_t needs_transition;  // 0 when the resource was not written this frame
    uint32_t grade;             // XTL_GRADE_*
} XtlDirtyPlan;

void scarab_frame_access_init(XtlFrameAccess* fa, XtlResidencyManager* rm);

// Declare which source the caller is feeding (XTL_SIGNAL_*). Defaults to
// XTL_SIGNAL_DESCRIPTOR, the source this API is shaped for.
void scarab_frame_access_set_signal(XtlFrameAccess* fa, uint32_t signal);

// Fold the upload ring's per-frame traffic into the item-4 counter at frame end.
void scarab_frame_access_attach_ring(XtlFrameAccess* fa, XtlUploadRing* ring);

// One GPU (or CPU-lock) reference: [offset, offset+bytes) of residency id `id`,
// writing when `is_write` is non-zero. Returns 0 on success, -1 when the frame
// table is full, the entry is unknown to the residency manager, `bytes` is 0, the
// range wraps the address space, or the range escapes the registered allocation
// (a reference outside its own resource is a wiring error, not a statistic).
// Individual refusal lines are capped per frame (XTL_REFUSAL_LOG_LIMIT) and
// summarised by scarab_frame_end(); the counters are always exact.
int scarab_frame_reference(XtlFrameAccess* fa, uint64_t id, uint64_t offset,
                           uint64_t bytes, int is_write);

// Item 3: the flush plan for one resource. Returns 0 and fills `out`; -1 for an
// unknown id or a NULL argument. Logs the decision (FlushDirty / FlushClean).
int scarab_frame_flush_plan(const XtlFrameAccess* fa, uint64_t id,
                            XtlDirtyPlan* out);

// Item 4: bytes that crossed PCIe this frame.
uint64_t scarab_frame_bytes_crossed(const XtlFrameAccess* fa);

// Item 4 as an assertion: 1 when this frame broke the budget, with the refusal
// logged. Silent when it did not, so it can be called unconditionally.
int scarab_frame_over_budget(const XtlFrameAccess* fa);

// End of frame: hand the touches to the residency manager (`end_frame`), fold in
// the ring's uploads, check the item-4 budget, and clear the per-frame counters.
// Returns the number of residency decisions, or -1 on a NULL argument.
int scarab_frame_end(XtlFrameAccess* fa);

// The process-wide frame counter, for `XMEM_WORKING_SET_STATISTICS` to report
// (item 4: visible, not just logged). Reflects the most recently completed frame
// of whichever tracker is active; 0 before the first frame.
uint64_t scarab_uma_bytes_crossed_per_frame(void);
uint64_t scarab_uma_bytes_crossed_total(void);
uint64_t scarab_uma_frames_crossed_over_budget(void);

#ifdef __cplusplus
}
#endif
