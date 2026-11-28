// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
//
// present_adapter.cpp -- the console DXGI presentation surface translated onto
// PC DXGI, plus the registry of PC swapchains the console present-array drives.
//
// The rule is the project's: grade every call. A translation either produces a
// real PC value, records in `divergence`/`loss` what could not be represented,
// or refuses. Nothing is dropped silently, and nothing reports success for work
// that did not happen.

#include "present_adapter.h"

#include <stddef.h>
#include <string.h>
#include <stdio.h>

// The real platform declarations, used only to prove the mirror constants and
// the frame-statistics layout below are the genuine ones. Nothing here links a
// COM call, so the translation path needs no GPU and no device.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_4.h>

static_assert((uint32_t)DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING ==
                  XTL_DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING,
              "XTL tearing swap-chain flag must equal the platform's");
static_assert((uint32_t)DXGI_PRESENT_ALLOW_TEARING == XTL_DXGI_PRESENT_ALLOW_TEARING,
              "XTL tearing present flag must equal the platform's");
static_assert((uint32_t)DXGI_SCALING_STRETCH == XTL_DXGI_SCALING_STRETCH,
              "XTL stretch scaling must equal the platform's");
static_assert((uint32_t)DXGI_SCALING_NONE == XTL_DXGI_SCALING_NONE,
              "XTL none scaling must equal the platform's");

static_assert(sizeof(DXGI_FRAME_STATISTICS) == sizeof(XtlPcFrameStatistics),
              "XtlPcFrameStatistics must be byte-exact with DXGI_FRAME_STATISTICS");
static_assert(offsetof(DXGI_FRAME_STATISTICS, PresentCount) ==
                  offsetof(XtlPcFrameStatistics, present_count), "PresentCount offset");
static_assert(offsetof(DXGI_FRAME_STATISTICS, PresentRefreshCount) ==
                  offsetof(XtlPcFrameStatistics, present_refresh_count), "PresentRefreshCount offset");
static_assert(offsetof(DXGI_FRAME_STATISTICS, SyncRefreshCount) ==
                  offsetof(XtlPcFrameStatistics, sync_refresh_count), "SyncRefreshCount offset");
static_assert(offsetof(DXGI_FRAME_STATISTICS, SyncQPCTime) ==
                  offsetof(XtlPcFrameStatistics, sync_qpc_time), "SyncQPCTime offset");
static_assert(offsetof(DXGI_FRAME_STATISTICS, SyncGPUTime) ==
                  offsetof(XtlPcFrameStatistics, sync_gpu_time), "SyncGPUTime offset");

// ---------------------------------------------------------------------------
// Divergence log. Defaults to stdout (plain printf + fflush, the repo's style).
// ---------------------------------------------------------------------------

static void default_log(const char* line) {
    printf("%s\n", line);
    fflush(stdout);
}
static XtlPresentLog g_log = &default_log;

void scarab_present_set_log(XtlPresentLog fn) { g_log = fn; }

static void log_line(const char* text) {
    if (g_log) g_log(text);
}

// ---------------------------------------------------------------------------
// Translation tables
// ---------------------------------------------------------------------------

int scarab_translate_mode_flags(uint32_t f, XtlPresentTranslation* out) {
    if (!out) return XTL_PRESENT_REFUSED;
    memset(out, 0, sizeof(*out));

    if (f & (uint32_t)DXGICONS_MODE_FLAG_VARIABLE_REFRESH_RATE) {
        // Variable refresh on the console is a tearing presentation; the PC
        // enables it with ALLOW_TEARING on the swapchain and the present call.
        out->pc_flags |= XTL_DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        out->tearing = 1;
    }
    out->unhandled = f & ~(uint32_t)DXGICONS_MODE_FLAG_VARIABLE_REFRESH_RATE;
    if (out->unhandled) {
        out->loss = 1;
        out->divergence = "console mode flags beyond VARIABLE_REFRESH_RATE have no PC swap-chain flag";
    }
    return XTL_PRESENT_TRANSLATED;
}

int scarab_translate_upscale_filter(uint32_t filter, XtlPresentTranslation* out) {
    if (!out) return XTL_PRESENT_REFUSED;
    memset(out, 0, sizeof(*out));

    switch (filter) {
    case DXGICONS_PRESENT_UPSCALE_FILTER_DEFAULT:
        out->pc_scaling = XTL_DXGI_SCALING_STRETCH;
        return XTL_PRESENT_TRANSLATED; // driver default, no explicit filter

    case DXGICONS_PRESENT_UPSCALE_FILTER_BILINEAR:
        out->pc_scaling = XTL_DXGI_SCALING_STRETCH;
        out->loss = 1;
        out->divergence = "console bilinear upscale has no PC present filter; DXGI_SCALING_STRETCH is the nearest";
        return XTL_PRESENT_TRANSLATED;

    case DXGICONS_PRESENT_UPSCALE_FILTER_SINC4:
    case DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS4:
    case DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6:
    case DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6_SOFT:
    case DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS8:
    case DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS10:
        // The PC present path has no sinc/Lanczos resampler. The closest is a
        // plain filtered stretch; the console filter's quality is lost.
        out->pc_scaling = XTL_DXGI_SCALING_STRETCH;
        out->loss = 1;
        out->divergence = "PC present has no sinc/Lanczos filter; nearest is DXGI_SCALING_STRETCH, console filter quality is lost";
        return XTL_PRESENT_TRANSLATED;

    case DXGICONS_PRESENT_UPSCALE_FILTER_MASK:
        // The mask itself is a reserved value, not a filter.
        return XTL_PRESENT_REFUSED;

    default:
        out->pc_scaling = XTL_DXGI_SCALING_STRETCH;
        out->loss = 1;
        out->divergence = "unrecognised console upscale filter; nearest is DXGI_SCALING_STRETCH";
        return XTL_PRESENT_TRANSLATED;
    }
}

int scarab_translate_present_flags(uint32_t f, XtlPresentTranslation* out) {
    if (!out) return XTL_PRESENT_REFUSED;
    memset(out, 0, sizeof(*out));

    const uint32_t known = DXGICONS_PRESENT_DISABLE_VARIABLE_REFRESH_RATE |
                           DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER |
                           DXGICONS_PRESENT_UPSCALE_FILTER_MASK;

    // Variable refresh is on unless the present disables it. The PC expresses it
    // as DXGI_PRESENT_ALLOW_TEARING (with sync interval 0); disabling it means a
    // classic vsync-locked present (sync interval >= 1).
    if ((f & DXGICONS_PRESENT_DISABLE_VARIABLE_REFRESH_RATE) == 0) {
        out->pc_flags |= XTL_DXGI_PRESENT_ALLOW_TEARING;
        out->tearing = 1;
    }

    // The upscale filter travels in the same word; grade it through its own
    // translation so the loss note is the filter's.
    {
        XtlPresentTranslation up;
        if (scarab_translate_upscale_filter(f & DXGICONS_PRESENT_UPSCALE_FILTER_MASK, &up) == 0) {
            out->pc_scaling = up.pc_scaling;
            if (up.loss) {
                out->loss = 1;
                out->divergence = up.divergence;
            }
        }
    }

    if (f & DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER) {
        // No DXGI present flag preserves the framebuffer. On the PC a
        // flip-model swapchain's buffer contents are defined by buffer index, so
        // this is a swap-effect / buffer-count decision, not a present flag.
        out->unhandled |= DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER;
        out->loss = 1;
        out->divergence = "PRESERVE_FRAMEBUFFER has no PC present flag; flip-model content is defined by buffer index (swap effect / buffer count)";
    }

    const uint32_t unknown = f & ~known;
    if (unknown) {
        out->unhandled |= unknown;
        out->loss = 1;
        if (!out->divergence) out->divergence = "unknown console present flags";
    }
    return XTL_PRESENT_TRANSLATED;
}

int scarab_translate_swap_chain_flags(uint32_t f, XtlPresentTranslation* out) {
    if (!out) return XTL_PRESENT_REFUSED;
    memset(out, 0, sizeof(*out));

    const uint32_t known = DXGICONS_SWAP_CHAIN_FLAG_QUANTIZATION_RGB_LIMITED |
                           DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_sRGB_TO_REC709 |
                           DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_RGB_BT2020_ST2084 |
                           DXGICONS_SWAP_CHAIN_FLAG_AUTOMATIC_GAMEDVR_TONEMAP;

    // None of the console swap-chain flags has a PC DXGI_SWAP_CHAIN_FLAG
    // counterpart; every one is reported unhandled rather than dropped.
    out->unhandled = f & known;

    if (f & DXGICONS_SWAP_CHAIN_FLAG_AUTOMATIC_GAMEDVR_TONEMAP) {
        out->loss = 1;
        out->divergence = "AUTOMATIC_GAMEDVR_TONEMAP has no PC swap-chain flag";
    }
    if (f & (DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_sRGB_TO_REC709 |
             DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_RGB_BT2020_ST2084)) {
        out->loss = 1;
        out->divergence = "console colorimetry swap-chain flags have no PC equivalent; PC colour space is set with IDXGISwapChain3::SetColorSpace1";
    }

    const uint32_t unknown = f & ~known;
    if (unknown) {
        out->unhandled |= unknown;
        out->loss = 1;
        if (!out->divergence) out->divergence = "unknown console swap-chain flags";
    }
    return XTL_PRESENT_TRANSLATED;
}

// ---------------------------------------------------------------------------
// Swapchain registry
// ---------------------------------------------------------------------------
// Deliberately not thread-safe: the console runtime presents from one render
// thread; if that ever changes, this table needs a lock.

typedef struct PresentTarget {
    uint32_t             id;
    void*                swapchain;
    const XtlPresentOps* ops;
    int                  used;
} PresentTarget;

static PresentTarget g_targets[XTL_PRESENT_MAX_TARGETS];

static PresentTarget* find_target(uint32_t id) {
    for (int i = 0; i < XTL_PRESENT_MAX_TARGETS; i++) {
        if (g_targets[i].used && g_targets[i].id == id) return &g_targets[i];
    }
    return NULL;
}

static PresentTarget* first_target(void) {
    for (int i = 0; i < XTL_PRESENT_MAX_TARGETS; i++) {
        if (g_targets[i].used) return &g_targets[i];
    }
    return NULL;
}

int scarab_present_register_swapchain(void* pc_swapchain, const XtlPresentOps* ops, uint32_t id) {
    if (!pc_swapchain || !ops) return XTL_PRESENT_REFUSED;
    if (find_target(id)) return XTL_PRESENT_REFUSED; // id already present
    for (int i = 0; i < XTL_PRESENT_MAX_TARGETS; i++) {
        if (!g_targets[i].used) {
            g_targets[i].used = 1;
            g_targets[i].id = id;
            g_targets[i].swapchain = pc_swapchain;
            g_targets[i].ops = ops;
            return XTL_PRESENT_TRANSLATED;
        }
    }
    log_line("present: swapchain registry is full - refused");
    return XTL_PRESENT_REFUSED;
}

int scarab_present_unregister_swapchain(uint32_t id) {
    PresentTarget* t = find_target(id);
    if (!t) return XTL_PRESENT_REFUSED;
    memset(t, 0, sizeof(*t));
    return XTL_PRESENT_TRANSLATED;
}

// ---------------------------------------------------------------------------
// The console present-array, driven over the registered PC swapchains
// ---------------------------------------------------------------------------

int scarab_present_array(const uint32_t* ids, uint32_t count, uint32_t console_present_flags) {
    if (!ids || count == 0) {
        log_line("present-array refused: empty target list");
        return XTL_PRESENT_REFUSED;
    }

    XtlPresentTranslation tr;
    scarab_translate_present_flags(console_present_flags, &tr);
    if (tr.loss && tr.divergence) {
        char buf[512];
        snprintf(buf, sizeof(buf), "present-array divergence: %s", tr.divergence);
        log_line(buf);
    }
    if (tr.unhandled) {
        char buf[256];
        snprintf(buf, sizeof(buf), "present-array: console flags 0x%08x have no PC equivalent",
                 (unsigned)tr.unhandled);
        log_line(buf);
    }

    // Variable refresh (tearing) presents with sync interval 0; otherwise the
    // present is vsync-locked.
    const uint32_t sync_interval = tr.tearing ? 0u : 1u;

    int rc = tr.loss ? XTL_PRESENT_DIVERGED : XTL_PRESENT_TRANSLATED;

    for (uint32_t i = 0; i < count; i++) {
        PresentTarget* t = find_target(ids[i]);
        if (!t) {
            char buf[160];
            snprintf(buf, sizeof(buf), "present-array: id %u is not registered - refused", (unsigned)ids[i]);
            log_line(buf);
            rc = XTL_PRESENT_REFUSED;
            continue;
        }
        if (!t->ops->present) {
            char buf[160];
            snprintf(buf, sizeof(buf), "present-array: id %u has no Present op - refused", (unsigned)ids[i]);
            log_line(buf);
            rc = XTL_PRESENT_REFUSED;
            continue;
        }
        long hr = t->ops->present(t->swapchain, sync_interval, tr.pc_flags);
        if (hr != 0) {
            char buf[160];
            snprintf(buf, sizeof(buf), "present-array: id %u Present failed (0x%08lx) - refused",
                     (unsigned)ids[i], (unsigned long)hr);
            log_line(buf);
            rc = XTL_PRESENT_REFUSED;
        }
    }
    return rc;
}

// ---------------------------------------------------------------------------
// Frame / vblank notifications
// ---------------------------------------------------------------------------

static const char* notification_name(uint32_t n) {
    switch (n) {
    case DXGICONS_FRAME_NOTIFICATION_QUEUED:    return "QUEUED";
    case DXGICONS_FRAME_NOTIFICATION_COMPLETED: return "COMPLETED";
    case DXGICONS_FRAME_NOTIFICATION_FLIPPED:   return "FLIPPED";
    default:                                    return "unknown";
    }
}

int scarab_present_set_frame_notification(uint32_t notification, uint64_t frame_index,
                                          void* event_handle) {
    (void)event_handle; // a console event handle; the PC side signals no event
    PresentTarget* t = first_target();
    if (!t) {
        log_line("frame notification refused: no registered swapchain");
        return XTL_PRESENT_REFUSED;
    }

    // The nearest real PC primitive is a latency bound, not an event source.
    long hr = -1;
    if (t->ops->set_maximum_frame_latency)
        hr = t->ops->set_maximum_frame_latency(t->swapchain, 1u);

    char buf[384];
    snprintf(buf, sizeof(buf),
             "frame notification (%s, frame %llu): console display-engine event has no PC "
             "source; applied SetMaximumFrameLatency(1) (0x%08lx); no event will be signalled",
             notification_name(notification), (unsigned long long)frame_index, (unsigned long)hr);
    log_line(buf);
    return XTL_PRESENT_DIVERGED;
}

int scarab_present_set_vline_notification(uint32_t vline_counter, uint32_t scanline,
                                          void* event_handle) {
    (void)event_handle;
    PresentTarget* t = first_target();
    if (!t) {
        log_line("vline notification refused: no registered swapchain");
        return XTL_PRESENT_REFUSED;
    }
    char buf[384];
    snprintf(buf, sizeof(buf),
             "vline notification (counter %u, scanline %u): the PC has no scanline "
             "notification; nearest is IDXGIOutput::WaitForVBlank (use "
             "scarab_present_wait_for_vblank); no event will be signalled",
             (unsigned)vline_counter, (unsigned)scanline);
    log_line(buf);
    return XTL_PRESENT_DIVERGED;
}

int scarab_present_wait_for_vblank(uint32_t id) {
    PresentTarget* t = find_target(id);
    if (!t || !t->ops->wait_for_vblank) return XTL_PRESENT_REFUSED;
    long hr = t->ops->wait_for_vblank(t->swapchain);
    if (hr != 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "wait-for-vblank: id %u failed (0x%08lx)", (unsigned)id,
                 (unsigned long)hr);
        log_line(buf);
        return XTL_PRESENT_REFUSED;
    }
    return XTL_PRESENT_TRANSLATED;
}

// ---------------------------------------------------------------------------
// Frame statistics
// ---------------------------------------------------------------------------

int scarab_present_get_frame_statistics(uint32_t id, DXGICONS_FRAME_STATISTICS* out) {
    if (!out) return XTL_PRESENT_REFUSED;
    PresentTarget* t = find_target(id);
    if (!t || !t->ops->get_frame_statistics) return XTL_PRESENT_REFUSED;

    XtlPcFrameStatistics pc;
    memset(&pc, 0, sizeof(pc));
    long hr = t->ops->get_frame_statistics(t->swapchain, &pc);
    if (hr != 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "get-frame-statistics: id %u failed (0x%08lx)", (unsigned)id,
                 (unsigned long)hr);
        log_line(buf);
        return XTL_PRESENT_REFUSED;
    }

    // Fold the PC's (smaller) statistic set into the console structure. The PC
    // supplies only the vsync timeline; every other console field stays zero.
    memset(out, 0, sizeof(*out));
    out->vsync_count = pc.sync_refresh_count;
    out->cpu_time_vsync = pc.sync_qpc_time; // QPC time at the vsync
    out->gpu_time_vsync = pc.sync_gpu_time; // GPU time at the vsync
    return XTL_PRESENT_TRANSLATED;
}
