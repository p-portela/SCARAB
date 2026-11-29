// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// memory_adapter_selftest.cpp -- runs the flag translation, swizzle policy and
// xmem shim with no GPU and no console, so the layer's own semantics can be
// verified on any machine (including under Wine on Linux).
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory_adapter.h"
#include "xmem.h"
#include "uma_tiering.h"
#include "uma_ring.h"
#include "uma_access.h"

static int fails = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

// --- a mocked ID3D12Device residency vtable, so the manager's "real" grade is
// exercised without a GPU. The callbacks just count and record.
struct MockDevice {
    int make_resident_calls;
    int evict_calls;
    int set_priority_calls;
    uint32_t last_priority;
    void* last_pageable;
};
static int mock_make_resident(void* ctx, void* pageable, uint32_t count) {
    MockDevice* d = (MockDevice*)ctx;
    d->make_resident_calls += (int)count;
    d->last_pageable = pageable;
    return 0;
}
static int mock_evict(void* ctx, void* pageable, uint32_t count) {
    MockDevice* d = (MockDevice*)ctx;
    d->evict_calls += (int)count;
    d->last_pageable = pageable;
    return 0;
}
static int mock_set_priority(void* ctx, void* pageable, uint32_t prio) {
    MockDevice* d = (MockDevice*)ctx;
    d->set_priority_calls++;
    d->last_priority = prio;
    d->last_pageable = pageable;
    return 0;
}

// --- a mocked upload ring: one allocation, reused every frame (item 2) ------
struct MockRingDevice {
    int creates;
    int releases;
    int cpu_writes;
    uint64_t fence_next;
    void* buffer;
};
static int mock_ring_create(void* ctx, uint64_t bytes, void** out_cpu, void** out_resource) {
    MockRingDevice* d = (MockRingDevice*)ctx;
    d->creates++;
    if (!d->buffer) d->buffer = malloc((size_t)bytes);
    if (!d->buffer) return -1;
    memset(d->buffer, 0, (size_t)bytes);
    *out_cpu = d->buffer;
    *out_resource = d->buffer;   // the mock resource is the mapping itself
    return 0;
}
static void mock_ring_release(void* ctx, void* resource) {
    (void)resource;
    ((MockRingDevice*)ctx)->releases++;
}
static int mock_ring_fence_value(void* ctx, uint64_t* out_fence) {
    *out_fence = ((MockRingDevice*)ctx)->fence_next;
    return 0;
}
static int mock_ring_cpu_write(void* ctx, void* resource, uint64_t offset,
                               uint64_t bytes, uint64_t* out_fence) {
    MockRingDevice* d = (MockRingDevice*)ctx;
    (void)resource; (void)offset; (void)bytes;
    d->cpu_writes++;
    d->fence_next++;
    *out_fence = d->fence_next;
    return 0;
}

// --- a mocked GPU page mapper: reserved resource + UpdateTileMappings (M4) ---
struct MockMapper {
    int created;
    int mapped;
    int released;
};
static int mock_mapper_create(void* ctx, uint64_t bytes, void** out_resource) {
    MockMapper* m = (MockMapper*)ctx;
    (void)bytes;
    m->created++;
    *out_resource = (void*)0x9000;
    return 0;
}
static int mock_mapper_update(void* ctx, void* resource, uint64_t first_page,
                              uint32_t page_count, const uint64_t* page_numbers) {
    MockMapper* m = (MockMapper*)ctx;
    (void)resource; (void)first_page; (void)page_numbers;
    m->mapped += (int)page_count;
    return 0;
}
static int mock_mapper_release(void* ctx, void* resource) {
    (void)resource;
    ((MockMapper*)ctx)->released++;
    return 0;
}

int main() {
    printf("memory-adapter self-test\n");
    fflush(stdout);

    // --- T04 budget: install a mocked IDXGIAdapter3 budget up front so the
    // shim's band model is deterministic and never reaches for a real adapter
    // on this host. 12 GiB VRAM (a 12 GB card, the design's favourable case)
    // and 32 GiB system RAM. Seeds used=0 so the model counts only our own
    // allocations.
    const uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    const uint64_t kLocal = 12 * kGiB;
    const uint64_t kNonLocal = 32 * kGiB;
    scarab_uma_set_budget_source(kLocal, kNonLocal, 0, 0, 1);
    check(scarab_uma_budget_grade() == XTL_GRADE_REAL,
          "installed budget source is grade=real");

    // --- band model: headroom arithmetic, accounting, peak ---
    {
        XtlBandModel m;
        scarab_band_model_from_budget(&m, kLocal, kNonLocal);
        // 15% headroom reserved for the OS/compositor sharing the adapter.
        check(m.optimal_limit == kLocal - kLocal * 15 / 100 && m.optimal_limit == 10952166605ull,
              "optimal_limit = LOCAL budget minus 15% headroom");
        check(m.standard_limit == kNonLocal - kNonLocal * 15 / 100 &&
              m.standard_limit == 29205777613ull,
              "standard_limit = NON_LOCAL budget minus 15% headroom");
        check(scarab_band_model_account(&m, XTL_BAND_OPTIMAL, 1000, 1) == 0 &&
              m.optimal_used == 1000 && m.peak == 1000,
              "account adds to a band and raises peak");
        scarab_band_model_account(&m, XTL_BAND_STANDARD, 500, 1);
        check(m.peak == 1500, "peak tracks the band total");
        scarab_band_model_account(&m, XTL_BAND_OPTIMAL, 999999, 0);
        check(m.optimal_used == 0, "release clamps at zero, never underflows");
        check(scarab_band_model_account(&m, 7, 1, 1) == -1 &&
              scarab_band_model_account(NULL, 0, 1, 1) == -1,
              "unknown band / null model refused");
    }

    // --- M1: the placement policy table. One function, every XMem flag
    // combination: band bits x {cpu, graphics} x {coherent}. Asserted as
    // invariants rather than a wall of literals.
    {
        static const uint64_t kBandFlags[] = { 0, 0x80, 0x180, 0x280, 0x380 };
        static const uint64_t kKindFlags[] = { 0x1, 0x3 };  // XMEM_CPU, XMEM_GRAPHICS
        int combos = 0, bad = 0;
        for (int bi = 0; bi < 5; bi++) {
            for (int ki = 0; ki < 2; ki++) {
                for (int coh = 0; coh < 2; coh++) {
                    XtlAllocIntent in;
                    memset(&in, 0, sizeof(in));
                    in.xmem_flags = kBandFlags[bi] | kKindFlags[ki];
                    in.size = 0x10000;
                    in.graphics = (kKindFlags[ki] == 0x3) ? 1u : 0u;
                    in.coherent = (uint32_t)coh;
                    XtlPlacement p;
                    combos++;
                    if (scarab_placement_for_intent(&in, &p) != 0) { bad++; continue; }
                    const bool band_present = (in.xmem_flags & 0x80) != 0;
                    const bool preferred = (in.xmem_flags & 0x100) != 0;
                    const bool optimal_band = (in.xmem_flags & 0x200) != 0;
                    const bool required = band_present && !preferred;
                    const bool graphics = in.graphics != 0;

                    if (graphics && coh) {
                        // onion / incoherent: CUSTOM + WRITE_COMBINE, recorded
                        if (p.heap_type != XTL_HEAP_TYPE_CUSTOM ||
                            p.cpu_page_property != XTL_CPU_PAGE_WRITE_COMBINE ||
                            p.grade != XTL_GRADE_RECORDED) bad++;
                    } else if (band_present && optimal_band && required) {
                        if (p.heap_type != XTL_HEAP_TYPE_DEFAULT || p.memory_pool != XTL_MEMORY_POOL_L1 ||
                            p.pinned != 1 || p.demotable != 0 || p.band != XTL_BAND_OPTIMAL ||
                            p.grade != XTL_GRADE_REAL) bad++;
                    } else if (band_present && optimal_band && preferred) {
                        if (p.heap_type != XTL_HEAP_TYPE_DEFAULT || p.pinned != 0 ||
                            p.demotable != 1 || p.band != XTL_BAND_OPTIMAL) bad++;
                    } else if (band_present) {
                        if (p.heap_type != XTL_HEAP_TYPE_CUSTOM || p.memory_pool != XTL_MEMORY_POOL_L0 ||
                            p.band != XTL_BAND_STANDARD || p.demotable != 1) bad++;
                    } else if (graphics) {
                        if (p.heap_type != XTL_HEAP_TYPE_DEFAULT || p.band != XTL_BAND_OPTIMAL) bad++;
                    } else {
                        if (p.heap_type != XTL_HEAP_COMMITTED || p.band != XTL_BAND_STANDARD) bad++;
                    }
                }
            }
        }
        printf("    policy table: %d combinations exercised\n", combos);
        check(combos == 20 && bad == 0, "placement policy: all XMem flag combinations consistent");

        // Canonical rows, pinned literally.
        XtlAllocIntent req; memset(&req, 0, sizeof(req));
        req.xmem_flags = 0x280; req.graphics = 1; req.size = 4 * kGiB;
        XtlPlacement pr;
        check(scarab_placement_for_intent(&req, &pr) == 0 &&
              pr.heap_type == XTL_HEAP_TYPE_DEFAULT && pr.memory_pool == XTL_MEMORY_POOL_L1 &&
              pr.pinned == 1 && pr.demotable == 0 && pr.band == XTL_BAND_OPTIMAL &&
              pr.grade == XTL_GRADE_REAL,
              "GPU-optimal REQUIRED -> DEFAULT heap (VRAM), pinned");

        XtlAllocIntent pref; memset(&pref, 0, sizeof(pref));
        pref.xmem_flags = 0x380; pref.graphics = 1;
        check(scarab_placement_for_intent(&pref, &pr) == 0 &&
              pr.heap_type == XTL_HEAP_TYPE_DEFAULT && pr.pinned == 0 && pr.demotable == 1,
              "GPU-optimal PREFERRED -> VRAM while it fits, demotable");

        XtlAllocIntent std; memset(&std, 0, sizeof(std));
        std.xmem_flags = 0x80; std.graphics = 1;
        check(scarab_placement_for_intent(&std, &pr) == 0 &&
              pr.heap_type == XTL_HEAP_TYPE_CUSTOM && pr.memory_pool == XTL_MEMORY_POOL_L0 &&
              pr.cpu_page_property == XTL_CPU_PAGE_WRITE_BACK && pr.band == XTL_BAND_STANDARD,
              "STANDARD -> CUSTOM heap + MEMORY_POOL_L0 (system RAM)");

        XtlAllocIntent onion; memset(&onion, 0, sizeof(onion));
        onion.xmem_flags = 0x3; onion.graphics = 1; onion.coherent = 1;
        check(scarab_placement_for_intent(&onion, &pr) == 0 &&
              pr.heap_type == XTL_HEAP_TYPE_CUSTOM &&
              pr.cpu_page_property == XTL_CPU_PAGE_WRITE_COMBINE &&
              pr.grade == XTL_GRADE_RECORDED,
              "graphics + coherent (onion) -> CUSTOM + WRITE_COMBINE (recorded)");

        XtlAllocIntent tool; memset(&tool, 0, sizeof(tool));
        tool.xmem_flags = 0x10;
        check(scarab_placement_for_intent(&tool, &pr) == 0 &&
              pr.heap_type == XTL_HEAP_COMMITTED && pr.grade == XTL_GRADE_REFUSED,
              "XMEM_TOOL -> no PC partition: refused");
    }

    // --- M2: residency manager with a mocked device (grade=real) ---
    {
        MockDevice dev; memset(&dev, 0, sizeof(dev));
        XtlResidencyDevice vd;
        vd.ctx = &dev;
        vd.make_resident = mock_make_resident;
        vd.evict = mock_evict;
        vd.set_priority = mock_set_priority;

        XtlResidencyManager rm;
        scarab_residency_init(&rm, &vd);
        scarab_residency_set_budget(&rm, 8 * kGiB, kNonLocal);  // optimal_limit = 6.8 GiB

        XtlAllocIntent pinned; memset(&pinned, 0, sizeof(pinned));
        pinned.xmem_flags = 0x280; pinned.graphics = 1; pinned.size = 4 * kGiB;
        XtlAllocIntent preferred; memset(&preferred, 0, sizeof(preferred));
        preferred.xmem_flags = 0x380; preferred.graphics = 1; preferred.size = 8 * kGiB;
        XtlAllocIntent standard; memset(&standard, 0, sizeof(standard));
        standard.xmem_flags = 0x80; standard.graphics = 1; standard.size = 2 * kGiB;

        uint64_t id_pinned = scarab_residency_add(&rm, (void*)0x1000, &pinned);
        uint64_t id_pref = scarab_residency_add(&rm, (void*)0x2000, &preferred);
        uint64_t id_std = scarab_residency_add(&rm, (void*)0x3000, &standard);
        check(id_pinned && id_pref && id_std && id_pinned != id_pref && id_pref != id_std,
              "residency ids are distinct and non-zero");
        check(rm.model.optimal_used == 12 * kGiB && rm.model.standard_used == 2 * kGiB,
              "band usage charged on add");
        check(rm.entries[0].priority == XTL_RESIDENCY_PRIORITY_MAXIMUM &&
              rm.entries[1].priority == XTL_RESIDENCY_PRIORITY_HIGH &&
              rm.entries[2].priority == XTL_RESIDENCY_PRIORITY_NORMAL,
              "priority: required/optimal -> MAXIMUM, preferred -> HIGH, standard -> NORMAL");

        int decisions = scarab_residency_enforce_budget(&rm);
        check(decisions >= 2, "budget loop made at least a MakeResident and an Evict");
        check(dev.make_resident_calls == 1 && dev.set_priority_calls == 1,
              "required set MakeResident'd through the device (grade=real)");
        check(dev.evict_calls == 1, "one demotable entry evicted through the device");
        check(rm.model.optimal_used == 4 * kGiB && rm.model.standard_used == 10 * kGiB,
              "eviction demoted the preferred 8 GiB from VRAM to system RAM");
        check(rm.model.optimal_used <= rm.model.optimal_limit,
              "optimal band is within its limit after eviction");
        check(rm.evictions == 1, "one eviction recorded");

        // A standard-band overflow has nowhere to go: refused, not faked.
        scarab_residency_set_budget(&rm, 8 * kGiB, 4 * kGiB);  // standard_limit = 3.4 GiB
        uint64_t refusals_before = rm.refusals;
        scarab_residency_enforce_budget(&rm);
        check(rm.refusals > refusals_before, "standard-band overflow refused under budget pressure");

        // Trim (M6): evict lowest-priority demotable entries first.
        XtlResidencyManager rt;
        scarab_residency_init(&rt, nullptr);  // recorded-only (no device)
        scarab_residency_set_budget(&rt, 64 * kGiB, 64 * kGiB);
        XtlAllocIntent s1; memset(&s1, 0, sizeof(s1));
        s1.xmem_flags = 0x80; s1.graphics = 1; s1.size = 1 * kGiB;  // NORMAL
        XtlAllocIntent cpu1; memset(&cpu1, 0, sizeof(cpu1));
        cpu1.xmem_flags = 0x1; cpu1.size = 1 * kGiB;                // LOW (committed)
        scarab_residency_add(&rt, (void*)0x4000, &s1);
        uint64_t id_s1 = rt.entries[0].id;
        scarab_residency_add(&rt, (void*)0x5000, &cpu1);
        uint64_t id_cpu = rt.entries[1].id;
        int trimmed = scarab_residency_trim(&rt, 1 * kGiB);
        check(trimmed >= 1 && rt.evictions == 1 && rt.recorded > 0,
              "trim evicts (recorded, no device) at least one demotable entry");
        check(rt.count == 2 && rt.entries[1].id == id_cpu && rt.entries[1].demotable == 0 &&
              rt.entries[0].id == id_s1 && rt.entries[0].demotable == 1,
              "trim evicted the lowest-priority (LOW) entry first");
    }

    // --- M7: hot-promotion (T04 step 7; memory-strategy risk 3) ---
    {
        MockDevice dev; memset(&dev, 0, sizeof(dev));
        XtlResidencyDevice vd;
        vd.ctx = &dev;
        vd.make_resident = mock_make_resident;
        vd.evict = mock_evict;
        vd.set_priority = mock_set_priority;

        XtlResidencyManager rh;
        scarab_residency_init(&rh, &vd);
        scarab_residency_set_budget(&rh, 8 * kGiB, kNonLocal);  // optimal_limit 6.8 GiB

        XtlAllocIntent pref_std; memset(&pref_std, 0, sizeof(pref_std));
        pref_std.xmem_flags = 0x180; pref_std.graphics = 1; pref_std.size = 1 * kGiB;
        XtlAllocIntent req_std; memset(&req_std, 0, sizeof(req_std));
        req_std.xmem_flags = 0x80; req_std.graphics = 1; req_std.size = 1 * kGiB;
        XtlAllocIntent big_pref; memset(&big_pref, 0, sizeof(big_pref));
        big_pref.xmem_flags = 0x180; big_pref.graphics = 1; big_pref.size = 7 * kGiB;

        uint64_t id_hot = scarab_residency_add(&rh, (void*)0x6000, &pref_std);
        uint64_t id_req = scarab_residency_add(&rh, (void*)0x7000, &req_std);
        uint64_t id_big = scarab_residency_add(&rh, (void*)0x8000, &big_pref);
        check(rh.model.standard_used == 9 * kGiB && rh.model.optimal_used == 0,
              "all three start in the system-RAM band");

        check(rh.hot_promotion == 0 && scarab_residency_touch(&rh, id_hot) == -1,
              "M7 is off by default and refuses to count references");
        scarab_residency_set_hot_promotion(&rh, 1, 3);
        check(rh.hot_threshold == 3, "threshold installed");

        for (int i = 0; i < 3; i++) scarab_residency_touch(&rh, id_hot);
        check(scarab_residency_end_frame(&rh) == 1 && rh.promotions == 1,
              "exactly one promotion: touched at threshold, and only that entry");
        check(rh.entries[0].band == XTL_BAND_OPTIMAL && rh.entries[0].promoted == 1 &&
              rh.entries[0].priority == XTL_RESIDENCY_PRIORITY_HIGH,
              "promoted into the optimal band at HIGH priority");
        check(rh.model.optimal_used == 1 * kGiB && rh.model.standard_used == 8 * kGiB,
              "the charge moved out of the standard band, not copied");
        check(dev.make_resident_calls == 1 && dev.set_priority_calls == 1,
              "promotion went through the device (grade=real)");

        // The band model is the cap: a hot allocation that does not fit is refused.
        uint64_t refusals_before = rh.refusals;
        for (int i = 0; i < 3; i++) scarab_residency_touch(&rh, id_big);
        scarab_residency_end_frame(&rh);
        check(rh.refusals > refusals_before && rh.entries[2].band == XTL_BAND_STANDARD &&
              rh.promotions == 1,
              "hot but no room left in the optimal band: refused, not forced over budget");

        // An explicit REQUIRED is not ours to override, however hot it is.
        for (int i = 0; i < 5; i++) scarab_residency_touch(&rh, id_req);
        scarab_residency_end_frame(&rh);
        check(rh.entries[1].band == XTL_BAND_STANDARD && rh.promotions == 1,
              "a REQUIRED standard-band entry is never promoted");

        // Idle: the promotion goes back, with the placement's priority restored.
        scarab_residency_end_frame(&rh);
        check(rh.entries[0].band == XTL_BAND_STANDARD && rh.entries[0].promoted == 0 &&
              rh.entries[0].priority == XTL_RESIDENCY_PRIORITY_NORMAL &&
              rh.model.optimal_used == 0,
              "an idle promotion is demoted back and its home priority restored");

        scarab_residency_set_hot_promotion(&rh, 0, 0);
        check(rh.hot_promotion == 0 &&
              rh.hot_threshold == XTL_HOT_TOUCH_THRESHOLD_DEFAULT &&
              scarab_residency_touch(&rh, id_hot) == -1,
              "disabling restores the default threshold and stops counting");
    }

    // --- a headless manager books decisions as recorded ---
    {
        XtlResidencyManager rm;
        scarab_residency_init(&rm, nullptr);
        scarab_residency_set_budget(&rm, 1 * kGiB, 8 * kGiB);  // optimal_limit ~ 0.85 GiB
        XtlAllocIntent pinned; memset(&pinned, 0, sizeof(pinned));
        pinned.xmem_flags = 0x280; pinned.graphics = 1; pinned.size = 512 * 1024 * 1024;
        scarab_residency_add(&rm, nullptr, &pinned);
        scarab_residency_enforce_budget(&rm);
        check(rm.recorded >= 1 && rm.decisions >= 1,
              "no device: residency decisions booked as recorded, not real");
    }

    // --- M6: transfer / prefetch grades ---
    {
        XtlTransferResult tr;
        check(scarab_uma_transfer_memory(0, 2 * kGiB, &tr) == 0 &&
              tr.is_transition == 0 && tr.grade == XTL_GRADE_RECORDED &&
              tr.bytes == 2 * kGiB,
              "XMemTransferMemory -> documented no-op (recorded), success");
        check(scarab_uma_prefetch_memory(nullptr, 0) == XTL_GRADE_REFUSED,
              "PrefetchMemoryX -> refused (no user-mode CPDMA on PC)");
        check(XMemTransferMemory(XMemTransferToolsToTitle, 0x1000) != 0,
              "the shim's XMemTransferMemory still returns success");
    }

    // --- M4/M5: synthetic physical band boundary, stable and derived ---
    {
        XMEM_PHYSICAL_MEMORY_LAYOUT lay1, lay2;
        memset(&lay1, 0, sizeof(lay1));
        memset(&lay2, 0, sizeof(lay2));
        check(XMemGetPhysicalMemoryLayout(&lay1) != 0 && lay1.LowestPageNumber == 1,
              "physical layout reports page 0 as 'none', pages start at 1");
        check(lay1.LowestPageNumberGpuOptimalBandwidth > 1,
              "physical layout reports a synthetic GPU-optimal band boundary");
        XMemGetPhysicalMemoryLayout(&lay2);
        check(lay1.LowestPageNumberGpuOptimalBandwidth == lay2.LowestPageNumberGpuOptimalBandwidth,
              "the synthetic boundary is stable for the process lifetime");
    }

    // --- the IDXGIAdapter3 probe is exercised but never assumed to succeed ---
    {
        uint64_t lb = 0, nb = 0, lu = 0, nu = 0;
        int rc = scarab_uma_query_dxgi(&lb, &nb, &lu, &nu);
        printf("    dxgi probe: rc=%d local_budget=%llu nonlocal_budget=%llu\n",
               rc, (unsigned long long)lb, (unsigned long long)nb);
        fflush(stdout);
        check(rc == 0 || rc == -1, "dxgi budget probe returns without crashing");
    }


    // --- flag translation: honest report ---
    XtlFlagTranslation t;
    check(scarab_translate_resource_flags(0x401u, &t) == 0, "resource translation succeeds");
    check(t.pc_flags == 0, "resource translation reports nothing provable");
    check(t.unhandled != 0, "resource translation reports unmapped flags");
    check(scarab_translate_heap_flags(0x1u, &t) == 0, "heap translation succeeds");

    // --- swizzle policy: the three provably correct branches ---
    uint32_t mode;
    check(scarab_optimal_swizzle_mode(1, 0, 16, 16, 0, &mode) == 0 && mode == 0,
          "layout 1 -> linear");
    check(scarab_optimal_swizzle_mode(4, 0x40u, 16, 16, 0, &mode) == 0 && mode == 0x18u,
          "depth bit 0x40 -> 0x18");
    check(scarab_optimal_swizzle_mode(4, 0u, 1024, 1024, 0, &mode) == 0 && mode == 5u,
          "plain surface -> 4KB_S");

    // --- depth/stencil validation: the 7 allowed modes ---
    static const uint32_t good[] = {4, 8, 0x0c, 0x10, 0x14, 0x18, 0x1c};
    for (uint32_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        check(scarab_validate_depth_stencil_swizzle_mode(good[i]) == 0, "mode valid");
    }
    static const uint32_t bad[] = {0, 1, 0x02, 0x06, 0x16, 0x20};
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        check(scarab_validate_depth_stencil_swizzle_mode(bad[i]) != 0, "mode rejected");
    }

    // --- xmem shim: alloc/free round-trip ---
    void* p = XMemAlloc(4096, 0x00400000u); // alignment bit 4 => 16 bytes
    check(p != NULL, "XMemAlloc returns memory");
    if (p) {
        memset((uint8_t*)p, 0xab, 4096);
        void* q = XMemAlloc(1024, 0x00000000u);
        check(q != NULL && q != p, "XMemAlloc distinguishes allocations");
        XMemFree(p, 0x00400000u);
        XMemFree(q, 0x00000000u);
    }

    // working set statistics: the real struct, with the usage we can account for
    // and the limits synthesised from the installed budget policy (T04). The
    // limits are policy (VRAM budget minus headroom), not a console constant.
    XMEM_WORKING_SET_STATISTICS stats;
    memset(&stats, 0, sizeof(stats));
    check(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_ALL, &stats) != 0,
          "XMemGetWorkingSetStatistics succeeds");
    check(stats.GameUsedPeak > 0, "peak title usage accounted");
    const uint64_t opt_lim = kLocal - kLocal * 15 / 100;
    const uint64_t std_lim = kNonLocal - kNonLocal * 15 / 100;
    check(stats.GameLimit == opt_lim + std_lim,
          "GameLimit = VRAM + system-RAM budgets minus headroom");
    check(stats.GpuOptimalBandwidthLimit == opt_lim,
          "GpuOptimalBandwidthLimit = LOCAL (VRAM) budget minus headroom");
    check(stats.GameUsedPeak >= stats.GameUsed, "GameUsedPeak >= GameUsed");

    // M5: internally-consistent accounting across the two bands, under a
    // band-flagged allocation.
    {
        const size_t SZ = 1ull << 20;  // 1 MiB
        void* g = XMemVirtualAlloc(NULL, SZ, MEM_RESERVE | MEM_COMMIT,
                                   XMEM_GPU_OPTIMAL_BANDWIDTH_REQUIRED | XMEM_GRAPHICS,
                                   PAGE_READWRITE);
        check(g != NULL, "band-flagged committed allocation succeeds");
        XMEM_WORKING_SET_STATISTICS s2;
        memset(&s2, 0, sizeof(s2));
        check(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_ALL, &s2) != 0,
              "working-set statistics under a band allocation");
        check(s2.GpuOptimalBandwidthUsed >= SZ, "optimal band charged via the band flag");
        check(s2.GameUsed >= s2.GpuOptimalBandwidthUsed, "GameUsed covers the optimal band");
        check(s2.GpuPageTableSize > 0, "GPU page-table size synthesised from optimal usage");
        check(s2.GameLimit == opt_lim + std_lim, "limits consistent under live usage");
        if (g)
            XMemFree(g, make_xalloc_attributes(0, 0, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, 0, 0, 0));
    }

    // Every memory type, on both heaps. Before this loop only one graphics type
    // was ever allocated, and only on the small heap, so an index that ran past
    // the end of the heap table stayed invisible: the large-heap stride used to
    // be 16 against a 26-entry array, which put types 10..15 out of bounds.
    {
        bool all_ok = true;
        for (uint32_t t = 0; t < 13; t++) {
            const uint64_t sizes[2] = { 4096ull, 128ull * 1024ull };
            for (uint64_t sz : sizes) {
                uint64_t attrs = make_xalloc_attributes(0, 0, t, 0, 0, 0);
                void* p = XMemAlloc((SIZE_T)sz, attrs);
                if (!p) {
                    all_ok = false;
                    printf("     type %u size %llu: null\n", t, (unsigned long long)sz);
                    continue;
                }
                memset(p, 0xA5, 4096);   // touch it: a bad heap index corrupts here
                XMemFree(p, attrs);
            }
        }
        check(all_ok, "all 13 memory types allocate on both heaps");
    }

    // Sizes the heap must refuse rather than accept. A zero size, and a size
    // that wraps to zero when rounded up, both used to hand back a valid pointer
    // to a zero-byte block.
    {
        uint64_t attrs = make_xalloc_attributes(0, 0, XALLOC_MEMTYPE_GRAPHICS_CACHEABLE, 0, 0, 0);
        check(XMemAlloc(0, attrs) == nullptr, "a zero-byte allocation is refused");
        check(XMemAlloc((SIZE_T)-1, attrs) == nullptr,
              "an allocation that would wrap when rounded up is refused");
    }

    // physical pages: 64 KiB units over one lazy section, aliasable
    ULONG_PTR n = 2;
    ULONG_PTR pages[2] = {0, 0};
    check(XMemAllocatePhysicalPages(0, &n, pages) != 0, "XMemAllocatePhysicalPages succeeds");
    check(n == 2u && pages[0] != 0 && pages[1] == pages[0] + 1,
          "two contiguous 64 KiB pages");
    if (n == 2) {
        constexpr size_t SZ = 2 * 0x10000;
        void* a = XMemVirtualAlloc(NULL, SZ, MEM_RESERVE, 0, PAGE_NOACCESS);
        void* b = XMemVirtualAlloc(NULL, SZ, MEM_RESERVE, 0, PAGE_NOACCESS);
        check(a && b && a != b, "two 64 KiB reservations");
        if (a && b) {
            check(XMemMapPhysicalPages(a, 2, pages) == a, "map 2 pages at the first VA");
            check(XMemMapPhysicalPages(b, 2, pages) == b, "map the same pages at the second VA");
            memset(a, 0x5a, SZ);
            check(((uint8_t*)b)[0] == 0x5a && ((uint8_t*)b)[SZ - 1] == 0x5a,
                  "the two mappings alias the same pages");
            ((uint8_t*)a)[0x10000] = 0x11;
            check(((uint8_t*)a)[0] == 0x5a, "64 KiB is the page unit");
        }
        ULONG_PTR n2 = 2;
        ULONG_PTR pages2[2] = {0, 0};
        check(XMemAllocatePhysicalPages(0, &n2, pages2) != 0, "allocate 2 more pages");
        if (n2 == 2) {
            void* addrs[2] = {XMemVirtualAlloc(NULL, 0x10000, MEM_RESERVE, 0, PAGE_NOACCESS),
                              XMemVirtualAlloc(NULL, 0x10000, MEM_RESERVE, 0, PAGE_NOACCESS)};
            check(addrs[0] && addrs[1] &&
                  XMemMapPhysicalPagesScatter(addrs, 2, pages2) != 0,
                  "scatter maps one page at each address");
            check(XMemFreePhysicalPages(2, pages2) != 0, "free the scattered pages");
        }
        check(XMemFreePhysicalPages(2, pages) != 0, "free the aliased pages");
        ULONG_PTR n3 = 2;
        ULONG_PTR pages3[2] = {0, 0};
        check(XMemAllocatePhysicalPages(0, &n3, pages3) != 0 &&
              pages3[0] == pages[0] && pages3[1] == pages[1],
              "freed pages are reused");
        if (n3 == 2) XMemFreePhysicalPages(2, pages3);
    }

    // Regression: the LAST page number in the range must be mappable and must
    // alias. The section offset is (page - FIRST_PAGE_NUM) * 64 KiB; using the
    // raw page number put the final page one page past the end of the section,
    // so it silently fell back to a private commit and aliasing broke for
    // exactly one page -- the failure mode a 2-page test cannot see.
    {
        constexpr ULONG_PTR TOTAL = (16ull << 30) / 0x10000ull;  // one entry per 64 KiB page
        static ULONG_PTR all_pages[TOTAL];
        ULONG_PTR want = TOTAL;
        check(XMemAllocatePhysicalPages(0, &want, all_pages) != 0 && want == TOTAL,
              "allocate the whole 16 GiB page range");
        ULONG_PTR last = all_pages[TOTAL - 1];
        void* la = XMemVirtualAlloc(NULL, 0x10000, MEM_RESERVE, 0, PAGE_NOACCESS);
        void* lb = XMemVirtualAlloc(NULL, 0x10000, MEM_RESERVE, 0, PAGE_NOACCESS);
        if (la && lb) {
            check(XMemMapPhysicalPages(la, 1, &last) == la, "map the last page at A");
            check(XMemMapPhysicalPages(lb, 1, &last) == lb, "map the last page at B");
            *(volatile uint8_t*)la = 0x77;
            check(*(volatile uint8_t*)lb == 0x77, "the last page aliases");
        }
        check(XMemFreePhysicalPages(TOTAL, all_pages) != 0, "free the whole range");
    }

    // query on a live allocation (XMEM_BASIC_INFORMATION, not MEMORY_BASIC_
    // INFORMATION: the console struct appends XMemFlags/TagCode/TagFourCC)
    void* vq = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    XMEM_BASIC_INFORMATION mbi;
    memset(&mbi, 0, sizeof(mbi));
    check(vq && XMemVirtualQuery(GetCurrentProcess(), vq, &mbi) != 0 &&
          mbi.Protect == PAGE_READWRITE, "XMemVirtualQuery on live memory");
    if (vq) VirtualFree(vq, 0, MEM_RELEASE);

    // XGSuggestSwizzleMode: linear kind -> 0x100; render-target bit -> 0x118;
    // surface kinds -> 0x100+5; unknown kind -> failure. The descriptor is
    // uint32-indexed (see the implementation).
    uint8_t desc_bytes[0x40] = {0};
    *(uint32_t*)(desc_bytes + 0x00) = 1;
    uint32_t raw = 0;
    check(XGSuggestSwizzleMode((const uint32_t*)desc_bytes, 0, &raw) == 0 && raw == 0x100u,
          "XGSuggestSwizzleMode linear -> 0x100");

    uint8_t desc_rt[0x40] = {0};
    *(uint32_t*)(desc_rt + 0x00) = 3;
    *(uint32_t*)(desc_rt + 0x30) = 2; // render-target-ish bit
    check(XGSuggestSwizzleMode((const uint32_t*)desc_rt, 0, &raw) == 0 && raw == 0x118u,
          "XGSuggestSwizzleMode RT bit -> 0x118");

    uint8_t desc_surf[0x40] = {0};
    *(uint32_t*)(desc_surf + 0x00) = 3;
    check(XGSuggestSwizzleMode((const uint32_t*)desc_surf, 0, &raw) == 0 && raw == 0x100u + 5u,
          "XGSuggestSwizzleMode surface -> 4KB_S");

    uint8_t desc_bad[0x40] = {0};
    *(uint32_t*)(desc_bad + 0x00) = 0; // unknown kind
    check(XGSuggestSwizzleMode((const uint32_t*)desc_bad, 0, &raw) != 0,
          "XGSuggestSwizzleMode unknown kind -> failure");

    // XGComputeOptimalDepthStencilSwizzleMode -> 0x18
    check(XGComputeOptimalDepthStencilSwizzleMode(&raw) == 0 && raw == 0x18u,
          "XGComputeOptimalDepthStencilSwizzleMode -> 0x18");

    // XGComputeTileShape: linear, fast surface path, refusals
    int t5[3] = {0, 0, 0}, t6[3] = {0, 0, 0};
    check(XGComputeTileShape(1, 0, 1, 1, t5, t6) == 0 &&
          t6[0] == 0x10000 && t6[1] == 1 && t6[2] == 1,
          "XGComputeTileShape linear -> 64 KiB tile");

    check(XGComputeTileShape(3, 0, 4, 2, t5, t6) == 0 &&
          t6[0] == 64 && t6[1] == 128 && t6[2] == 1,
          "XGComputeTileShape surface 4x2 -> 64/128");

    check(XGComputeTileShape(3, 0, 1, 4, t5, t6) == 0 &&
          t6[0] == 128 && t6[1] == 128 && t6[2] == 1,
          "XGComputeTileShape surface 1x4 -> 128/128");

    check(XGComputeTileShape(1, 0, 2, 1, t5, t6) != 0,
          "XGComputeTileShape linear refused tile size");

    check(XGComputeTileShape(3, 0, 99, 1, t5, t6) != 0,
          "XGComputeTileShape surface refused tile size");

    check(XGComputeTileShape(2, 0, 1, 1, t5, t6) != 0,
          "XGComputeTileShape refused kind");

    check(XGComputeTileShape(3, 1, 1, 1, t5, t6) != 0,
          "XGComputeTileShape descriptor path refused honestly");

    // tools memory: honest negative
    check(XMemIsToolsMemAvailable() == 0, "XMemIsToolsMemAvailable is honestly negative");

    // =======================================================================
    // uma-plan: the four items that were missing (the plan doc ranks them
    // item 1 producer, item 2 rings, item 3 dirty ranges, item 4 the counter,
    // plus the ReBAR/tiled half of M4 as item 5). Each block asserts the
    // behaviour the plan's "done when" names, through the machinery itself
    // rather than by calling the policy functions directly.
    // =======================================================================

    // --- item 1: the M7 producer drives the promotion -----------------------
    {
        MockDevice dev; memset(&dev, 0, sizeof(dev));
        XtlResidencyDevice vd;
        vd.ctx = &dev;
        vd.make_resident = mock_make_resident;
        vd.evict = mock_evict;
        vd.set_priority = mock_set_priority;

        XtlResidencyManager rp;
        scarab_residency_init(&rp, &vd);
        scarab_residency_set_budget(&rp, 8 * kGiB, kNonLocal);  // optimal_limit 6.8 GiB

        // 256 MiB, Standard-band *preferred* (0x180): demotable, and not a
        // REQUIRED the title owns -- so it is a promotion candidate.
        XtlAllocIntent hot; memset(&hot, 0, sizeof(hot));
        hot.xmem_flags = 0x180; hot.graphics = 1; hot.size = 256 * 1024 * 1024;
        uint64_t id_hot = scarab_residency_add(&rp, (void*)0xA000, &hot);
        check(id_hot != 0 && rp.entries[0].band == XTL_BAND_STANDARD,
              "producer: the candidate starts in the system-RAM band");

        XtlFrameAccess fa;
        scarab_frame_access_init(&fa, &rp);
        check(fa.rm == &rp && fa.signal == XTL_SIGNAL_DESCRIPTOR,
              "producer: bound to the manager, sourcing descriptor/barrier tracking");
        scarab_residency_set_hot_promotion(&rp, 1, 3);

        // A synthetic frame: the command-list layer reports three bindings of
        // the same resource, 16 MiB each. Nothing calls touch() directly.
        for (int i = 0; i < 3; i++) scarab_frame_reference(&fa, id_hot, 0, 16ull << 20, 0);
        check(fa.count == 1 && fa.entries[0].touches == 3 &&
              fa.entries[0].bytes_touched == (48ull << 20),
              "producer: three references collapse into one entry, extents with them");
        check(fa.routed == 3 && fa.unrouted == 0,
              "producer: every reference resolved to a residency id");
        check(fa.bytes_crossed == (48ull << 20) && scarab_frame_over_budget(&fa) == 0,
              "producer: only the system-RAM allocation's bytes crossed, inside the budget");

        int decisions = scarab_frame_end(&fa);
        check(decisions == 1 && rp.promotions == 1,
              "producer: exactly one promotion, driven through the producer");
        check(rp.entries[0].band == XTL_BAND_OPTIMAL && rp.entries[0].promoted == 1 &&
              rp.entries[0].priority == XTL_RESIDENCY_PRIORITY_HIGH,
              "producer: into the optimal band, at HIGH priority");
        check(dev.make_resident_calls == 1 && dev.set_priority_calls == 1,
              "producer: the promotion went through the device (grade=real)");
        check(fa.count == 0 && fa.bytes_crossed == 0 && fa.routed == 0,
              "producer: the frame's counters are cleared for the next frame");

        // An id the manager does not know is refused by name, not counted.
        uint64_t unrouted_before = fa.unrouted;
        check(scarab_frame_reference(&fa, 999999, 0, 4096, 0) == -1 &&
              fa.unrouted == unrouted_before + 1 && fa.count == 0,
              "producer: an unknown id is refused (unrouted), never silently counted");
    }

    // --- item 6: the promotion decision is rate-aware, not count-aware ------
    {
        MockDevice dev; memset(&dev, 0, sizeof(dev));
        XtlResidencyDevice vd;
        vd.ctx = &dev; vd.make_resident = mock_make_resident;
        vd.evict = mock_evict; vd.set_priority = mock_set_priority;

        XtlResidencyManager rr;
        scarab_residency_init(&rr, &vd);
        scarab_residency_set_budget(&rr, 8 * kGiB, kNonLocal);
        scarab_residency_set_hot_promotion(&rr, 1, 3);

        // A 4 GiB atlas referenced 3 GiB in one frame: past the rate cap, so a
        // residency move cannot pay for itself.
        XtlAllocIntent atlas; memset(&atlas, 0, sizeof(atlas));
        atlas.xmem_flags = 0x180; atlas.graphics = 1; atlas.size = 4 * kGiB;
        uint64_t id_atlas = scarab_residency_add(&rr, (void*)0xB000, &atlas);
        // A 4 GiB atlas referenced 3 MiB: touched often, but a sliver of it.
        XtlAllocIntent sliver; memset(&sliver, 0, sizeof(sliver));
        sliver.xmem_flags = 0x180; sliver.graphics = 1; sliver.size = 4 * kGiB;
        uint64_t id_sliver = scarab_residency_add(&rr, (void*)0xC000, &sliver);

        XtlFrameAccess fr;
        scarab_frame_access_init(&fr, &rr);
        for (int i = 0; i < 3; i++) scarab_frame_reference(&fr, id_atlas, 0, 1ull << 30, 0);
        for (int i = 0; i < 3; i++) scarab_frame_reference(&fr, id_sliver, 0, 1ull << 20, 0);
        scarab_frame_end(&fr);

        check(rr.rate_refusals == 1 && rr.entries[0].band == XTL_BAND_STANDARD &&
              rr.promotions == 0,
              "item 6: referenced faster than a residency move can pay -> refused");
        check(rr.coverage_refusals == 1 && rr.entries[1].band == XTL_BAND_STANDARD,
              "item 6: touched often but covering <10% of the allocation -> refused");
        check(dev.make_resident_calls == 0,
              "item 6: neither refusal touched the device");

        // The same rate-aware path still promotes what it should: a small
        // allocation referenced broadly.
        XtlAllocIntent small; memset(&small, 0, sizeof(small));
        small.xmem_flags = 0x180; small.graphics = 1; small.size = 1 * 1024 * 1024;
        uint64_t id_small = scarab_residency_add(&rr, (void*)0xD000, &small);
        for (int i = 0; i < 3; i++)
            scarab_frame_reference(&fr, id_small, 0, 256 * 1024, 0);  // 75% of it
        scarab_frame_end(&fr);
        check(rr.promotions == 1 && rr.entries[2].band == XTL_BAND_OPTIMAL,
              "item 6: a small allocation referenced broadly is still promoted");
    }

    // --- item 3: flush only the dirty range, skip a clean transition --------
    {
        XtlResidencyManager rd;
        scarab_residency_init(&rd, nullptr);
        scarab_residency_set_budget(&rd, 64 * kGiB, 64 * kGiB);

        XtlAllocIntent a1; memset(&a1, 0, sizeof(a1));
        a1.xmem_flags = 0x1; a1.size = 1 * kGiB;
        XtlAllocIntent a2; memset(&a2, 0, sizeof(a2));
        a2.xmem_flags = 0x1; a2.size = 1 * kGiB;
        uint64_t i1 = scarab_residency_add(&rd, (void*)0xE000, &a1);
        uint64_t i2 = scarab_residency_add(&rd, (void*)0xF000, &a2);

        XtlFrameAccess fd;
        scarab_frame_access_init(&fd, &rd);
        scarab_frame_reference(&fd, i1, 0x1000, 0x100, 0);    // a read
        scarab_frame_reference(&fd, i1, 0x1000, 0x4000, 1);   // a write
        scarab_frame_reference(&fd, i1, 0x6000, 0x1000, 1);   // a second, disjoint write
        XtlDirtyPlan dp;
        check(scarab_frame_flush_plan(&fd, i1, &dp) == 0 && dp.lo == 0x1000 &&
              dp.bytes == 0x6000 && dp.needs_transition == 1,
              "item 3: the flush plan is the union of the written extents, and nothing else");

        scarab_frame_reference(&fd, i2, 0, 0x1000, 0);        // read only
        check(scarab_frame_flush_plan(&fd, i2, &dp) == 0 && dp.needs_transition == 0 &&
              dp.bytes == 0,
              "item 3: a resource nothing wrote has no transition to pay for");
        check(scarab_frame_flush_plan(&fd, 4242, &dp) == -1 && dp.grade == XTL_GRADE_REFUSED,
              "item 3: an id with no recorded reference is refused by name");

        // Ranges that are not ranges. A stress probe found these booking
        // nonsense as success: offset 1 + UINT64_MAX bytes wrapped to the
        // "never written" sentinel and reported a written resource as clean.
        XtlFrameAccess fw;
        scarab_frame_access_init(&fw, &rd);
        check(scarab_frame_reference(&fw, i1, 1, UINT64_MAX, 1) == -1 &&
              fw.unrouted == 1 && fw.count == 0 &&
              scarab_frame_flush_plan(&fw, i1, &dp) == -1,
              "item 3: a write whose range wraps the address space is refused, not booked clean");
        check(scarab_frame_reference(&fw, i1, UINT64_MAX - 5, 10, 1) == -1 &&
              fw.unrouted == 2,
              "item 3: a write straddling the top of the address space is refused");
        // a1 is 1 GiB: a reference past its end is a wiring error, not a stat
        check(scarab_frame_reference(&fw, i1, 0, 2ull * kGiB, 0) == -1 &&
              fw.unrouted == 3 && fw.count == 0,
              "item 3: a reference escaping the registered allocation is refused");
        check(scarab_frame_reference(&fw, i1, 0x3FFFF000, 0x1000, 0) == 0,
              "item 3: a reference at the resource's last page is still accepted");
    }

    // --- bounded refusals: a hostile volume must not flood the log ----------
    {
        XtlResidencyManager rv;
        scarab_residency_init(&rv, nullptr);
        scarab_residency_set_budget(&rv, 64 * kGiB, 64 * kGiB);
        XtlFrameAccess fz;
        scarab_frame_access_init(&fz, &rv);
        for (int i = 0; i < 100; i++) scarab_frame_reference(&fz, 888888, 0, 4096, 0);
        check(fz.unrouted == 100 &&
              fz.refusals_suppressed == 100 - XTL_REFUSAL_LOG_LIMIT,
              "refusals are counted in full but logged at most XTL_REFUSAL_LOG_LIMIT times");
        scarab_frame_end(&fz);
        check(fz.refusals_suppressed == 0 && fz.frames == 1,
              "the suppressed-refusal count is summarised and cleared per frame");
    }

    // --- item 4: bytes crossed per frame, and the budget assertion ----------
    {
        XtlResidencyManager rx;
        scarab_residency_init(&rx, nullptr);
        scarab_residency_set_budget(&rx, 64 * kGiB, 64 * kGiB);

        XtlAllocIntent sband; memset(&sband, 0, sizeof(sband));
        sband.xmem_flags = 0x80; sband.graphics = 1; sband.size = 8 * kGiB;   // Standard REQUIRED
        XtlAllocIntent oband; memset(&oband, 0, sizeof(oband));
        oband.xmem_flags = 0x280; oband.graphics = 1; oband.size = 8 * kGiB;  // VRAM REQUIRED
        uint64_t sid = scarab_residency_add(&rx, (void*)0x11000, &sband);
        uint64_t oid = scarab_residency_add(&rx, (void*)0x12000, &oband);

        MockRingDevice md; memset(&md, 0, sizeof(md));
        XtlRingDevice rv;
        rv.ctx = &md; rv.create = mock_ring_create; rv.release = mock_ring_release;
        rv.fence_value = mock_ring_fence_value; rv.cpu_write = mock_ring_cpu_write;
        XtlUploadRing ring;
        scarab_ring_init(&ring, &rv, 4 * 64 * 1024, 4);

        XtlFrameAccess fc;
        scarab_frame_access_init(&fc, &rx);
        scarab_frame_access_attach_ring(&fc, &ring);
        XtlRingSlice slice;
        check(scarab_ring_alloc(&ring, 8192, 64, &slice) == 0 && slice.cpu != nullptr,
              "item 4: the ring hands out a slice of its one mapping");

        scarab_frame_reference(&fc, sid, 0, 1ull << 20, 0);   // system RAM: crosses
        scarab_frame_reference(&fc, oid, 0, 1ull << 20, 0);   // VRAM: does not
        check(scarab_frame_bytes_crossed(&fc) == (1ull << 20),
              "item 4: only the system-RAM reference crossed PCIe");
        check(scarab_frame_over_budget(&fc) == 0,
              "item 4: a frame inside the crossing budget is not refused");

        scarab_frame_end(&fc);
        const uint64_t expected = (1ull << 20) + 8192;
        check(fc.bytes_crossed_total == expected &&
              scarab_uma_bytes_crossed_per_frame() == expected,
              "item 4: the ring's uploads are folded into the frame's crossing count");

        XMEM_WORKING_SET_STATISTICS st;
        memset(&st, 0, sizeof(st));
        check(XMemGetWorkingSetStatistics(XMEM_WORKING_SET_ALL, &st) != 0 &&
              st.reserved1[0] == expected,
              "item 4: the crossing number is visible in the working-set statistics");

        // A frame that breaks the budget is refused loudly, not waved through.
        uint64_t over_before = scarab_uma_frames_crossed_over_budget();
        XtlFrameAccess fg;
        scarab_frame_access_init(&fg, &rx);
        scarab_frame_reference(&fg, sid, 0, 128ull << 20, 0);  // 128 MiB > 64 MiB
        check(scarab_frame_over_budget(&fg) == 1 && fg.over_budget_frames == 1,
              "item 4: a frame over the crossing budget is refused, and counted");
        check(scarab_uma_frames_crossed_over_budget() == over_before,
              "item 4: the refusal is counted when the frame ends, not mid-frame");
        scarab_frame_end(&fg);
        check(scarab_uma_frames_crossed_over_budget() == over_before + 1,
              "item 4: the over-budget frame is visible process-wide");
    }

    // --- item 2: the ring is allocated once, reused, and fence-ordered ------
    {
        MockRingDevice md; memset(&md, 0, sizeof(md));
        XtlRingDevice rv;
        rv.ctx = &md; rv.create = mock_ring_create; rv.release = mock_ring_release;
        rv.fence_value = mock_ring_fence_value; rv.cpu_write = mock_ring_cpu_write;

        XtlUploadRing ring;
        scarab_ring_init(&ring, &rv, 4 * 64 * 1024, 4);
        check(md.creates == 1 && ring.creates == 1 && ring.cpu != nullptr,
              "item 2: the ring is created once, through the device");

        XtlRingSlice s0, s1, s2, s3, s4;
        check(scarab_ring_alloc(&ring, 4096, 64, &s0) == 0 && s0.cpu != nullptr &&
              s0.slot == 0,
              "item 2: the first slice comes from slot 0 of the persistent mapping");
        check(scarab_ring_submit(&ring, s0.slot, 0) == 0 && md.cpu_writes == 1,
              "item 2: a slice is submitted for copy with a fence");
        check(scarab_ring_alloc(&ring, 4096, 64, &s1) == 0 && s1.slot == 1 &&
              s1.cpu != s0.cpu,
              "item 2: the next slice comes from the next slot");
        check(scarab_ring_alloc(&ring, 4096, 64, &s2) == 0 && s2.slot == 2 &&
              scarab_ring_alloc(&ring, 4096, 64, &s3) == 0 && s3.slot == 3,
              "item 2: every slot is usable");

        // Every slot is now awaiting its fence: nothing may be handed out twice.
        uint64_t fb = ring.copy_fallbacks;
        check(scarab_ring_alloc(&ring, 4096, 64, &s4) == -1 &&
              ring.copy_fallbacks == fb + 1 && s4.cpu == nullptr,
              "item 2: a slot still awaiting its fence is refused (LockCopyFallback)");
        check(scarab_ring_alloc(&ring, 128 * 1024, 64, &s4) == -1 &&
              ring.copy_fallbacks == fb + 2,
              "item 2: one allocation larger than a slot is refused by name");

        // The GPU finishes slot 0 and 1's work only.
        scarab_ring_submit(&ring, s1.slot, 0);
        scarab_ring_submit(&ring, s2.slot, 0);
        scarab_ring_submit(&ring, s3.slot, 0);
        check(scarab_ring_advance(&ring, 2) == 2 && ring.slot[0].in_use == 0 &&
              ring.slot[1].in_use == 0 && ring.slot[2].in_use == 1,
              "item 2: only the slots the GPU finished with are released");

        XtlRingSlice again;
        check(scarab_ring_alloc(&ring, 4096, 64, &again) == 0 && again.slot == 0 &&
              again.cpu == s0.cpu && md.creates == 1,
              "item 2: a released slot is reused in place -- no second allocation");
        check(ring.reuses == 1, "item 2: the reuse is counted");

        uint64_t uploaded = scarab_ring_frame_upload(&ring);
        check(uploaded == 4096ull * 5 && scarab_ring_frame_upload(&ring) == 0,
              "item 2: the per-frame upload counter returns and clears");

        uint64_t fence_now = 0;
        check(mock_ring_fence_value(&md, &fence_now) == 0 && fence_now == 4,
              "item 2: the host asks the device for the completed fence value");

        // An alignment the ring cannot serve must be refused, never rounded into
        // a pointer past the mapping. A stress probe found the old arithmetic
        // handing out offset 528 KiB of a 256 KiB ring for a 1 MiB alignment,
        // with a CPU pointer a caller would have written through.
        XtlUploadRing ra;
        scarab_ring_init(&ra, &rv, 4 * 64 * 1024, 4);
        XtlRingSlice sa;
        uint64_t al_fallbacks = ra.copy_fallbacks;
        check(scarab_ring_alloc(&ra, 4096, 1ull << 20, &sa) == -1 &&
              ra.copy_fallbacks == al_fallbacks + 1 && sa.cpu == nullptr,
              "item 2: an alignment larger than a slot is refused by name");
        check(scarab_ring_alloc(&ra, 4096, 48, &sa) == -1 &&
              ra.copy_fallbacks == al_fallbacks + 2,
              "item 2: a non-power-of-two alignment is refused by name");
        bool inside = true, aligned_ok = true;
        for (uint64_t align = 64; align <= ra.slot_bytes; align <<= 1) {
            scarab_ring_advance(&ra, UINT64_MAX);
            XtlRingSlice s;
            if (scarab_ring_alloc(&ra, 4096, align, &s) != 0) { aligned_ok = false; continue; }
            if (s.offset + s.size > ra.capacity ||
                (s.cpu && (uint8_t*)s.cpu + s.size > (uint8_t*)ra.cpu + ra.capacity))
                inside = false;
        }
        check(aligned_ok, "item 2: every alignment up to one slot is served");
        check(inside, "item 2: no slice ever leaves the ring's mapping");

        // No device at all: the ring records its shape and refuses to pretend.
        XtlUploadRing headless;
        scarab_ring_init(&headless, nullptr, 4 * 64 * 1024, 4);
        check(headless.cpu == nullptr && headless.recorded == 1,
              "item 2: with no device the ring's shape is recorded, not allocated");
        XtlRingSlice hs;
        check(scarab_ring_alloc(&headless, 4096, 64, &hs) == 0 &&
              hs.grade == XTL_GRADE_RECORDED,
              "item 2: a recorded-only ring still accounts what it would have done");
    }

    // --- item 5: ReBAR placement, an honest probe, and the tiled M4 path ----
    {
        XtlAllocIntent std_g; memset(&std_g, 0, sizeof(std_g));
        std_g.xmem_flags = 0x80; std_g.graphics = 1; std_g.size = 1 * kGiB;

        XtlAdapterCaps caps; memset(&caps, 0, sizeof(caps));
        XtlPlacement p;
        caps.rebar = 1; caps.rebar_window = 1 * kGiB; caps.grade = XTL_GRADE_REAL;
        check(scarab_placement_for_intent_caps(&std_g, &caps, &p) == 0 &&
              p.heap_type == XTL_HEAP_TYPE_CUSTOM && p.memory_pool == XTL_MEMORY_POOL_L1 &&
              p.cpu_page_property == XTL_CPU_PAGE_WRITE_COMBINE &&
              p.grade == XTL_GRADE_REAL,
              "item 5: with ReBAR a Standard allocation is CPU-writable VRAM in place");

        memset(&caps, 0, sizeof(caps)); caps.grade = XTL_GRADE_REAL;
        check(scarab_placement_for_intent_caps(&std_g, &caps, &p) == 0 &&
              p.memory_pool == XTL_MEMORY_POOL_L0 &&
              p.cpu_page_property == XTL_CPU_PAGE_WRITE_BACK,
              "item 5: without ReBAR it stays a system-RAM heap (the existing policy)");

        memset(&caps, 0, sizeof(caps));
        caps.uma = 1; caps.rebar = 1; caps.grade = XTL_GRADE_REAL;
        check(scarab_placement_for_intent_caps(&std_g, &caps, &p) == 0 &&
              p.memory_pool == XTL_MEMORY_POOL_L0,
              "item 5: on a UMA adapter the BAR window is not the mechanism");

        memset(&caps, 0, sizeof(caps));
        caps.rebar = 1; caps.grade = XTL_GRADE_RECORDED;
        check(scarab_placement_for_intent_caps(&std_g, &caps, &p) == 0 &&
              p.grade == XTL_GRADE_RECORDED,
              "item 5: an unproven capability is reported recorded, never real");

        // The process-wide caps are what the plain policy entry point uses, and
        // clearing them restores the original policy exactly.
        XtlAdapterCaps installed; memset(&installed, 0, sizeof(installed));
        installed.rebar = 1; installed.grade = XTL_GRADE_REAL;
        scarab_adapter_caps_set(&installed);
        check(scarab_adapter_caps().rebar == 1 &&
              scarab_placement_for_intent(&std_g, &p) == 0 &&
              p.memory_pool == XTL_MEMORY_POOL_L1,
              "item 5: installed caps are what the runtime policy actually uses");
        scarab_adapter_caps_set(nullptr);
        check(scarab_adapter_caps().rebar == 0 &&
              scarab_placement_for_intent(&std_g, &p) == 0 &&
              p.memory_pool == XTL_MEMORY_POOL_L0,
              "item 5: clearing the caps restores the plan's original placement");

        // The probe proves what it can and invents nothing. A BAR window is not
        // publicly queryable, so it is reported unprovable rather than guessed.
        XtlAdapterCaps probed;
        memset(&probed, 0, sizeof(probed));
        int prc = scarab_adapter_caps_probe(&probed);
        printf("    adapter probe: rc=%d local_budget=%llu\n", prc,
               (unsigned long long)probed.local_budget);
        fflush(stdout);
        check((prc == 0 || prc == -1) && probed.rebar == 0 && probed.rebar_window == 0,
              "item 5: the probe reports the BAR window as unprovable, not invented");

        // The tiled half of M4: reserved resource + UpdateTileMappings, through
        // the one seam the design doc requires.
        MockMapper mm; memset(&mm, 0, sizeof(mm));
        XtlGpuPageMapper mapper;
        mapper.ctx = &mm;
        mapper.create_reserved = mock_mapper_create;
        mapper.update_tile_mappings = mock_mapper_update;
        mapper.release = mock_mapper_release;
        uint64_t pages[2] = { 1, 2 };
        XtlTiledMapResult tr;
        check(scarab_uma_map_gpu_pages(&mapper, 128 * 1024, 1, 2, pages, 2ull << 20,
                                       &tr) == 0 &&
              tr.grade == XTL_GRADE_REAL && tr.pages == 2 &&
              tr.granularity == XTL_PC_TILE_BYTES && mm.created == 1 && mm.mapped == 2,
              "item 5: GPU-visible pages map through the seam (2 MiB console pages reported)");
        check(scarab_uma_map_gpu_pages(nullptr, 128 * 1024, 0, 0, nullptr,
                                       64ull * 1024, &tr) == -1 &&
              tr.grade == XTL_GRADE_REFUSED,
              "item 5: with no mapper bound the GPU-visible path is refused, never faked");
    }

    printf(fails == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
    return fails;
}
