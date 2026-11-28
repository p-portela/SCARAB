// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  present_adapter.h -- the console DXGI presentation surface onto PC DXGI
// ===========================================================================
// Transcribed from the console platform's own D3D12/DXGI header -- the block
// the console runtime declares as its DXGI presentation surface (console modes,
// the present-array parameters, frame notifications/statistics, the present
// flags and the swap-chain flag). The vendor spellings are rewritten into the
// house vocabulary used across this repository: the console marker in a vendor
// console identifier is written CONS, exactly as the D3D12 side already does
// (see components/extension-wrapper/console_extensions.h, which keeps
// `D3D12CONS_*` where the vendor console header says otherwise). So a vendor
// console-prefixed presentation name becomes `DXGICONS_*` here. Numeric values
// are the vendor header's recorded values, not guesses.
//
// A structural difference to keep in view -- this is NOT a rename table:
//   * The console presents an *array* of swapchains/planes in one call; the PC
//     has one IDXGISwapChain per present target. The adapter keeps a registry
//     of PC swapchains and presents each in turn (scarab_present_array).
//   * The console drives frame/vblank notifications from its display engine.
//     The PC's nearest primitives are IDXGIOutput::WaitForVBlank and
//     IDXGISwapChain::SetMaximumFrameLatency; neither fires a per-frame event
//     at an arbitrary index, so the adapter records that divergence instead of
//     pretending an event was armed.
//   * The console reports per-plane presentation statistics; the PC's
//     IDXGISwapChain::GetFrameStatistics supplies a smaller set. Fields the PC
//     cannot supply are written as zero and never invented.
//   * The present flags and mode flags select console-only behaviour
//     (PRESERVE_FRAMEBUFFER, DISABLE_VARIABLE_REFRESH_RATE, the upscale
//     filters, automatic tonemap, colorimetry). Every translation below either
//     produces a real PC value, records the divergence, or refuses -- never a
//     silent success.
//
// The project rule holds here: never report success for something that did not
// happen. Every entry point grades its call.

#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// The console presentation surface (house vocabulary, vendor values).
// ---------------------------------------------------------------------------

// Mode flags. Vendor values: NONE = 0x0, VARIABLE_REFRESH_RATE = 0x1.
typedef enum DXGICONS_MODE_FLAGS {
    DXGICONS_MODE_FLAG_NONE                   = 0x0,
    DXGICONS_MODE_FLAG_VARIABLE_REFRESH_RATE  = 0x1,
} DXGICONS_MODE_FLAGS;

// Mode description. The vendor type carries DXGI_RATIONAL/DXGI_FORMAT/
// scanline-order/scaling fields plus the console mode flags; the enums are held
// as uint32_t here so the header stays dependency-light and C-callable.
typedef struct DXGICONS_MODE_DESC {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_rate_num;     // DXGI_RATIONAL.Numerator
    uint32_t refresh_rate_den;     // DXGI_RATIONAL.Denominator
    uint32_t format;               // DXGI_FORMAT
    uint32_t scanline_ordering;    // DXGI_MODE_SCANLINE_ORDER
    uint32_t scaling;              // DXGI_MODE_SCALING
    uint32_t flags;                // DXGICONS_MODE_FLAGS
} DXGICONS_MODE_DESC;

// Present-array parameters (multiplane present; deprecated on the console).
typedef struct DXGICONS_PRESENTARRAY_PARAMETERS {
    int32_t  disable;               // BOOL
    int32_t  use_previous_buffer;   // BOOL
    struct { int32_t left, top, right, bottom; } source_rect;   // RECT
    struct { int32_t x, y; } dest_rect_upper_left;             // POINT
    float    scale_factor_vert;
    float    scale_factor_horz;
    void*    cookie;
    uint32_t flags;                 // DXGICONS_PRESENT_*
} DXGICONS_PRESENTARRAY_PARAMETERS;

// Presentation statistics (deprecated on the console). The PC can supply only
// the vsync timeline below; the rest stay zero.
typedef struct DXGICONS_FRAME_STATISTICS {
    // CPU time line
    uint64_t cpu_time_present_called;
    uint64_t cpu_time_added_to_queue;
    uint32_t queue_length_added_to_queue;

    // GPU time line
    uint64_t cpu_time_frame_complete;
    uint64_t gpu_time_frame_complete;
    uint64_t gpu_count_title_used;
    uint64_t gpu_count_system_used;

    // Display time line
    uint64_t cpu_time_vsync;
    uint64_t gpu_time_vsync;
    uint64_t cpu_time_flip;
    uint64_t gpu_time_flip;
    uint64_t vsync_count;
    float    percent_scanned;

    void*    cookie[2];
} DXGICONS_FRAME_STATISTICS;

// VLine counter selector (two scanline counters on the console).
typedef enum DXGICONS_VLINECOUNTER {
    DXGICONS_VLINECOUNTER0 = 0,
    DXGICONS_VLINECOUNTER1 = 1,
} DXGICONS_VLINECOUNTER;

// Frame notifications. Which point in the frame the notification marks.
typedef enum DXGICONS_FRAME_NOTIFICATION {
    DXGICONS_FRAME_NOTIFICATION_QUEUED    = 0,
    DXGICONS_FRAME_NOTIFICATION_COMPLETED = 1,
    DXGICONS_FRAME_NOTIFICATION_FLIPPED   = 2,
} DXGICONS_FRAME_NOTIFICATION;

// Present flags. Values are the vendor header's own:
#define DXGICONS_PRESENT_UPSCALE_FILTER_DEFAULT     0x00000000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_BILINEAR    0x00100000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_SINC4       0x00200000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS4    0x00300000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6    0x00400000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS6_SOFT 0x00500000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS8    0x00600000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_LANCZOS10   0x00700000u
#define DXGICONS_PRESENT_UPSCALE_FILTER_MASK        0x00F00000u
#define DXGICONS_PRESENT_DISABLE_VARIABLE_REFRESH_RATE 0x01000000u
#define DXGICONS_PRESENT_PRESERVE_FRAMEBUFFER       0x10000000u

// Swap-chain flags. The console appends these to the DXGI_SWAP_CHAIN_FLAG set;
// the aliases that name other consoles are omitted -- they are sums of the
// values below and would only re-introduce a vendor platform name.
#define DXGICONS_SWAP_CHAIN_FLAG_QUANTIZATION_RGB_FULL      0x00000000u
#define DXGICONS_SWAP_CHAIN_FLAG_QUANTIZATION_RGB_LIMITED   0x00100000u
#define DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_sRGB_TO_REC709 0x00200000u
#define DXGICONS_SWAP_CHAIN_FLAG_COLORIMETRY_RGB_BT2020_ST2084 0x00800000u
#define DXGICONS_SWAP_CHAIN_FLAG_AUTOMATIC_GAMEDVR_TONEMAP  0x02000000u

// ---------------------------------------------------------------------------
// The PC targets these map onto. The values mirror the public platform (DXGI)
// constants; present_adapter.cpp static_asserts them against the real
// <dxgi1_4.h> so a drift in this table cannot compile.
// ---------------------------------------------------------------------------
#define XTL_DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING 0x00000800u
#define XTL_DXGI_PRESENT_ALLOW_TEARING         0x00000200u
#define XTL_DXGI_SCALING_STRETCH               0u
#define XTL_DXGI_SCALING_NONE                  1u

// Grade of a single translated call.
#define XTL_PRESENT_TRANSLATED 0   // a real PC value/behaviour was produced
#define XTL_PRESENT_DIVERGED   1   // accepted, but PC semantics differ (logged)
#define XTL_PRESENT_REFUSED   (-1) // unsupported input; nothing was done

// Result of translating a console flag set / filter onto the PC.
typedef struct XtlPresentTranslation {
    uint32_t pc_flags;      // DXGI swap-chain-flag or present-flag bits (XTL_DXGI_*)
    uint32_t pc_scaling;    // DXGI_SCALING_* value (XTL_DXGI_SCALING_*); upscale translation
    uint32_t unhandled;     // console bits (our numbering) with no PC equivalent
    uint32_t tearing;       // non-zero: variable refresh maps to tearing on this path
    uint32_t loss;          // non-zero: translation is lossy
    const char* divergence; // one-line loss note, or NULL when exact
} XtlPresentTranslation;

// Translate each console flag set / filter independently. Return 0 on success,
// XTL_PRESENT_REFUSED (-1) on a null out or a reserved/unknown input. Lossy
// translations return 0 but set `loss` and `divergence`; nothing is silently
// dropped -- whatever cannot be represented lands in `unhandled`.
int scarab_translate_mode_flags(uint32_t console_mode_flags, XtlPresentTranslation* out);
int scarab_translate_present_flags(uint32_t console_present_flags, XtlPresentTranslation* out);
int scarab_translate_swap_chain_flags(uint32_t console_swap_chain_flags, XtlPresentTranslation* out);
int scarab_translate_upscale_filter(uint32_t console_filter, XtlPresentTranslation* out);

// ---------------------------------------------------------------------------
// The swapchain registry and the PC operations the adapter drives.
// ---------------------------------------------------------------------------
//
// The real implementation points these at IDXGISwapChain4::Present,
// IDXGISwapChain::GetFrameStatistics, IDXGIOutput::WaitForVBlank and
// IDXGISwapChain::SetMaximumFrameLatency. Tests point them at mocks, so the
// translation path runs with no GPU and no device.

// A byte-exact mirror of the platform's DXGI_FRAME_STATISTICS (proved by a
// static_assert in present_adapter.cpp). Kept here so the header needs no
// <dxgi.h>.
typedef struct XtlPcFrameStatistics {
    uint32_t present_count;
    uint32_t present_refresh_count;
    uint32_t sync_refresh_count;
    uint64_t sync_qpc_time;
    uint64_t sync_gpu_time;
} XtlPcFrameStatistics;

typedef struct XtlPresentOps {
    // IDXGISwapChain::Present. Returns S_OK (0) on success.
    long (*present)(void* sc, uint32_t sync_interval, uint32_t dxgi_present_flags);
    // IDXGISwapChain::GetFrameStatistics.
    long (*get_frame_statistics)(void* sc, XtlPcFrameStatistics* out);
    // IDXGIOutput::WaitForVBlank.
    long (*wait_for_vblank)(void* sc);
    // IDXGISwapChain(2)::SetMaximumFrameLatency.
    long (*set_maximum_frame_latency)(void* sc, uint32_t frames);
} XtlPresentOps;

#define XTL_PRESENT_MAX_TARGETS 8

// Register a PC swapchain (an IDXGISwapChain4*) and the ops to drive it, under
// a caller-chosen id. Returns 0 on success, -1 on a bad argument or a full
// table.
int scarab_present_register_swapchain(void* pc_swapchain, const XtlPresentOps* ops, uint32_t id);
int scarab_present_unregister_swapchain(uint32_t id);

// Emulate the console's present-array over the registered swapchains: translate
// `console_present_flags` once, then Present each registered target in turn.
// Returns XTL_PRESENT_TRANSLATED if every target was presented with no loss,
// XTL_PRESENT_DIVERGED (1) if a loss/divergence was recorded, or
// XTL_PRESENT_REFUSED (-1) on a null/empty list or an id that is not
// registered.
int scarab_present_array(const uint32_t* ids, uint32_t count, uint32_t console_present_flags);

// Console frame/vblank notifications. On the PC neither has a true event
// source; the adapter invokes the nearest real primitive and reports the
// divergence. Return XTL_PRESENT_DIVERGED (1) when recorded, XTL_PRESENT_REFUSED
// (-1) when there is no registered target.
int scarab_present_set_frame_notification(uint32_t notification, uint64_t frame_index,
                                          void* event_handle);
int scarab_present_set_vline_notification(uint32_t vline_counter, uint32_t scanline,
                                          void* event_handle);

// The one vblank primitive the PC really has: IDXGIOutput::WaitForVBlank.
// Returns XTL_PRESENT_TRANSLATED (0) on success, XTL_PRESENT_REFUSED (-1).
int scarab_present_wait_for_vblank(uint32_t id);

// Presentation statistics: the PC's IDXGISwapChain::GetFrameStatistics, folded
// into the console structure. Fields the PC cannot supply are zero. Returns
// XTL_PRESENT_TRANSLATED (0) on success, XTL_PRESENT_REFUSED (-1) on a bad
// argument or an unregistered id.
int scarab_present_get_frame_statistics(uint32_t id, DXGICONS_FRAME_STATISTICS* out);

// Divergence log sink. Defaults to stdout (plain printf + fflush, the repo's
// logging style); set NULL to silence.
typedef void (*XtlPresentLog)(const char* line);
void scarab_present_set_log(XtlPresentLog fn);

#ifdef __cplusplus
}
#endif
