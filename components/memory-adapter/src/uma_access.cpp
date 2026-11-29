// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
//
// uma_access.cpp -- the per-frame reference stream (uma-plan items 1, 3, 4).
// See include/uma_access.h: where the signal comes from, what it feeds, and
// what the "crossed" number is a model of.

#define _WIN32_WINNT 0x0A00
#include "uma_access.h"
#include <windows.h>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Process-wide per-frame counters (item 4's visible half). They reflect the most
// recently completed frame of whichever tracker is active, so
// XMemGetWorkingSetStatistics can report the number instead of only logging it.
// ---------------------------------------------------------------------------
static uint64_t g_crossed_frame = 0;
static uint64_t g_crossed_total = 0;
static uint64_t g_over_budget_frames = 0;

static const char* grade_name(uint32_t g) {
    switch (g) {
    case XTL_GRADE_REAL:     return "real";
    case XTL_GRADE_RECORDED: return "recorded";
    default:                 return "refused";
    }
}

static void frame_log(const char* action, uint32_t grade, uint64_t id,
                      uint64_t bytes, const char* reason) {
    printf("[memory-adapter] uma action=%s grade=%s id=%llu bytes=%llu reason=%s\n",
           action, grade_name(grade), (unsigned long long)id,
           (unsigned long long)bytes, reason ? reason : "-");
    fflush(stdout);
}

// A refused reference is counted in full but logged at most XTL_REFUSAL_LOG_LIMIT
// times a frame, with one summary line at frame end. The stress probe showed the
// unbounded version emitting a line per reference -- 22 MB of stdout from one
// hostile run -- which is its own defect.
static int frame_refusal(XtlFrameAccess* fa, const char* action, uint64_t id,
                         uint64_t bytes, const char* reason) {
    fa->unrouted++;
    if (fa->unrouted <= XTL_REFUSAL_LOG_LIMIT) {
        frame_log(action, XTL_GRADE_REFUSED, id, bytes, reason);
    } else {
        fa->refusals_suppressed++;
    }
    return -1;
}

void scarab_frame_access_init(XtlFrameAccess* fa, XtlResidencyManager* rm) {
    if (!fa) return;
    memset(fa, 0, sizeof(*fa));
    fa->rm = rm;
    // The source this API is shaped for: the command-list layer tracking
    // root-signature bindings and barriers. A caller feeding scopes instead
    // says so, and every reference it makes is then booked recorded.
    fa->signal = XTL_SIGNAL_DESCRIPTOR;
}

void scarab_frame_access_set_signal(XtlFrameAccess* fa, uint32_t signal) {
    if (!fa) return;
    fa->signal = signal;
}

void scarab_frame_access_attach_ring(XtlFrameAccess* fa, XtlUploadRing* ring) {
    if (!fa) return;
    fa->ring = ring;
}

static XtlFrameAccessEntry* entry_for(XtlFrameAccess* fa, uint64_t id, int create) {
    for (uint32_t i = 0; i < fa->count; i++)
        if (fa->entries[i].id == id) return &fa->entries[i];
    if (!create || fa->count >= XTL_FRAME_ACCESS_MAX) return nullptr;
    XtlFrameAccessEntry& e = fa->entries[fa->count++];
    memset(&e, 0, sizeof(e));
    e.id = id;
    return &e;
}

int scarab_frame_reference(XtlFrameAccess* fa, uint64_t id, uint64_t offset,
                           uint64_t bytes, int is_write) {
    if (!fa || bytes == 0) return -1;

    // Resolve the id against the residency manager *first*: an id the manager
    // does not know is refused by name -- a wiring mistake must show up as a
    // number, not as "the policy quietly did nothing" -- and it must not occupy
    // a row in the frame table either. With no manager bound at all the tracker
    // still counts (count-only mode: no band, so no crossing attributed).
    XtlResidencyEntry re;
    const int known = fa->rm ? (scarab_residency_lookup(fa->rm, id, &re) == 0) : 0;
    if (fa->rm && !known) {
        return frame_refusal(fa, "RefuseUnknownId", id, bytes,
                             "no such residency id");
    }

    // The referenced range has to be a range at all, and has to be inside the
    // resource we registered. A stress probe found the alternative: offset 1 with
    // UINT64_MAX bytes wrapped to write_hi == 0, which the dirty-range sentinel
    // read as "never written", so a written resource was reported clean. And
    // offset UINT64_MAX + 1 byte produced a flush span that wrapped the address
    // space. Absurd inputs, but booking nonsense as success is the one thing the
    // house rule forbids -- these are refused by name instead.
    if (offset + bytes < offset) {
        return frame_refusal(fa, "RefuseRangeWraps", id, bytes,
                             "the referenced range wraps the 64-bit address space");
    }
    if (fa->rm && (offset > re.size || bytes > re.size - offset)) {
        return frame_refusal(fa, "RefuseEscapesResource", id, bytes,
                             "the referenced range escapes the registered allocation");
    }

    XtlFrameAccessEntry* e = entry_for(fa, id, 1);
    if (!e) {
        return frame_refusal(fa, "RefuseFrameFull", id, bytes,
                             "the frame's reference table is full");
    }

    // A tracked binding/barrier is the console ABI's own information (real). A
    // BeginEvent scope only says the resource was live (recorded).
    const uint32_t grade = (fa->signal == XTL_SIGNAL_EVENT) ? XTL_GRADE_RECORDED
                                                            : XTL_GRADE_REAL;
    e->grade = grade;
    e->touches++;
    e->bytes_touched += bytes;

    if (is_write) {
        e->writes++;
        const uint64_t lo = offset;
        const uint64_t hi = offset + bytes;
        if (e->write_hi == 0) {
            e->write_lo = lo;
            e->write_hi = hi;
        } else {
            if (lo < e->write_lo) e->write_lo = lo;
            if (hi > e->write_hi) e->write_hi = hi;
        }
    }

    if (fa->rm) {
        fa->routed++;
        // Item 1: route the hit to M7. The byte extent goes with it, so the
        // promotion threshold can be rate-aware (item 6).
        scarab_residency_touch_bytes(fa->rm, id, bytes);
        if (re.band == XTL_BAND_STANDARD) {
            // Item 4: the GPU reached a system-RAM (Standard) allocation, so
            // these bytes crossed the link. A VRAM reference did not.
            fa->bytes_crossed += bytes;
            e->crossing += bytes;
        }
    }
    return 0;
}

int scarab_frame_flush_plan(const XtlFrameAccess* fa, uint64_t id,
                            XtlDirtyPlan* out) {
    if (!fa || !out) return -1;
    memset(out, 0, sizeof(*out));
    const XtlFrameAccessEntry* e = nullptr;
    for (uint32_t i = 0; i < fa->count; i++)
        if (fa->entries[i].id == id) { e = &fa->entries[i]; break; }
    if (!e) {
        out->grade = XTL_GRADE_REFUSED;
        frame_log("RefuseUnknownId", XTL_GRADE_REFUSED, id, 0,
                  "no reference recorded for this id this frame");
        return -1;
    }

    // Item 3: nothing written means nothing to flush, and no transition to pay
    // for. That "skip the transition when nothing changed" is the whole point:
    // today a lock marks the whole resource, so the GPU re-reads everything.
    if (e->write_hi == 0) {
        out->needs_transition = 0;
        out->grade = XTL_GRADE_RECORDED;
        frame_log("FlushClean", XTL_GRADE_RECORDED, id, 0,
                  "not written this frame: transition skipped");
        return 0;
    }
    out->lo = e->write_lo;
    out->bytes = e->write_hi - e->write_lo;
    out->needs_transition = 1;
    out->grade = e->grade == XTL_GRADE_REFUSED ? XTL_GRADE_RECORDED : e->grade;
    frame_log("FlushDirty", out->grade, id, out->bytes, "flush the written union only");
    return 0;
}

uint64_t scarab_frame_bytes_crossed(const XtlFrameAccess* fa) {
    return fa ? fa->bytes_crossed : 0;
}

int scarab_frame_over_budget(const XtlFrameAccess* fa) {
    if (!fa) return 0;
    if (fa->bytes_crossed <= XTL_BYTES_CROSSED_PER_FRAME_BUDGET) return 0;
    // The assertion the plan asks G8 to make. Refused loudly: a frame over
    // budget is a defect in the traffic, not a number to wave through.
    ((XtlFrameAccess*)fa)->over_budget_frames++;
    frame_log("RefuseOverCrossingBudget", XTL_GRADE_REFUSED, 0, fa->bytes_crossed,
              "bytes crossed per frame over budget");
    return 1;
}

int scarab_frame_end(XtlFrameAccess* fa) {
    if (!fa) return -1;

    // Item 4: the ring is the upload choke point; fold in what it moved.
    if (fa->ring) fa->bytes_crossed += scarab_ring_frame_upload(fa->ring);

    scarab_frame_over_budget(fa);

    // One summary line for the refusals whose individual lines were suppressed,
    // so the log stays bounded while the count stays exact.
    if (fa->refusals_suppressed) {
        frame_log("RefusalsSuppressed", XTL_GRADE_REFUSED, 0,
                  fa->refusals_suppressed, "further refused references this frame");
    }

    // Item 1: one promotion pass per presented frame, exactly where the design
    // doc says it belongs.
    int decisions = fa->rm ? scarab_residency_end_frame(fa->rm) : 0;

    fa->frames++;
    fa->bytes_crossed_total += fa->bytes_crossed;
    g_crossed_frame = fa->bytes_crossed;
    g_crossed_total += fa->bytes_crossed;
    g_over_budget_frames += fa->over_budget_frames ? 1 : 0;

    // Clear the per-frame state: touches, dirty ranges and the crossing model
    // are all per-frame quantities.
    fa->count = 0;
    fa->bytes_crossed = 0;
    fa->routed = 0;
    fa->unrouted = 0;
    fa->refusals_suppressed = 0;
    fa->over_budget_frames = 0;
    memset(fa->entries, 0, sizeof(fa->entries));
    return decisions;
}

uint64_t scarab_uma_bytes_crossed_per_frame(void) { return g_crossed_frame; }
uint64_t scarab_uma_bytes_crossed_total(void) { return g_crossed_total; }
uint64_t scarab_uma_frames_crossed_over_budget(void) { return g_over_budget_frames; }
