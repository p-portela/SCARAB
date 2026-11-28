// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// present_adapter_selftest.cpp -- exercises the present-adapter's translation
// tables and its notification/statistics path with a mocked swapchain, so the
// layer's own semantics can be verified with no GPU and no device (including
// under Wine on Linux).
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "present_adapter.h"

static int fails = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

// --- the mock swapchain ----------------------------------------------------
struct Mock {
    int      present_calls;
    uint32_t last_sync_interval;
    uint32_t last_present_flags;
    long     present_rc;

    int      gfs_calls;
    XtlPcFrameStatistics stats;
    long     gfs_rc;

    int      wait_calls;
    long     wait_rc;

    int      mfl_calls;
    uint32_t last_frames;
    long     mfl_rc;
};

static long mock_present(void* sc, uint32_t sync_interval, uint32_t flags) {
    Mock* m = (Mock*)sc;
    m->present_calls++;
    m->last_sync_interval = sync_interval;
    m->last_present_flags = flags;
    return m->present_rc;
}
static long mock_gfs(void* sc, XtlPcFrameStatistics* out) {
    Mock* m = (Mock*)sc;
    m->gfs_calls++;
    if (m->gfs_rc == 0 && out) *out = m->stats;
    return m->gfs_rc;
}
static long mock_wait(void* sc) {
    Mock* m = (Mock*)sc;
    m->wait_calls++;
    return m->wait_rc;
}
static long mock_mfl(void* sc, uint32_t frames) {
    Mock* m = (Mock*)sc;
    m->mfl_calls++;
    m->last_frames = frames;
    return m->mfl_rc;
}

static const XtlPresentOps kOps = { mock_present, mock_gfs, mock_wait, mock_mfl };

// --- log capture -----------------------------------------------------------
static int  log_lines = 0;
static char log_last[512];
static void capture_log(const char* line) {
    log_lines++;
    strncpy(log_last, line, sizeof(log_last) - 1);
    log_last[sizeof(log_last) - 1] = '\0';
}

int main() {
    printf("present-adapter self-test\n");
    fflush(stdout);
    scarab_present_set_log(&capture_log);

    XtlPresentTranslation t;

    // --- mode flags: variable refresh -> tearing ---------------------------
    check(scarab_translate_mode_flags(DXGICONS_MODE_FLAG_VARIABLE_REFRESH_RATE, &t) == 0,
          "mode flags translate");
    check(t.pc_flags == XTL_DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING && t.tearing == 1,
          "variable refresh -> ALLOW_TEARING swap-chain flag");
    check(t.loss == 0 && t.divergence == NULL, "variable refresh is an exact translation");
    check(scarab_translate_mode_flags(DXGICONS_MODE_FLAG_NONE, &t) == 0 && t.pc_flags == 0 &&
              t.tearing == 0,
          "mode flag NONE -> no tearing");
    check(scarab_translate_mode_flags(0x80000000u, &t) == 0 && t.unhandled != 0 && t.loss != 0,
          "unknown mode flag is reported unhandled, not dropped");
    check(scarab_translate_mode_flags(0, NULL) == XTL_PRESENT_REFUSED, "null out refused");

    // --- present flags: variable refresh, preserve, unknown ---------------
    check(scarab_translate_present_flags(0, &t) == 0 &&
              t.pc_flags == XTL_DXGI_PRESENT_ALLOW_TEARING && t.tearing == 1,
          "present without DISABLE_VRR -> PRESENT_ALLOW_TEARING");
    check(scarab_translate_present_flags(DXGICONS_PRESENT_DISABLE_VARIABLE_REFRESH_RATE, &t) == 0 &&
              t.pc_flags == 0 && t.tearing == 0,
          "DISABLE_VARIABLE_REFRESH_RATE -> vsync-locked present");
    check(scarab_translate_present_flags(DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER, &t) == 0 &&
              (t.unhandled & DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER) != 0 && t.loss == 1 &&
              t.divergence != NULL,
          "PRESERVE_FRAMEBUFFER is recorded as a divergence, not silently mapped");
    check(scarab_translate_present_flags(0x00000002u, &t) == 0 && t.unhandled == 0x00000002u,
          "unknown present flag reported unhandled");

    // --- upscale filter table ---------------------------------------------
    check(scarab_translate_upscale_filter(DXGICONS_PRESENT_UPSCALE_FILTER_DEFAULT, &t) == 0 &&
              t.pc_scaling == XTL_DXGI_SCALING_STRETCH && t.loss == 0,
          "filter DEFAULT -> stretch, no loss");
    check(scarab_translate_upscale_filter(DXGICONS_PRESENT_UPSCALE_FILTER_BILINEAR, &t) == 0 &&
              t.pc_scaling == XTL_DXGI_SCALING_STRETCH && t.loss == 1 && t.divergence != NULL,
          "filter BILINEAR -> stretch with a loss note");
    static const uint32_t lanczos[] = {
        DXGICONS_PRESENT_UPSCALE_FILTER_SINC4,      DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS4,
        DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6,   DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6_SOFT,
        DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS8,   DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS10,
    };
    for (unsigned i = 0; i < sizeof(lanczos) / sizeof(lanczos[0]); i++) {
        t.loss = 0;
        check(scarab_translate_upscale_filter(lanczos[i], &t) == 0 && t.loss == 1 &&
                  t.divergence != NULL,
              "console sinc/Lanczos filter logs the PC quality loss");
    }
    check(scarab_translate_upscale_filter(DXGICONS_PRESENT_UPSCALE_FILTER_MASK, &t) ==
              XTL_PRESENT_REFUSED,
          "reserved filter mask value refused");
    check(scarab_translate_upscale_filter(0, NULL) == XTL_PRESENT_REFUSED, "filter null out refused");

    // --- swap-chain flags --------------------------------------------------
    check(scarab_translate_swap_chain_flags(DXGICONS_SWAP_CHAIN_FLAG_AUTOMATIC_GAMEDVR_TONEMAP, &t) ==
              0 &&
              (t.unhandled & DXGICONS_SWAP_CHAIN_FLAG_AUTOMATIC_GAMEDVR_TONEMAP) != 0 &&
              t.loss == 1 && t.divergence != NULL,
          "AUTOMATIC_GAMEDVR_TONEMAP has no PC equivalent (recorded)");
    check(scarab_translate_swap_chain_flags(DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_sRGB_TO_REC709, &t) ==
              0 &&
              t.loss == 1 && t.pc_flags == 0,
          "console colorimetry flag recorded, no PC swap-chain flag produced");

    // --- registry ----------------------------------------------------------
    Mock a;
    memset(&a, 0, sizeof(a));
    check(scarab_present_register_swapchain(&a, &kOps, 1u) == 0, "register swapchain id 1");
    check(scarab_present_register_swapchain(&a, &kOps, 1u) == XTL_PRESENT_REFUSED,
          "duplicate id refused");
    check(scarab_present_register_swapchain(NULL, &kOps, 2u) == XTL_PRESENT_REFUSED,
          "null swapchain refused");

    // --- present-array over a mock: variable refresh ----------------------
    const uint32_t ids[1] = { 1u };
    log_lines = 0;
    check(scarab_present_array(ids, 1, 0) == XTL_PRESENT_TRANSLATED, "present-array translated");
    check(a.present_calls == 1 && a.last_sync_interval == 0 &&
              a.last_present_flags == XTL_DXGI_PRESENT_ALLOW_TEARING,
          "present-array presents with sync interval 0 + ALLOW_TEARING");
    check(scarab_present_array(ids, 1, DXGICONS_PRESENT_DISABLE_VARIABLE_REFRESH_RATE) ==
              XTL_PRESENT_TRANSLATED &&
              a.last_sync_interval == 1 && a.last_present_flags == 0,
          "present-array honours DISABLE_VARIABLE_REFRESH_RATE (vsync-locked)");
    check(scarab_present_array(ids, 1, DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER) ==
              XTL_PRESENT_DIVERGED,
          "present-array reports divergence for PRESERVE_FRAMEBUFFER");
    const uint32_t bad[1] = { 99u };
    check(scarab_present_array(bad, 1, 0) == XTL_PRESENT_REFUSED, "unregistered id refused");
    check(scarab_present_array(NULL, 0, 0) == XTL_PRESENT_REFUSED, "empty present-array refused");

    // --- notifications -----------------------------------------------------
    log_lines = 0;
    check(scarab_present_set_frame_notification(DXGICONS_FRAME_NOTIFICATION_FLIPPED, 42, NULL) ==
              XTL_PRESENT_DIVERGED,
          "frame notification reports divergence");
    check(a.mfl_calls == 1 && a.last_frames == 1, "frame notification bounds latency on the PC");
    check(log_lines >= 1, "frame notification logged a divergence line");
    check(scarab_present_set_vline_notification(DXGICONS_VLINECOUNTER0, 540, NULL) ==
              XTL_PRESENT_DIVERGED,
          "vline notification reports divergence");
    check(scarab_present_wait_for_vblank(1u) == XTL_PRESENT_TRANSLATED && a.wait_calls == 1,
          "wait-for-vblank maps to the PC primitive");
    check(scarab_present_wait_for_vblank(77u) == XTL_PRESENT_REFUSED,
          "wait-for-vblank on an unregistered id refused");

    // --- frame statistics --------------------------------------------------
    a.stats.present_count = 5;
    a.stats.present_refresh_count = 7;
    a.stats.sync_refresh_count = 1234;
    a.stats.sync_qpc_time = 0x1111222233334444ull;
    a.stats.sync_gpu_time = 0x5555666677778888ull;
    DXGICONS_FRAME_STATISTICS cs;
    memset(&cs, 0xaa, sizeof(cs));
    check(scarab_present_get_frame_statistics(1u, &cs) == XTL_PRESENT_TRANSLATED && a.gfs_calls == 1,
          "frame statistics translated via GetFrameStatistics");
    check(cs.vsync_count == 1234 && cs.cpu_time_vsync == 0x1111222233334444ull &&
              cs.gpu_time_vsync == 0x5555666677778888ull,
          "PC vsync timeline folded into the console structure");
    check(cs.cpu_time_present_called == 0 && cs.gpu_count_title_used == 0 &&
              cs.percent_scanned == 0.0f && cs.cookie[0] == NULL && cs.cookie[1] == NULL,
          "console-only fields the PC cannot supply stay zero (never invented)");
    check(scarab_present_get_frame_statistics(1u, NULL) == XTL_PRESENT_REFUSED,
          "null stats out refused");
    check(scarab_present_get_frame_statistics(77u, &cs) == XTL_PRESENT_REFUSED,
          "stats on an unregistered id refused");

    // --- a failing Present is graded, not swallowed -----------------------
    a.present_rc = 0x80004005L; // E_FAIL
    log_lines = 0;
    check(scarab_present_array(ids, 1, 0) == XTL_PRESENT_REFUSED && log_lines >= 1,
          "a failed Present is refused and logged, not reported as success");
    a.present_rc = 0;

    check(scarab_present_unregister_swapchain(1u) == 0 &&
              scarab_present_unregister_swapchain(1u) == XTL_PRESENT_REFUSED,
          "unregister then a second unregister is refused");

    printf(fails == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
    return fails;
}
