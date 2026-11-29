// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  uma_tiering.h -- console unified-memory semantics on a discrete PC adapter
// ===========================================================================
//  Implements artifacts/handoff/03-memory-strategy-uma-to-pc.md, M1/M2/M4/M5/M6:
//
//    M1  a placement policy mapping XMem band flags onto D3D12 heap placement;
//    M2  a residency manager over ID3D12Pageable objects, driven by
//        MakeResident / Evict and the DXGI budget-change notification;
//    M4  a seam for GPU-visible title-allocated pages (reserved resources +
//        UpdateTileMappings) beside the CPU-visible placeholder path;
//    M5  the two-band working-set accounting the XMem surface reports;
//    M6  transfer / prefetch / trim as documented residency transitions.
//
//  Feasibility honesty (the design doc's own verdict): a PC has no second
//  memory speed. The two-band split is a *hint* honoured by a placement
//  heuristic; the divergence is logged, never claimed away. Nothing here models
//  DCC/HTILE, and nothing here invents a hardware band. Limits are policy,
//  sourced from the DXGI budget API where one answers, and labelled "recorded"
//  where they are ours.
//
//  This header is deliberately free of d3d12.h: the adapter is CPU-side logic
//  and must stay testable with no GPU and no console. The D3D12 enum values it
//  names are D3D12's own, quoted from the PC d3d12.h, so a caller can pass
//  them straight through to the real runtime.

#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- grades (house rule: real / recorded / refused) -------------------------
enum {
    XTL_GRADE_REAL     = 0,  // the PC genuinely did this
    XTL_GRADE_RECORDED = 1,  // a decision we book but cannot enforce here
    XTL_GRADE_REFUSED  = 2   // no PC equivalent; mapped to a safe fallback
};

// How many individual refusal lines a per-reference or per-allocation path may
// emit before it switches to a per-frame summary. The counters stay exact; only
// the log volume is bounded. A stress probe drove 200k hostile allocations
// through these paths and produced 22 MB of stdout, which is its own defect in a
// shim that ships inside the title's process.
#define XTL_REFUSAL_LOG_LIMIT 16

// --- the two bands ----------------------------------------------------------
// Values are ours; the console's own band carriers are the flag bits in xmem.h.
enum { XTL_BAND_STANDARD = 0, XTL_BAND_OPTIMAL = 1 };

// --- the band model (M5) ----------------------------------------------------
// Limits are bytes and are *policy*, never a console constant presented as a PC
// fact. `optimal_limit` is the VRAM (LOCAL segment) budget minus headroom;
// `standard_limit` is the system-RAM (NON_LOCAL) overflow budget minus headroom.
typedef struct XtlBandModel {
    uint64_t optimal_limit;   // GPU-optimal band cap
    uint64_t optimal_used;    // bytes charged to the optimal band
    uint64_t standard_limit;  // standard band cap
    uint64_t standard_used;   // bytes charged to the standard band
    uint64_t peak;            // peak of (optimal_used + standard_used)
} XtlBandModel;

// Headroom reserved from every segment for the OS/compositor, which on a PC
// shares the adapter with the title (the console's title had the band to
// itself). Conservative by design -- design doc risk #2.
#define XTL_BUDGET_HEADROOM_PERCENT 15

// The fallback VRAM model used only when no adapter answers: this shim has no
// device, so the discrete VRAM size is unknowable. We model it as
// min(RAM/2, 8 GiB) and book the result as "recorded". A host with a real
// adapter should install the DXGI numbers instead (see scarab_uma_set_budget*).
#define XTL_VRAM_MODEL_RAM_PERCENT 50
#define XTL_VRAM_MODEL_CAP         (8ull << 30)

void scarab_band_model_clear(XtlBandModel* m);

// Fill the limits from a queried budget, applying XTL_BUDGET_HEADROOM_PERCENT.
// `local_budget` is the VRAM/LOCAL segment, `nonlocal_budget` the system-RAM/
// NON_LOCAL segment. Usage is left untouched (callers seed their own counters).
void scarab_band_model_from_budget(XtlBandModel* m, uint64_t local_budget,
                                   uint64_t nonlocal_budget);

// Set the limits directly (already-headroomed), for a policy the caller owns.
void scarab_band_model_set_limits(XtlBandModel* m, uint64_t optimal_limit,
                                  uint64_t standard_limit);

// Charge (add != 0) or release (add == 0) `bytes` against a band, maintaining
// `peak`. Returns 0 on success, -1 on a NULL model or unknown band. Releasing
// more than is charged clamps at zero rather than underflowing.
int scarab_band_model_account(XtlBandModel* m, int band, uint64_t bytes, int add);

// --- M1: placement policy ---------------------------------------------------
// D3D12 placement, expressed without pulling d3d12.h into a CPU-side test.
// The numeric values are D3D12's own (PC d3d12.h / d3d12_xs.h agree on them),
// stated so a caller can forward them unchanged.
enum {
    XTL_HEAP_COMMITTED       = 0,  // plain committed system memory (no D3D12 heap)
    XTL_HEAP_TYPE_DEFAULT    = 1,  // D3D12_HEAP_TYPE_DEFAULT
    XTL_HEAP_TYPE_UPLOAD     = 2,  // D3D12_HEAP_TYPE_UPLOAD
    XTL_HEAP_TYPE_READBACK   = 3,  // D3D12_HEAP_TYPE_READBACK
    XTL_HEAP_TYPE_CUSTOM     = 4,  // D3D12_HEAP_TYPE_CUSTOM
};
enum {
    XTL_MEMORY_POOL_NONE = 0,
    XTL_MEMORY_POOL_L0   = 1,  // D3D12_MEMORY_POOL_L0 (system RAM, CPU-optimal)
    XTL_MEMORY_POOL_L1   = 2,  // D3D12_MEMORY_POOL_L1 (VRAM, GPU-optimal)
};
enum {
    XTL_CPU_PAGE_NONE          = 0,
    XTL_CPU_PAGE_NOT_AVAILABLE = 1,  // D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE
    XTL_CPU_PAGE_WRITE_COMBINE = 2,  // D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE
    XTL_CPU_PAGE_WRITE_BACK    = 3,  // D3D12_CPU_PAGE_PROPERTY_WRITE_BACK
};

typedef struct XtlPlacement {
    uint32_t heap_type;          // XTL_HEAP_*
    uint32_t memory_pool;        // XTL_MEMORY_POOL_*
    uint32_t cpu_page_property;  // XTL_CPU_PAGE_*
    uint32_t pinned;             // 1 = make resident on init, never evict
    uint32_t demotable;          // 1 = eligible for Evict under budget pressure
    uint32_t band;               // XTL_BAND_* the allocation is charged to
    uint32_t grade;              // XTL_GRADE_*
    const char* reason;          // static one-line policy rationale
} XtlPlacement;

// What the caller is asking for. `xmem_flags` is the XMEM_* word (band bits +
// cpu/graphics/tool); `graphics`/`coherent` come from the allocation class
// (XALLOC memory type / page protection) and drive the incoherent-heap rule.
typedef struct XtlAllocIntent {
    uint64_t xmem_flags;
    uint64_t size;
    uint32_t graphics;
    uint32_t coherent;
} XtlAllocIntent;

// The M1 policy table, as one function. Returns 0 and fills `out` on success,
// -1 on a NULL argument. The policy is provisional and labelled: we do not yet
// know whether the title passes band flags (design doc risk #1).
int scarab_placement_for_intent(const XtlAllocIntent* intent, XtlPlacement* out);

// --- adapter capabilities: the ReBAR/SAM question (uma-plan item 5) ----------
// Whether a sizeable BAR window makes VRAM CPU-writable *in place* decides
// whether a System-RAM home is even the right answer for a GPU-visible Standard
// allocation: with ReBAR, the console's "one pool, CPU writes into the GPU's
// memory" shape is partly recoverable.
//
// Honesty: **no public API reports the BAR window.** DXGI's adapter description
// carries dedicated/shared memory, IDXGIAdapter3 carries the budget, and
// D3D12_FEATURE_ARCHITECTURE1 carries the UMA flag -- none of them the BAR size.
// So the probe reports what it can prove, leaves `rebar` zero and returns
// non-zero ("not provable") rather than deriving a number it made up; a host
// that knows installs the caps. Never invent a BAR size.
typedef struct XtlAdapterCaps {
    uint32_t uma;           // 1 = unified-memory adapter (the console's own case)
    uint32_t rebar;         // 1 = a sizeable BAR window covers VRAM
    uint64_t rebar_window;  // bytes of VRAM reachable by a CPU write (0 = unknown)
    uint64_t local_budget;  // VRAM/LOCAL budget (0 = unqueried)
    uint32_t grade;         // XTL_GRADE_* of where these came from
} XtlAdapterCaps;

// Install the caps (NULL clears them, returning to the lazy probe).
void scarab_adapter_caps_set(const XtlAdapterCaps* caps);

// The process-wide caps, probing once on first call.
XtlAdapterCaps scarab_adapter_caps(void);

// Best-effort real query. Returns 0 when an adapter answered for the budget,
// non-zero when nothing could be proved; either way `rebar` stays 0 unless a
// host installed it. Provisional and unverified on a host with no discrete
// adapter (or under Wine) -- never assumed to succeed.
int scarab_adapter_caps_probe(XtlAdapterCaps* out);

// The M1 policy, aware of the adapter. `caps` NULL means "use the process-wide
// caps". With no caps this is bit-for-bit the policy above; with ReBAR, a
// Standard-band GPU-visible allocation becomes CPU-writable VRAM in place
// (`CUSTOM` + `MEMORY_POOL_L1` + `WRITE_COMBINE`) instead of System RAM, which
// is the PC closest to the console's single pool.
int scarab_placement_for_intent_caps(const XtlAllocIntent* intent,
                                     const XtlAdapterCaps* caps, XtlPlacement* out);

// --- M2: residency manager --------------------------------------------------
#define XTL_RESIDENCY_MAX 256

// D3D12_RESIDENCY_PRIORITY values (PC d3d12.h), quoted so a caller can forward
// them to ID3D12Device1::SetResidencyPriority unchanged.
#define XTL_RESIDENCY_PRIORITY_MINIMUM 0x28000000u
#define XTL_RESIDENCY_PRIORITY_LOW     0x50000000u
#define XTL_RESIDENCY_PRIORITY_NORMAL  0x78000000u
#define XTL_RESIDENCY_PRIORITY_HIGH    0xa0010000u
#define XTL_RESIDENCY_PRIORITY_MAXIMUM 0xc8000000u

// The D3D12 residency verbs, as a vtable so a CPU-side test can drive the
// manager with no device. A host binds these to ID3D12Device::MakeResident /
// ID3D12Device::Evict / ID3D12Device1::SetResidencyPriority. When the vtable
// is NULL the manager still runs and books every decision as "recorded".
typedef struct XtlResidencyDevice {
    void* ctx;
    int (*make_resident)(void* ctx, void* pageable, uint32_t count);
    int (*evict)(void* ctx, void* pageable, uint32_t count);
    int (*set_priority)(void* ctx, void* pageable, uint32_t priority);
} XtlResidencyDevice;

typedef struct XtlResidencyEntry {
    void* pageable;    // ID3D12Pageable* (opaque; NULL in the no-device case)
    uint64_t size;
    uint32_t band;
    uint32_t pinned;
    uint32_t demotable;
    uint32_t priority;
    uint32_t resident;
    uint64_t id;
    uint32_t touches;  // GPU references counted this frame (M7)
    uint32_t promoted; // 1 when M7 moved it into VRAM, so only M7 demotes it
    uint32_t band_required;  // title asked for REQUIRED: M7 must not override it
    uint32_t priority_home;  // the placement's priority, restored on demotion
    uint64_t bytes_touched;  // bytes referenced this frame (item 6: rate awareness)
} XtlResidencyEntry;

typedef struct XtlResidencyManager {
    XtlResidencyEntry entries[XTL_RESIDENCY_MAX];
    uint32_t count;
    uint64_t next_id;
    XtlBandModel model;
    XtlResidencyDevice device;  // zeroed => recorded-only
    uint64_t decisions;
    uint64_t evictions;
    uint64_t refusals;
    uint64_t recorded;
    uint32_t hot_promotion;     // M7 master switch (off by default)
    uint32_t hot_threshold;     // touches per frame before promotion
    uint64_t promotions;
    uint64_t coverage_refusals; // touched, but too little of the allocation
    uint64_t rate_refusals;     // referenced faster than a residency move can pay
} XtlResidencyManager;

void scarab_residency_init(XtlResidencyManager* rm, const XtlResidencyDevice* device);
void scarab_residency_set_budget(XtlResidencyManager* rm, uint64_t local_budget,
                                 uint64_t nonlocal_budget);

// Register a pageable under the M1 policy. Charges its band. Returns a stable
// id (>= 1) or 0 if the manager is full / the intent is unplaceable.
uint64_t scarab_residency_add(XtlResidencyManager* rm, void* pageable,
                              const XtlAllocIntent* intent);
int scarab_residency_remove(XtlResidencyManager* rm, uint64_t id);

// MakeResident the required (pinned) set. Idempotent. Returns decisions made.
int scarab_residency_make_resident_required(XtlResidencyManager* rm);

// The budget loop: MakeResident the required set, then Evict lowest-priority
// demotable optimal-band entries until optimal_used <= optimal_limit; a
// standard-band overflow is refused (system RAM has no pool below it). One
// structured log line per decision. Returns the number of decisions.
int scarab_residency_enforce_budget(XtlResidencyManager* rm);

// M6 trimming: evict demotable entries, lowest priority first, until at least
// `want_bytes` have been released or nothing demotable remains.
int scarab_residency_trim(XtlResidencyManager* rm, uint64_t want_bytes);

// --- M7: hot-promotion (T04 step 7; the memory strategy's risk 3) ------------
// A STANDARD-band (system RAM) allocation the GPU reads every frame is slow
// while it stays there. Count GPU references per frame, promote the hot ones
// into the optimal band, and demote them back when they go idle.
//
// Off unless enabled: which allocations are actually hot is an assumption about
// the title we cannot check yet (T04 pitfalls), so the policy ships labelled
// provisional and every decision is logged like any other.
// --- item 6: the promotion decision is rate-aware, not count-aware ----------
// A 4 GiB atlas touched 8 times and a 1 KiB constant buffer touched 8 times are
// not the same thing, and a count-only threshold cannot tell them apart. So a
// promotion also requires the referenced bytes to cover
// XTL_HOT_COVERAGE_PERCENT of the allocation this frame, and a *rate* guard
// refuses what promotion cannot pay for -- an allocation the title references
// faster than one residency move can return.
#define XTL_HOT_COVERAGE_PERCENT 10
#define XTL_HOT_RATE_CAP_BYTES   (1ull << 30)   // ~1 GiB of references in one frame

// --- M4 tiling: the PC's fixed granularity --------------------------------
// D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES. The console chooses between 4K, 64K
// and 2M pages per allocation; a PC tiled resource has one size, so a mismatch
// is reported (TilingGranularityLoss) rather than rounded away.
#define XTL_PC_TILE_BYTES        (64ull * 1024ull)

#define XTL_HOT_TOUCH_THRESHOLD_DEFAULT 8

// Enable/disable the policy and set the per-frame touch threshold. Enabling
// clears any promotion already made. `threshold` 0 means the default.
void scarab_residency_set_hot_promotion(XtlResidencyManager* rm, int enabled,
                                        uint32_t threshold);

// Count one GPU reference to an entry this frame. Returns 0, or -1 for an
// unknown id or when the policy is off (so a caller can tell the two apart).
int scarab_residency_touch(XtlResidencyManager* rm, uint64_t id);

// Count one GPU reference *and the byte extent it touched*. Same return contract
// as scarab_residency_touch. This is the producer's entry point (uma-plan item
// 1): with an extent the promotion decision is rate-aware (item 6) -- a 4 GiB
// atlas touched eight times is not a 1 KiB constant buffer touched eight times.
int scarab_residency_touch_bytes(XtlResidencyManager* rm, uint64_t id,
                                 uint64_t bytes);

// Look up an entry by id. Returns 0 and copies it, or -1 when unknown. The
// frame-access producer uses it to learn the band of the resource it observed.
int scarab_residency_lookup(const XtlResidencyManager* rm, uint64_t id,
                            XtlResidencyEntry* out);

// End of frame: promote entries whose touches reached the threshold (only while
// the optimal band has room), demote promoted entries that went untouched, then
// clear the per-frame counters. Returns the number of decisions.
int scarab_residency_end_frame(XtlResidencyManager* rm);

// --- process-wide band model used by the XMem surface (M5) ------------------
// Install a budget obtained from IDXGIAdapter3::QueryVideoMemoryInfo. `grade`
// records whether the source was real (0) or our fallback model. Passing
// `has_source` = 0 returns the model to lazy discovery.
void scarab_uma_set_budget_source(uint64_t local_budget, uint64_t nonlocal_budget,
                                  uint64_t local_used, uint64_t nonlocal_used,
                                  int has_source);

// A snapshot of the process-wide band model (thread-safe).
XtlBandModel scarab_uma_global_model(void);

// The grade of the process-wide model's budget source: XTL_GRADE_REAL when an
// adapter budget was installed, XTL_GRADE_RECORDED when it came from the
// synthetic policy. Triggers lazy discovery on first call.
int scarab_uma_budget_grade(void);

// Charge/release bytes against a band of the process-wide model.
int scarab_uma_account(int band, uint64_t bytes, int add);

// Best-effort IDXGIAdapter3::QueryVideoMemoryInfo over dxgi.dll. Fills the
// LOCAL (VRAM) and NON_LOCAL (system RAM) budgets and usages; the adapter is
// chosen as the one with the largest LOCAL budget (the discrete GPU). Returns 0
// on success, non-zero when no adapter answered (headless / Wine), in which
// case the caller falls back to the recorded synthetic policy. Provisional and
// unverified on a host with no discrete adapter -- never assumed to succeed.
int scarab_uma_query_dxgi(uint64_t* local_budget, uint64_t* nonlocal_budget,
                          uint64_t* local_used, uint64_t* nonlocal_used);

// --- M6: transfer / prefetch ------------------------------------------------
// XMemTransferMemory partitions (Title/System/Tools) do not exist on a PC.
// Where a transfer is meaningful it is a residency transition; otherwise it is
// a documented no-op that returns success. `out_transition` reports which.
typedef struct XtlTransferResult {
    int      is_transition;  // 1 = mapped to a residency transition
    uint32_t grade;
    uint64_t bytes;
} XtlTransferResult;

int scarab_uma_transfer_memory(uint32_t transfer_type, uint64_t transfer_size,
                               XtlTransferResult* out);

// PrefetchMemoryX is CPDMA into the graphics L2; a PC has no user-mode
// equivalent. Documented no-op; returns XTL_GRADE_REFUSED.
int scarab_uma_prefetch_memory(void* address, uint64_t size);

// --- M4: GPU-visible physical pages -----------------------------------------
// The console lets a title allocate/map physical pages. On a PC the GPU-visible
// path is a reserved resource plus ID3D12CommandQueue::UpdateTileMappings; the
// CPU-visible aliasing path keeps the VirtualAlloc2/MapViewOfFile3 placeholder
// implementation in xmem.cpp. This vtable is the seam a host binds to a real
// device for the GPU-visible path; when NULL, GPU-visible mapping is refused
// (recorded), never faked.
typedef struct XtlGpuPageMapper {
    void* ctx;
    int (*create_reserved)(void* ctx, uint64_t bytes, void** out_resource);
    int (*update_tile_mappings)(void* ctx, void* resource, uint64_t first_page,
                                uint32_t page_count, const uint64_t* page_numbers);
    int (*release)(void* ctx, void* resource);
} XtlGpuPageMapper;

// The synthetic band boundary reported by XMemGetPhysicalMemoryLayout, in
// page numbers over the shim's one section. `page_size` is the console page
// unit. Pages >= *out_lowest_optimal are the GPU-optimal band; pages below it
// are standard. Both are derived from the process-wide band model.
void scarab_uma_physical_layout(uint64_t page_size, uint64_t section_bytes,
                                uint64_t* out_lowest_page,
                                uint64_t* out_lowest_optimal);

// The tiled half of M4 (uma-plan item 5): map GPU-visible physical pages through
// the seam above -- reserved resource + UpdateTileMappings -- instead of only
// reporting a synthetic layout. Returns 0 when the mapper honoured it; -1 with
// `out->reason` naming the refusal (no mapper bound, or the device refused).
//
// `console_page_size` is the page unit the title asked for (4K/64K/2M). PC
// tiling granularity is fixed at XTL_PC_TILE_BYTES (64 KiB, in uma_ring.h), so a
// console request that cannot be matched is *reported* -- TilingGranularityLoss,
// grade=recorded -- and never silently rounded to something the title did not
// ask for (design doc risk #5: translate and log the loss).
typedef struct XtlTiledMapResult {
    uint32_t    grade;        // XTL_GRADE_*
    uint64_t    bytes;
    uint32_t    pages;
    uint64_t    granularity;  // the granularity actually used
    const char* reason;       // static, never NULL
} XtlTiledMapResult;

int scarab_uma_map_gpu_pages(const XtlGpuPageMapper* mapper, uint64_t bytes,
                             uint64_t first_page, uint32_t page_count,
                             const uint64_t* page_numbers,
                             uint64_t console_page_size, XtlTiledMapResult* out);

#ifdef __cplusplus
}
#endif
