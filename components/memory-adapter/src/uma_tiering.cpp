// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
//
// uma_tiering.cpp -- the console's two-band memory semantics on a discrete PC
// adapter. See include/uma_tiering.h for the contract and
// artifacts/handoff/03-memory-strategy-uma-to-pc.md for the design.
//
// House style: every policy decision is logged on one structured line with a
// grade of real / recorded / refused. Nothing is claimed that did not happen.

#define _WIN32_WINNT 0x0A00
#include "uma_tiering.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <mutex>

// ---------------------------------------------------------------------------
// The XMEM_* band bits (xmem.h). Kept local so this file is self-contained.
// ---------------------------------------------------------------------------
#define XTL_XMEM_CPU        0x00000001ull
#define XTL_XMEM_GRAPHICS   0x00000003ull
#define XTL_XMEM_TOOL       0x00000010ull
#define XTL_XMEM_BAND_ANY   0x00000080ull  // a band flag is present
#define XTL_XMEM_BAND_PREF  0x00000100ull  // preferred (soft) rather than required

static const char* grade_name(uint32_t g) {
    switch (g) {
    case XTL_GRADE_REAL:     return "real";
    case XTL_GRADE_RECORDED: return "recorded";
    default:                 return "refused";
    }
}

static const char* band_name(uint32_t b) {
    return b == XTL_BAND_OPTIMAL ? "optimal" : "standard";
}

// One structured line per decision. printf+fflush matches the repo's logging.
static void log_line(const char* action, uint32_t grade, uint64_t id, uint32_t band,
                     uint64_t size, const XtlBandModel* m) {
    printf("[memory-adapter] uma action=%s grade=%s id=%llu band=%s size=%llu "
           "optimal_used=%llu optimal_limit=%llu standard_used=%llu standard_limit=%llu\n",
           action, grade_name(grade), (unsigned long long)id, band_name(band),
           (unsigned long long)size,
           m ? (unsigned long long)m->optimal_used : 0ull,
           m ? (unsigned long long)m->optimal_limit : 0ull,
           m ? (unsigned long long)m->standard_used : 0ull,
           m ? (unsigned long long)m->standard_limit : 0ull);
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Band model
// ---------------------------------------------------------------------------

static uint64_t apply_headroom(uint64_t budget) {
    uint64_t reserve = budget * XTL_BUDGET_HEADROOM_PERCENT / 100ull;
    return budget > reserve ? budget - reserve : 0;
}

void scarab_band_model_clear(XtlBandModel* m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
}

void scarab_band_model_from_budget(XtlBandModel* m, uint64_t local_budget,
                                   uint64_t nonlocal_budget) {
    if (!m) return;
    uint64_t peak = m->peak;
    uint64_t ou = m->optimal_used, su = m->standard_used;
    m->optimal_limit  = apply_headroom(local_budget);
    m->standard_limit = apply_headroom(nonlocal_budget);
    m->optimal_used = ou;
    m->standard_used = su;
    m->peak = peak;
}

void scarab_band_model_set_limits(XtlBandModel* m, uint64_t optimal_limit,
                                  uint64_t standard_limit) {
    if (!m) return;
    m->optimal_limit = optimal_limit;
    m->standard_limit = standard_limit;
}

int scarab_band_model_account(XtlBandModel* m, int band, uint64_t bytes, int add) {
    if (!m) return -1;
    uint64_t* used;
    if (band == XTL_BAND_OPTIMAL) used = &m->optimal_used;
    else if (band == XTL_BAND_STANDARD) used = &m->standard_used;
    else return -1;
    if (add) {
        *used += bytes;
    } else {
        *used = (*used > bytes) ? (*used - bytes) : 0;
    }
    uint64_t total = m->optimal_used + m->standard_used;
    if (total > m->peak) m->peak = total;
    return 0;
}

// ---------------------------------------------------------------------------
// M1: placement policy. One table, one function.
//
// | console request                              | PC placement                |
// |----------------------------------------------|-----------------------------|
// | XMEM_GPU_OPTIMAL_BANDWIDTH_REQUIRED          | DEFAULT (VRAM/L1), pinned   |
// | XMEM_GPU_OPTIMAL_BANDWIDTH_PREFERRED         | DEFAULT, demotable          |
// | XMEM_STANDARD_BANDWIDTH_REQUIRED / _PREFERRED| CUSTOM + MEMORY_POOL_L0     |
// | graphics + PAGE_GRAPHICS_COHERENT ("onion")  | CUSTOM + WRITE_COMBINE      |
// | XMEM_CPU / no band                           | ordinary committed memory   |
// | XMEM_TOOL                                    | no PC partition: refused    |
// ---------------------------------------------------------------------------

int scarab_placement_for_intent_caps(const XtlAllocIntent* intent,
                                     const XtlAdapterCaps* caps, XtlPlacement* out) {
    if (!intent || !out) return -1;
    memset(out, 0, sizeof(*out));

    // No caps passed means "whatever this process knows about its adapter".
    XtlAdapterCaps local;
    if (!caps) {
        local = scarab_adapter_caps();
        caps = &local;
    }

    const uint64_t f = intent->xmem_flags;
    const bool band_present = (f & XTL_XMEM_BAND_ANY) != 0;
    const bool preferred    = (f & XTL_XMEM_BAND_PREF) != 0;
    const bool optimal_band = (f & 0x00000200ull) != 0;
    const bool required     = band_present && !preferred;
    const bool tool         = (f & XTL_XMEM_TOOL) != 0;
    const bool flag_graphics = (f & 0x00000003ull) == XTL_XMEM_GRAPHICS;
    const bool graphics = intent->graphics != 0 || flag_graphics;

    // The band an allocation is charged to: an explicit band flag wins; a
    // graphics allocation with no hint is treated as optimal (VRAM while it
    // fits) as a labelled policy default; everything else is standard.
    const uint32_t band = band_present ? (optimal_band ? XTL_BAND_OPTIMAL : XTL_BAND_STANDARD)
                                       : (graphics ? XTL_BAND_OPTIMAL : XTL_BAND_STANDARD);

    // 1. Tools partition: no PC equivalent. Refused, mapped to plain committed
    //    system memory so the caller still gets usable storage.
    if (tool) {
        out->heap_type = XTL_HEAP_COMMITTED;
        out->memory_pool = XTL_MEMORY_POOL_L0;
        out->cpu_page_property = XTL_CPU_PAGE_WRITE_BACK;
        out->demotable = 1;
        out->band = XTL_BAND_STANDARD;
        out->grade = XTL_GRADE_REFUSED;
        out->reason = "no tools partition on PC; committed system memory";
        return 0;
    }

    // 2. "Onion" (graphics + PAGE_GRAPHICS_COHERENT): the console's incoherent,
    //    CPU-write-combine, GPU-visible memory. Emulated with a CUSTOM heap over
    //    system RAM + WRITE_COMBINE. Recorded, not real: exact coherence is not
    //    portable.
    if (graphics && intent->coherent) {
        out->heap_type = XTL_HEAP_TYPE_CUSTOM;
        out->memory_pool = XTL_MEMORY_POOL_L0;
        out->cpu_page_property = XTL_CPU_PAGE_WRITE_COMBINE;
        out->pinned = required ? 1u : 0u;
        out->demotable = required ? 0u : 1u;
        out->band = band;
        out->grade = XTL_GRADE_RECORDED;
        out->reason = "onion/incoherent: CUSTOM heap + WRITE_COMBINE over system RAM";
        return 0;
    }

    // 3. GPU-optimal REQUIRED: DEFAULT heap (VRAM / pool L1), pinned.
    if (optimal_band && required) {
        out->heap_type = XTL_HEAP_TYPE_DEFAULT;
        out->memory_pool = XTL_MEMORY_POOL_L1;
        out->cpu_page_property = XTL_CPU_PAGE_NOT_AVAILABLE;
        out->pinned = 1;
        out->demotable = 0;
        out->band = XTL_BAND_OPTIMAL;
        out->grade = XTL_GRADE_REAL;
        out->reason = "GPU-optimal REQUIRED -> DEFAULT heap (VRAM), pinned";
        return 0;
    }

    // 4. GPU-optimal PREFERRED: VRAM while it fits, demotable under pressure.
    if (optimal_band && preferred) {
        out->heap_type = XTL_HEAP_TYPE_DEFAULT;
        out->memory_pool = XTL_MEMORY_POOL_L1;
        out->cpu_page_property = XTL_CPU_PAGE_NOT_AVAILABLE;
        out->pinned = 0;
        out->demotable = 1;
        out->band = XTL_BAND_OPTIMAL;
        out->grade = XTL_GRADE_REAL;
        out->reason = "GPU-optimal PREFERRED -> VRAM while it fits, demotable";
        return 0;
    }

    // 5. STANDARD band (required or preferred): a system-RAM CUSTOM heap -- unless
    //    a sizeable BAR makes VRAM CPU-writable in place, which is the console's
    //    "one pool" shape recovered as far as a PC can (uma-plan item 5). The
    //    grade follows the caps: only a host-installed, proven capability is
    //    reported real.
    if (band_present) {
        if (caps->rebar && !caps->uma && graphics) {
            out->heap_type = XTL_HEAP_TYPE_CUSTOM;
            out->memory_pool = XTL_MEMORY_POOL_L1;
            out->cpu_page_property = XTL_CPU_PAGE_WRITE_COMBINE;
            out->pinned = 0;
            out->demotable = 1;
            out->band = XTL_BAND_STANDARD;
            out->grade = caps->grade == XTL_GRADE_REAL ? XTL_GRADE_REAL : XTL_GRADE_RECORDED;
            out->reason = "STANDARD + ReBAR: CUSTOM + MEMORY_POOL_L1, CPU-writable VRAM in place";
            return 0;
        }
        out->heap_type = XTL_HEAP_TYPE_CUSTOM;
        out->memory_pool = XTL_MEMORY_POOL_L0;
        out->cpu_page_property = XTL_CPU_PAGE_WRITE_BACK;
        out->pinned = 0;
        out->demotable = 1;
        out->band = XTL_BAND_STANDARD;
        out->grade = XTL_GRADE_REAL;
        out->reason = "STANDARD -> CUSTOM heap + MEMORY_POOL_L0 (system RAM)";
        return 0;
    }

    // 6. Graphics resource with no band hint: policy default, provisional and
    //    labelled. GPU resources want VRAM, so prefer it while it fits.
    if (graphics) {
        out->heap_type = XTL_HEAP_TYPE_DEFAULT;
        out->memory_pool = XTL_MEMORY_POOL_L1;
        out->cpu_page_property = XTL_CPU_PAGE_NOT_AVAILABLE;
        out->pinned = 0;
        out->demotable = 1;
        out->band = XTL_BAND_OPTIMAL;
        out->grade = XTL_GRADE_RECORDED;
        out->reason = "graphics, no band hint -> VRAM while it fits (policy default)";
        return 0;
    }

    // 7. XMEM_CPU / no band: ordinary committed system memory.
    out->heap_type = XTL_HEAP_COMMITTED;
    out->memory_pool = XTL_MEMORY_POOL_L0;
    out->cpu_page_property = XTL_CPU_PAGE_WRITE_BACK;
    out->demotable = 1;
    out->band = XTL_BAND_STANDARD;
    out->grade = XTL_GRADE_REAL;
    out->reason = "XMEM_CPU -> ordinary committed memory";
    return 0;
}

// The plain policy entry point: the process-wide adapter caps apply, and with no
// caps installed this is exactly the table above.
int scarab_placement_for_intent(const XtlAllocIntent* intent, XtlPlacement* out) {
    return scarab_placement_for_intent_caps(intent, nullptr, out);
}

// ---------------------------------------------------------------------------
// M2: residency manager
// ---------------------------------------------------------------------------

static uint32_t priority_for(const XtlPlacement& p) {
    if (p.pinned) return XTL_RESIDENCY_PRIORITY_MAXIMUM;
    if (p.band == XTL_BAND_OPTIMAL) return XTL_RESIDENCY_PRIORITY_HIGH;
    if (p.heap_type == XTL_HEAP_COMMITTED) return XTL_RESIDENCY_PRIORITY_LOW;
    return XTL_RESIDENCY_PRIORITY_NORMAL;
}

void scarab_residency_init(XtlResidencyManager* rm, const XtlResidencyDevice* device) {
    if (!rm) return;
    memset(rm, 0, sizeof(*rm));
    if (device) rm->device = *device;
    rm->next_id = 1;
}

void scarab_residency_set_budget(XtlResidencyManager* rm, uint64_t local_budget,
                                 uint64_t nonlocal_budget) {
    if (!rm) return;
    scarab_band_model_from_budget(&rm->model, local_budget, nonlocal_budget);
}

static int device_make_resident(XtlResidencyManager* rm, void* pageable) {
    if (!rm->device.make_resident) return 0;  // recorded-only
    return rm->device.make_resident(rm->device.ctx, pageable, 1) == 0 ? 0 : -1;
}

static int device_evict(XtlResidencyManager* rm, void* pageable) {
    if (!rm->device.evict) return 0;
    return rm->device.evict(rm->device.ctx, pageable, 1) == 0 ? 0 : -1;
}

static void device_set_priority(XtlResidencyManager* rm, void* pageable, uint32_t prio) {
    if (rm->device.set_priority) rm->device.set_priority(rm->device.ctx, pageable, prio);
}

uint64_t scarab_residency_add(XtlResidencyManager* rm, void* pageable,
                              const XtlAllocIntent* intent) {
    if (!rm || !intent) return 0;
    if (rm->count >= XTL_RESIDENCY_MAX) {
        rm->refusals++;
        log_line("RefuseFull", XTL_GRADE_REFUSED, 0, XTL_BAND_STANDARD, intent->size, &rm->model);
        return 0;
    }
    XtlPlacement p;
    if (scarab_placement_for_intent(intent, &p) != 0) return 0;

    XtlResidencyEntry& e = rm->entries[rm->count];
    memset(&e, 0, sizeof(e));
    e.pageable = pageable;
    e.size = intent->size;
    e.band = p.band;
    e.pinned = p.pinned;
    e.demotable = p.demotable;
    e.priority = priority_for(p);
    e.priority_home = e.priority;
    e.resident = 0;
    e.id = rm->next_id++;
    // The placement loses the REQUIRED/PREFERRED distinction for the standard
    // band, so record it here: M7's heuristic must not override a title that
    // explicitly required standard bandwidth. Same flag test as the placement
    // policy's `required` (XTL_XMEM_BAND_ANY without _PREF).
    e.band_required = (intent->xmem_flags & XTL_XMEM_BAND_ANY) != 0 &&
                      (intent->xmem_flags & XTL_XMEM_BAND_PREF) == 0;
    rm->count++;

    scarab_band_model_account(&rm->model, (int)p.band, intent->size, 1);
    return e.id;
}

int scarab_residency_remove(XtlResidencyManager* rm, uint64_t id) {
    if (!rm) return -1;
    for (uint32_t i = 0; i < rm->count; i++) {
        if (rm->entries[i].id == id) {
            scarab_band_model_account(&rm->model, (int)rm->entries[i].band,
                                      rm->entries[i].size, 0);
            for (uint32_t j = i + 1; j < rm->count; j++) rm->entries[j - 1] = rm->entries[j];
            rm->count--;
            return 0;
        }
    }
    return -1;
}

int scarab_residency_make_resident_required(XtlResidencyManager* rm) {
    if (!rm) return -1;
    int decisions = 0;
    for (uint32_t i = 0; i < rm->count; i++) {
        XtlResidencyEntry& e = rm->entries[i];
        if (!e.pinned || e.resident) continue;
        if (rm->device.make_resident) {
            if (device_make_resident(rm, e.pageable) != 0) {
                rm->refusals++;
                log_line("MakeResidentFail", XTL_GRADE_REFUSED, e.id, e.band, e.size, &rm->model);
                continue;
            }
            device_set_priority(rm, e.pageable, e.priority);
            log_line("MakeResident", XTL_GRADE_REAL, e.id, e.band, e.size, &rm->model);
        } else {
            rm->recorded++;
            log_line("MakeResident", XTL_GRADE_RECORDED, e.id, e.band, e.size, &rm->model);
        }
        e.resident = 1;
        rm->decisions++;
        decisions++;
    }
    return decisions;
}

// Evict one entry: it leaves VRAM. An optimal-band entry is demoted to the
// system-RAM band (it still exists, just no longer pinned in VRAM); a standard
// entry is dropped from residency entirely.
static void evict_entry(XtlResidencyManager* rm, XtlResidencyEntry& e) {
    if (rm->device.evict) {
        if (device_evict(rm, e.pageable) == 0) {
            log_line("Evict", XTL_GRADE_REAL, e.id, e.band, e.size, &rm->model);
        } else {
            rm->refusals++;
            log_line("EvictFail", XTL_GRADE_REFUSED, e.id, e.band, e.size, &rm->model);
            return;
        }
    } else {
        rm->recorded++;
        log_line("Evict", XTL_GRADE_RECORDED, e.id, e.band, e.size, &rm->model);
    }
    if (e.band == XTL_BAND_OPTIMAL) {
        // Demote: move the charge from the optimal band to the system-RAM band.
        scarab_band_model_account(&rm->model, XTL_BAND_OPTIMAL, e.size, 0);
        scarab_band_model_account(&rm->model, XTL_BAND_STANDARD, e.size, 1);
        e.band = XTL_BAND_STANDARD;
        e.priority = XTL_RESIDENCY_PRIORITY_LOW;
    }
    e.demotable = 0;
    e.resident = 0;
    rm->evictions++;
    rm->decisions++;
}

int scarab_residency_enforce_budget(XtlResidencyManager* rm) {
    if (!rm) return -1;
    int start = (int)rm->decisions;

    // 1. The required set is resident on init and on every budget notification.
    scarab_residency_make_resident_required(rm);

    // 2. Evict lowest-priority demotable optimal-band entries until the VRAM
    //    band is within its limit.
    for (;;) {
        if (rm->model.optimal_used <= rm->model.optimal_limit) break;
        XtlResidencyEntry* victim = nullptr;
        for (uint32_t i = 0; i < rm->count; i++) {
            XtlResidencyEntry& e = rm->entries[i];
            if (e.band != XTL_BAND_OPTIMAL || !e.demotable) continue;
            if (!victim || e.priority < victim->priority) victim = &e;
        }
        if (!victim) {
            rm->refusals++;
            log_line("RefuseOverBudget", XTL_GRADE_REFUSED, 0, XTL_BAND_OPTIMAL, 0, &rm->model);
            break;
        }
        evict_entry(rm, *victim);
    }

    // 3. A standard-band overflow has no pool beneath it: system RAM is the
    //    bottom of the PC hierarchy, so this is refused rather than faked.
    if (rm->model.standard_used > rm->model.standard_limit) {
        rm->refusals++;
        log_line("RefuseOverBudget", XTL_GRADE_REFUSED, 0, XTL_BAND_STANDARD, 0, &rm->model);
    }
    return (int)rm->decisions - start;
}

int scarab_residency_trim(XtlResidencyManager* rm, uint64_t want_bytes) {
    if (!rm) return -1;
    int start = (int)rm->decisions;
    uint64_t released = 0;
    while (released < want_bytes) {
        XtlResidencyEntry* victim = nullptr;
        for (uint32_t i = 0; i < rm->count; i++) {
            XtlResidencyEntry& e = rm->entries[i];
            if (!e.demotable) continue;
            if (!victim || e.priority < victim->priority) victim = &e;
        }
        if (!victim) break;
        uint64_t sz = victim->size;
        evict_entry(rm, *victim);
        released += sz;
    }
    if (released < want_bytes) {
        rm->refusals++;
        log_line("TrimShortfall", XTL_GRADE_REFUSED, 0, XTL_BAND_STANDARD, released, &rm->model);
    }
    return (int)rm->decisions - start;
}

// ---------------------------------------------------------------------------
// M7: hot-promotion (T04 step 7; memory-strategy risk 3)
//
// A STANDARD-band allocation the GPU reads every frame sits in system RAM and
// costs a PCIe crossing per read. The mitigation the plan calls for is to count
// those references and move the hot ones into VRAM. Notes on the shape:
//
//  - Only entries the placement marked demotable and the title did NOT require
//    are candidates: an explicit REQUIRED is not ours to override.
//  - The band model is the cap. Promotion happens only while the optimal band
//    has room for the whole allocation, so M7 can never push the manager over
//    budget behind enforce_budget's back.
//  - Only entries M7 promoted are demoted by M7 (the `promoted` flag), so a
//    title's own optimal-band allocation is left to enforce_budget.
// ---------------------------------------------------------------------------

void scarab_residency_set_hot_promotion(XtlResidencyManager* rm, int enabled,
                                        uint32_t threshold) {
    if (!rm) return;
    rm->hot_promotion = enabled ? 1u : 0u;
    rm->hot_threshold = threshold ? threshold : XTL_HOT_TOUCH_THRESHOLD_DEFAULT;
    // Whatever the switch does, it must not orphan a promotion it will no
    // longer maintain: hand anything we promoted back to the system-RAM band.
    for (uint32_t i = 0; i < rm->count; i++) {
        XtlResidencyEntry& e = rm->entries[i];
        e.touches = 0;
        e.bytes_touched = 0;
        if (!e.promoted) continue;
        evict_entry(rm, e);
        e.promoted = 0;
        e.priority = e.priority_home;
        device_set_priority(rm, e.pageable, e.priority);
    }
}

int scarab_residency_touch(XtlResidencyManager* rm, uint64_t id) {
    if (!rm || !rm->hot_promotion) return -1;
    for (uint32_t i = 0; i < rm->count; i++) {
        if (rm->entries[i].id != id) continue;
        rm->entries[i].touches++;
        return 0;
    }
    return -1;
}

int scarab_residency_touch_bytes(XtlResidencyManager* rm, uint64_t id,
                                 uint64_t bytes) {
    if (!rm || !rm->hot_promotion) return -1;
    for (uint32_t i = 0; i < rm->count; i++) {
        if (rm->entries[i].id != id) continue;
        rm->entries[i].touches++;
        rm->entries[i].bytes_touched += bytes;
        return 0;
    }
    return -1;
}

int scarab_residency_lookup(const XtlResidencyManager* rm, uint64_t id,
                            XtlResidencyEntry* out) {
    if (!rm || !out) return -1;
    for (uint32_t i = 0; i < rm->count; i++) {
        if (rm->entries[i].id != id) continue;
        *out = rm->entries[i];
        return 0;
    }
    return -1;
}

// Move one entry from the system-RAM band into VRAM. Accounting first, so a
// failed device call cannot leave the bands disagreeing with the entry.
static int promote_hot(XtlResidencyManager* rm, XtlResidencyEntry& e) {
    if (rm->device.make_resident && device_make_resident(rm, e.pageable) != 0) {
        rm->refusals++;
        log_line("PromoteHotFail", XTL_GRADE_REFUSED, e.id, e.band, e.size, &rm->model);
        return -1;
    }
    if (rm->device.make_resident) {
        log_line("PromoteHot", XTL_GRADE_REAL, e.id, e.band, e.size, &rm->model);
    } else {
        rm->recorded++;
        log_line("PromoteHot", XTL_GRADE_RECORDED, e.id, e.band, e.size, &rm->model);
    }
    scarab_band_model_account(&rm->model, XTL_BAND_STANDARD, e.size, 0);
    scarab_band_model_account(&rm->model, XTL_BAND_OPTIMAL, e.size, 1);
    e.band = XTL_BAND_OPTIMAL;
    e.promoted = 1;
    e.resident = 1;
    e.priority = XTL_RESIDENCY_PRIORITY_HIGH;
    device_set_priority(rm, e.pageable, e.priority);
    rm->promotions++;
    rm->decisions++;
    return 0;
}

int scarab_residency_end_frame(XtlResidencyManager* rm) {
    if (!rm) return -1;
    int start = (int)rm->decisions;
    for (uint32_t i = 0; i < rm->count; i++) {
        XtlResidencyEntry& e = rm->entries[i];
        if (e.promoted) {
            if (rm->hot_promotion && e.touches == 0) {
                // Was hot, this frame it was not: give the VRAM back.
                evict_entry(rm, e);
                e.promoted = 0;
                e.priority = e.priority_home;
                device_set_priority(rm, e.pageable, e.priority);
            }
        } else if (rm->hot_promotion && e.band == XTL_BAND_STANDARD &&
                   !e.band_required && e.touches >= rm->hot_threshold) {
            // Item 6: the decision is rate-aware. A count-only threshold would
            // promote a 4 GiB atlas on a sniff of use, and an allocation the
            // title references faster than a residency move can return would be
            // promoted only to be demoted again: thrash. Both are refused by
            // name rather than "promoted" into churn.
            if (e.bytes_touched > XTL_HOT_RATE_CAP_BYTES) {
                rm->rate_refusals++;
                rm->refusals++;
                log_line("PromoteHotRateRefused", XTL_GRADE_REFUSED, e.id, e.band,
                         e.size, &rm->model);
            } else if (e.bytes_touched != 0 &&
                       e.bytes_touched * 100ull < e.size * XTL_HOT_COVERAGE_PERCENT) {
                rm->coverage_refusals++;
                rm->refusals++;
                log_line("PromoteHotTooNarrow", XTL_GRADE_REFUSED, e.id, e.band,
                         e.size, &rm->model);
            } else if (rm->model.optimal_used + e.size <= rm->model.optimal_limit) {
                promote_hot(rm, e);
            } else {
                rm->refusals++;
                log_line("PromoteHotNoRoom", XTL_GRADE_REFUSED, e.id, e.band, e.size,
                         &rm->model);
            }
        }
        e.touches = 0;
        e.bytes_touched = 0;
    }
    return (int)rm->decisions - start;
}

// ---------------------------------------------------------------------------
// Process-wide band model (M5)
// ---------------------------------------------------------------------------

static std::mutex g_uma_lock;
static XtlBandModel g_uma_model;
static int g_uma_source = 0;   // 0 = lazy, 1 = host-installed, -1 = synthetic, -2 = dxgi
static int g_uma_grade = XTL_GRADE_RECORDED;

// Caller must hold g_uma_lock.
static void uma_ensure_locked() {
    if (g_uma_source != 0) return;
    uint64_t lb = 0, nb = 0, lu = 0, nu = 0;
    if (scarab_uma_query_dxgi(&lb, &nb, &lu, &nu) == 0 && lb != 0) {
        scarab_band_model_from_budget(&g_uma_model, lb, nb);
        g_uma_source = -2;
        g_uma_grade = XTL_GRADE_REAL;
        printf("[memory-adapter] uma budget source=dxgi local=%llu nonlocal=%llu grade=real\n",
               (unsigned long long)lb, (unsigned long long)nb);
        fflush(stdout);
        return;
    }
    // No adapter answered: the PC's discrete VRAM is unknowable to this shim.
    // Model it from physical RAM, book it as recorded, and say so. This is a
    // policy, not a hardware band -- never presented as one.
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    uint64_t ram = 0;
    if (GlobalMemoryStatusEx(&ms)) ram = ms.ullTotalPhys;
    uint64_t vram_model = ram * XTL_VRAM_MODEL_RAM_PERCENT / 100ull;
    if (vram_model > XTL_VRAM_MODEL_CAP) vram_model = XTL_VRAM_MODEL_CAP;
    scarab_band_model_from_budget(&g_uma_model, vram_model, ram);
    g_uma_source = -1;
    g_uma_grade = XTL_GRADE_RECORDED;
    printf("[memory-adapter] uma budget source=synthetic ram=%llu vram_model=%llu "
           "grade=recorded (no adapter budget installed; the PC has no second "
           "memory speed - bands are a placement hint only)\n",
           (unsigned long long)ram, (unsigned long long)vram_model);
    fflush(stdout);
}

void scarab_uma_set_budget_source(uint64_t local_budget, uint64_t nonlocal_budget,
                                  uint64_t local_used, uint64_t nonlocal_used,
                                  int has_source) {
    std::lock_guard<std::mutex> g(g_uma_lock);
    if (!has_source) {
        g_uma_source = 0;
        scarab_band_model_clear(&g_uma_model);
        return;
    }
    scarab_band_model_from_budget(&g_uma_model, local_budget, nonlocal_budget);
    g_uma_model.optimal_used = local_used;
    g_uma_model.standard_used = nonlocal_used;
    g_uma_model.peak = local_used + nonlocal_used;
    g_uma_source = 1;
    g_uma_grade = XTL_GRADE_REAL;
}

XtlBandModel scarab_uma_global_model(void) {
    std::lock_guard<std::mutex> g(g_uma_lock);
    uma_ensure_locked();
    return g_uma_model;
}

int scarab_uma_budget_grade(void) {
    std::lock_guard<std::mutex> g(g_uma_lock);
    uma_ensure_locked();
    return g_uma_grade;
}

int scarab_uma_account(int band, uint64_t bytes, int add) {
    std::lock_guard<std::mutex> g(g_uma_lock);
    uma_ensure_locked();
    return scarab_band_model_account(&g_uma_model, band, bytes, add);
}

// ---------------------------------------------------------------------------
// IDXGIAdapter3::QueryVideoMemoryInfo, best-effort over dxgi.dll.
//
// No d3d12.h / dxgi headers: the interfaces are reached through their raw
// vtables, with the indices documented below. Every call is HRESULT-checked;
// any failure unwinds to "no adapter answered". This is provisional and is not
// assumed to work on a host with no discrete adapter (or under Wine).
// ---------------------------------------------------------------------------

typedef long (*CreateDXGIFactory1Fn)(const void* riid, void** factory);

// IDXGIFactory1 vtable: IUnknown(0-2), IDXGIObject(3-6), IDXGIFactory(7-11),
// IDXGIFactory1(12-13). EnumAdapters is index 7.
typedef long (*EnumAdaptersFn)(void* self, unsigned index, void** adapter);
// IDXGIAdapter3 vtable: IUnknown(0-2), IDXGIObject(3-6), IDXGIAdapter(7-9),
// IDXGIAdapter1(10), IDXGIAdapter2(11), IDXGIAdapter3(12+). QueryVideoMemoryInfo
// is index 16.
typedef long (*QueryVideoMemoryInfoFn)(void* self, unsigned node, unsigned group, void* info);
typedef long (*QIAdapter3Fn)(void* self, const void* riid, void** out);

static void* vtable_fn(void* obj, unsigned index) {
    if (!obj) return nullptr;
    void** vtbl = *(void***)obj;
    if (!vtbl) return nullptr;
    return vtbl[index];
}

// DXGI_MEMORY_SEGMENT_GROUP
#define XTL_DXGI_SEGMENT_LOCAL     0u
#define XTL_DXGI_SEGMENT_NON_LOCAL 1u

// {3c8d99d1-4fbf-4181-aef7-2f1ba9bdf1bd}
static const uint8_t IID_IDXGIAdapter3_BYTES[16] = {
    0xd1, 0x99, 0x8d, 0x3c, 0xbf, 0x4f, 0x81, 0x41,
    0xae, 0xf7, 0x2f, 0x1b, 0xa9, 0xbd, 0xf1, 0xbd,
};

typedef struct XtlDxgiMemInfo {
    uint64_t Budget;
    uint64_t CurrentUsage;
    uint64_t AvailableForReservation;
    uint64_t CurrentReservation;
} XtlDxgiMemInfo;

int scarab_uma_query_dxgi(uint64_t* local_budget, uint64_t* nonlocal_budget,
                          uint64_t* local_used, uint64_t* nonlocal_used) {
    if (!local_budget || !nonlocal_budget || !local_used || !nonlocal_used) return -1;

    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    if (!dxgi) return -1;

    CreateDXGIFactory1Fn create = (CreateDXGIFactory1Fn)(void*)GetProcAddress(
        dxgi, "CreateDXGIFactory1");
    if (!create) { FreeLibrary(dxgi); return -1; }

    // IID_IDXGIFactory1 {770aae78-f26f-4dba-a829-253c83d1b387}
    static const uint8_t iid_factory1[16] = {
        0x78, 0xae, 0x0a, 0x77, 0x6f, 0xf2, 0xba, 0x4d,
        0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87,
    };
    void* factory = nullptr;
    if (create(iid_factory1, &factory) != 0 || !factory) { FreeLibrary(dxgi); return -1; }

    EnumAdaptersFn enum_adapters = (EnumAdaptersFn)vtable_fn(factory, 7);
    void* best_adapter3 = nullptr;
    uint64_t best_local = 0;
    if (enum_adapters) {
        // Pick the adapter with the largest LOCAL budget: the discrete GPU on a
        // hybrid machine (the console's semantics only make sense on one).
        for (unsigned i = 0; ; i++) {
            void* adapter = nullptr;
            if (enum_adapters(factory, i, &adapter) != 0 || !adapter) break;
            QIAdapter3Fn qi = (QIAdapter3Fn)vtable_fn(adapter, 0);
            void* adapter3 = nullptr;
            if (qi && qi(adapter, IID_IDXGIAdapter3_BYTES, &adapter3) == 0 && adapter3) {
                QueryVideoMemoryInfoFn q = (QueryVideoMemoryInfoFn)vtable_fn(adapter3, 16);
                XtlDxgiMemInfo info;
                memset(&info, 0, sizeof(info));
                if (q && q(adapter3, 0, XTL_DXGI_SEGMENT_LOCAL, &info) == 0) {
                    if (info.Budget >= best_local) {
                        best_local = info.Budget;
                        best_adapter3 = adapter3;
                        *local_budget = info.Budget;
                        *local_used = info.CurrentUsage;
                    }
                }
            }
        }
    }

    int rc = -1;
    if (best_adapter3 && best_local != 0) {
        QueryVideoMemoryInfoFn q = (QueryVideoMemoryInfoFn)vtable_fn(best_adapter3, 16);
        XtlDxgiMemInfo nl;
        memset(&nl, 0, sizeof(nl));
        if (q && q(best_adapter3, 0, XTL_DXGI_SEGMENT_NON_LOCAL, &nl) == 0) {
            *nonlocal_budget = nl.Budget;
            *nonlocal_used = nl.CurrentUsage;
            rc = 0;
        } else {
            // A LOCAL budget with no NON_LOCAL segment is still usable; report
            // the overflow band as zero so the caller's policy decides.
            *nonlocal_budget = 0;
            *nonlocal_used = 0;
            rc = 0;
        }
    }

    // We deliberately leak the factory/adapter references: the shim is
    // process-lifetime, and this file has no COM headers to call Release()
    // through. That is honest (a bounded one-shot leak) rather than faking a
    // refcount. FreeLibrary is also skipped for the same reason: the module may
    // be shared with the loader.
    (void)dxgi;
    return rc;
}

// ---------------------------------------------------------------------------
// M6: transfer / prefetch
// ---------------------------------------------------------------------------

int scarab_uma_transfer_memory(uint32_t transfer_type, uint64_t transfer_size,
                               XtlTransferResult* out) {
    (void)transfer_type;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->bytes = transfer_size;
    }
    // The PC has no Title/System/Tools partition model. A transfer cannot be
    // honoured as a partition move, so it is a documented no-op returning
    // success: the memory the title holds is already all in one address space.
    // Grade: recorded (we book the call, we do not move bytes).
    if (out) { out->is_transition = 0; out->grade = XTL_GRADE_RECORDED; }
    XtlBandModel m = scarab_uma_global_model();
    log_line("TransferNoOp", XTL_GRADE_RECORDED, 0, XTL_BAND_STANDARD, transfer_size, &m);
    return 0;
}

int scarab_uma_prefetch_memory(void* address, uint64_t size) {
    (void)address; (void)size;
    // PrefetchMemoryX is CPDMA into the graphics L2; the PC runtime exposes no
    // user-mode equivalent. Refused, not faked.
    return XTL_GRADE_REFUSED;
}

// ---------------------------------------------------------------------------
// M4: synthetic physical band boundary
// ---------------------------------------------------------------------------

void scarab_uma_physical_layout(uint64_t page_size, uint64_t section_bytes,
                                uint64_t* out_lowest_page,
                                uint64_t* out_lowest_optimal) {
    if (page_size == 0) page_size = 0x10000ull;
    XtlBandModel m = scarab_uma_global_model();
    uint64_t total_pages = section_bytes / page_size;
    // Standard band occupies the low pages, the GPU-optimal band the high ones.
    // The boundary is the first optimal page, clamped into the section.
    uint64_t optimal_pages = (page_size ? m.optimal_limit / page_size : 0);
    if (optimal_pages > total_pages) optimal_pages = total_pages;
    uint64_t boundary = total_pages - optimal_pages;
    if (out_lowest_page) *out_lowest_page = 1;  // page 0 means "none"
    if (out_lowest_optimal) *out_lowest_optimal = 1 + boundary;
}

// ---------------------------------------------------------------------------
// Adapter capabilities: the ReBAR/SAM question (uma-plan item 5)
//
// The query is *not provable here*, and this file says so instead of inventing
// a BAR size. DXGI's adapter description reports dedicated/shared memory,
// IDXGIAdapter3 reports the budget, D3D12_FEATURE_ARCHITECTURE1 reports the UMA
// flag -- none of them reports the sizeable-BAR window. So the probe reports
// what an adapter did answer (the budget) and leaves `rebar` zero, which is a
// "we cannot prove this on this host" rather than a claim either way. A host
// that knows installs the caps with scarab_adapter_caps_set(); the M1 policy
// then uses them, and the grade it reports follows the caps' own grade.
// ---------------------------------------------------------------------------

static std::mutex g_caps_lock;
static XtlAdapterCaps g_caps;
static int g_caps_source = 0;   // 0 = lazy, 1 = host-installed, -1 = probed

int scarab_adapter_caps_probe(XtlAdapterCaps* out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->grade = XTL_GRADE_RECORDED;

    uint64_t lb = 0, nb = 0, lu = 0, nu = 0;
    const int rc = scarab_uma_query_dxgi(&lb, &nb, &lu, &nu);
    if (rc == 0 && lb != 0) out->local_budget = lb;

    // Deliberately left unclaimed: see the block comment above.
    out->uma = 0;
    out->rebar = 0;
    out->rebar_window = 0;

    printf("[memory-adapter] uma action=AdapterCapsProbe grade=recorded local_budget=%llu "
           "uma=unprovable rebar=unprovable (no public BAR-window query; a host must "
           "install the caps)\n",
           (unsigned long long)out->local_budget);
    fflush(stdout);
    return (rc == 0 && lb != 0) ? 0 : -1;
}

void scarab_adapter_caps_set(const XtlAdapterCaps* caps) {
    std::lock_guard<std::mutex> g(g_caps_lock);
    if (!caps) {
        memset(&g_caps, 0, sizeof(g_caps));
        g_caps_source = 0;
        return;
    }
    g_caps = *caps;
    g_caps_source = 1;
}

XtlAdapterCaps scarab_adapter_caps(void) {
    std::lock_guard<std::mutex> g(g_caps_lock);
    if (g_caps_source == 0) {
        XtlAdapterCaps probed;
        scarab_adapter_caps_probe(&probed);   // writes `probed`, takes no lock
        g_caps = probed;
        g_caps_source = -1;
    }
    return g_caps;
}

// ---------------------------------------------------------------------------
// M4: the tiled / GPU-visible physical-page path (uma-plan item 5)
//
// The reserved-resource + UpdateTileMappings half of M4, behind the one seam the
// design doc requires (risk #4: one seam, not a parallel allocation path). With
// no mapper bound it is refused by name -- the same honesty as the CPU-visible
// placeholder path it sits beside, never a fake resource.
// ---------------------------------------------------------------------------

int scarab_uma_map_gpu_pages(const XtlGpuPageMapper* mapper, uint64_t bytes,
                             uint64_t first_page, uint32_t page_count,
                             const uint64_t* page_numbers,
                             uint64_t console_page_size, XtlTiledMapResult* out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->grade = XTL_GRADE_REFUSED;
    out->granularity = XTL_PC_TILE_BYTES;
    out->reason = "refused";

    if (!mapper || !mapper->create_reserved || !mapper->update_tile_mappings) {
        out->reason = "no GPU page mapper bound: M4 GPU-visible path refused";
        log_line("MapGpuPagesNoSeam", XTL_GRADE_REFUSED, 0, XTL_BAND_OPTIMAL, bytes, nullptr);
        return -1;
    }

    // The console picks 4K/64K/2M pages per allocation; a PC tiled resource has
    // one granularity. Report the mismatch instead of rounding it silently.
    if (console_page_size != 0 && console_page_size != XTL_PC_TILE_BYTES) {
        log_line("TilingGranularityLoss", XTL_GRADE_RECORDED, 0, XTL_BAND_OPTIMAL,
                 console_page_size, nullptr);
    }

    void* resource = nullptr;
    if (mapper->create_reserved(mapper->ctx, bytes, &resource) != 0 || !resource) {
        out->reason = "device refused the reserved resource";
        log_line("MapGpuPagesRefused", XTL_GRADE_REFUSED, 0, XTL_BAND_OPTIMAL, bytes, nullptr);
        return -1;
    }
    if (page_count != 0 &&
        mapper->update_tile_mappings(mapper->ctx, resource, first_page, page_count,
                                     page_numbers) != 0) {
        if (mapper->release) mapper->release(mapper->ctx, resource);
        out->reason = "UpdateTileMappings refused the page list";
        log_line("MapGpuPagesRefused", XTL_GRADE_REFUSED, 0, XTL_BAND_OPTIMAL, bytes, nullptr);
        return -1;
    }

    out->grade = XTL_GRADE_REAL;
    out->bytes = bytes;
    out->pages = page_count;
    out->reason = "reserved resource + UpdateTileMappings";
    log_line("MapGpuPages", XTL_GRADE_REAL, 0, XTL_BAND_OPTIMAL, bytes, nullptr);
    return 0;
}
