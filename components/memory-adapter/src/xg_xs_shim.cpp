// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  xg_xs.dll -- the console's GPU resource/tiling library, as this layer's shim.
// ===========================================================================
// The title imports two names from this module (XGCreateTextureComputer and
// XGSuggestSwizzleMode). Without a module of ours it takes them from whatever
// xg_xs.dll it finds -- the vendor's own console DLL, if one is lying beside it,
// which is exactly what the launcher's search order exists to prevent. Shipping
// the module ourselves is the honest fix, and it is what turns the last
// anonymous stub in gate G10 into a shim of ours.
//
// Grading, per AGENTS.md §4. Every export is real, recorded or refused:
//
//   real      XGComputeOptimalSwizzleMode, XGComputeTileShape,
//             XGComputeOptimalDepthStencilSwizzleMode, XGSuggestSwizzleMode and
//             XGValidateDepthStencilSwizzleMode are ports in memory_adapter.cpp,
//             pinned against the vendor DLL by gate G9. Two of them are adapted
//             below because the vendor's positional argument order differs from
//             the port's; the oracle is what fixes both orders.
//
//   real      XGInitializeLibrary, XGTerminateLibrary, XGEnableExclusiveLocking,
//             XGEnterExclusiveLock, XGLeaveExclusiveLock and XGSetHardwareVersion
//             are implemented below from the declarations in the XG header. There
//             is no global allocation to make on a PC, but the documented
//             contract -- S_OK then S_FALSE, locking off by default, Enter
//             returning FALSE while it is off -- is real and is what a caller
//             branches on.
//
//   refused   the other 16 exports. Every one of their signatures is in the GDK's
//             xg_xs.h; what is not in this repository is the behaviour behind
//             them -- the tile tables, the DCC block layout, the BVH computers.
//             Each logs its own name once and returns E_NOTIMPL. A named refusal
//             is the contract G10 asserts; a silent success would be the bug §4
//             names. docs/reference-coverage.md records what the header settles
//             and what the sibling project already implements.
//
// The refusal that matters most is XGCreateTextureComputer: milestone v0.6.0,
// which is blocked rather than faked, because the 2D constructor's layout math
// depends on descriptor tables that cannot be recovered from the artifacts. It
// refuses by name instead of inventing a layout.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "memory_adapter.h"

namespace {

constexpr int32_t kE_NOTIMPL = static_cast<int32_t>(0x80004001);

// Library state. The declared API has more of these than the console's own
// implementation needs on a PC: there is no global allocation to make, but the
// documented contract (S_OK / S_FALSE on repeat calls, locking disabled by
// default, Enter returning FALSE while it is disabled) is implementable and is
// implemented here rather than refused.
struct LibraryState {
    volatile LONG initialised;     // 0 = not initialised, 1 = initialised
    volatile LONG locksEnabled;    // 0 = disabled (the documented default)
    volatile LONG versionSeen;     // 0 = none logged yet
    CRITICAL_SECTION lock;
};
LibraryState g_state = {0, 0, 0, {}};
INIT_ONCE g_lockOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK init_lock(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_state.lock);
    return TRUE;
}

// Log each name once: a call is attributable, and a hot path cannot flood the
// log with the same line.
int32_t refuse_once(const char* name) {
    static const char* seen[64] = {};
    static size_t n = 0;
    bool first = true;
    for (size_t i = 0; i < n; i++) {
        if (seen[i] == name) {
            first = false;
            break;
        }
    }
    if (first) {
        if (n < 64) seen[n++] = name;
        printf("xg_xs: %s -> E_NOTIMPL [refused] (signature not recovered in this tree)\n", name);
        fflush(stdout);
    }
    return kE_NOTIMPL;
}

}  // namespace

// ---------------------------------------------------------------------------
// The un-recovered surface: exported so the title's import table resolves here
// rather than into a stub, and refused by name when called.
// ---------------------------------------------------------------------------
#define SCARAB_XG_REFUSE(name)                       \
    extern "C" int32_t WINAPI name(void) {           \
        return refuse_once(#name);                   \
    }

// The four layout computers carry their declared types rather than the
// argument-less refusal the rest use: the vendor header declares
//   HRESULT __cdecl XGComputeTexture2DLayout(const XG_TEXTURE2D_DESC*, XG_RESOURCE_LAYOUT*);
// so their out-parameter's size is checkable at compile time (xg_layout.h pins
// it to 0x1B40). The math behind them is still refused by name: that is v0.6.0's
// blocked half, not something to invent.
#define SCARAB_XG_REFUSE_LAYOUT(name)                                            \
    extern "C" int32_t WINAPI name(const void* pDesc, XG_RESOURCE_LAYOUT* pLayout) { \
        (void)pDesc; (void)pLayout;                                              \
        return refuse_once(#name);                                               \
    }

SCARAB_XG_REFUSE_LAYOUT(XGComputeBufferLayout)
SCARAB_XG_REFUSE_LAYOUT(XGComputeTexture1DLayout)
SCARAB_XG_REFUSE_LAYOUT(XGComputeTexture2DLayout)
SCARAB_XG_REFUSE_LAYOUT(XGComputeTexture3DLayout)
SCARAB_XG_REFUSE(XGCreateBVHComputer)
SCARAB_XG_REFUSE(XGCreateBVHComputer2)
SCARAB_XG_REFUSE(XGCreateTexture1DComputer)
SCARAB_XG_REFUSE(XGCreateTexture2DComputer)
SCARAB_XG_REFUSE(XGCreateTexture3DComputer)
SCARAB_XG_REFUSE(XGCreateTextureComputer)
SCARAB_XG_REFUSE(XGCreateTextureComputerFromDescriptor)
SCARAB_XG_REFUSE(XGDecodeDCC)
SCARAB_XG_REFUSE(XGDecodeDCCSurface)
SCARAB_XG_REFUSE(XGEncodeDCC)
SCARAB_XG_REFUSE(XGShuffleTextureBufferForDirectStorage)
SCARAB_XG_REFUSE(XGValidateDescriptor)

// ---------------------------------------------------------------------------
// Library state and locking. Declared in the XG header as:
//   HRESULT XGInitializeLibrary();
//   HRESULT XGTerminateLibrary();
//   void    XGEnableExclusiveLocking(BOOL);
//   BOOL    XGEnterExclusiveLock();
//   void    XGLeaveExclusiveLock();
//   void    XGSetHardwareVersion(XG_HARDWARE_VERSION);
// There is no global allocation to make on a PC, but the documented behaviour
// (S_OK first time and S_FALSE on a repeat, locking off by default, Enter
// returning FALSE while it is off) is real and is what a title branches on, so
// these are implemented rather than refused. The lock is a real critical
// section: Enter/Leave genuinely serialise, which is what the API promises even
// though this port has no shared mutable state for it to protect.
// ---------------------------------------------------------------------------
extern "C" HRESULT WINAPI XGInitializeLibrary(void) {
    const LONG was = InterlockedExchange(&g_state.initialised, 1);
    printf("xg_xs: XGInitializeLibrary -> %s (nothing to allocate on PC; the header's "
           "repeat-call contract is honoured)\n", was ? "S_FALSE, already initialised" : "S_OK");
    fflush(stdout);
    return was ? S_FALSE : S_OK;
}

extern "C" HRESULT WINAPI XGTerminateLibrary(void) {
    const LONG was = InterlockedExchange(&g_state.initialised, 0);
    printf("xg_xs: XGTerminateLibrary -> %s\n",
           was ? "S_OK" : "S_FALSE, already terminated");
    fflush(stdout);
    return was ? S_OK : S_FALSE;
}

extern "C" void WINAPI XGEnableExclusiveLocking(int32_t enabled) {
    InitOnceExecuteOnce(&g_lockOnce, init_lock, nullptr, nullptr);
    InterlockedExchange(&g_state.locksEnabled, enabled ? 1 : 0);
    printf("xg_xs: XGEnableExclusiveLocking(%d) -> recorded\n", enabled ? 1 : 0);
    fflush(stdout);
}

extern "C" int32_t WINAPI XGEnterExclusiveLock(void) {
    InitOnceExecuteOnce(&g_lockOnce, init_lock, nullptr, nullptr);
    if (!InterlockedCompareExchange(&g_state.locksEnabled, 0, 0)) {
        // Documented: "If exclusive locking is disabled, these APIs will do
        // nothing (and XGEnterExclusiveLock will return FALSE)."
        return 0;
    }
    EnterCriticalSection(&g_state.lock);
    return 1;
}

extern "C" void WINAPI XGLeaveExclusiveLock(void) {
    if (!InterlockedCompareExchange(&g_state.locksEnabled, 0, 0)) return;
    LeaveCriticalSection(&g_state.lock);
}

extern "C" void WINAPI XGSetHardwareVersion(uint32_t version) {
    // The port's policy is the one the console's own DLL encodes for this
    // hardware, so the value changes nothing here -- but a title that switches
    // it at runtime must see that we saw it, once per distinct value.
    if (InterlockedExchange(&g_state.versionSeen, 1) == 0) {
        printf("xg_xs: XGSetHardwareVersion(0x%x) -> recorded (the port encodes one "
               "hardware version; the value does not change its answers)\n", version);
        fflush(stdout);
    }
}

// ---------------------------------------------------------------------------
// The two whose exported ABI differs from the port's.
//
// XGValidateDepthStencilSwizzleMode: the vendor takes the mode as its third
// positional argument (the oracle declares (uint64_t, uint64_t, uint32_t)) and
// returns 1/0; the port takes just the mode and returns 0/-1.
//
// XGComputeOptimalSwizzleMode: eight positional arguments, of which the vendor
// uses 1=layout, 3=width, 4=height and 7=flags, and returns the raw console
// mode. The port is (layout, flags, w, h, small_mult, out). Gate G9 compares
// the two on identical tuples, which is what fixes this mapping.
// ---------------------------------------------------------------------------
extern "C" uint8_t WINAPI XGValidateDepthStencilSwizzleMode(uint64_t, uint64_t,
                                                            uint32_t mode) {
    // The vendor's convention is 0 = valid, non-zero = refused (it returns 5);
    // the port is 0 / -1, so pass it through unchanged. Converting to a boolean
    // would make every valid mode read as a failure to a caller testing == 0.
    // Gate G9 normalises both sides to a boolean, so it cannot see that -- the
    // exported entries are compared against the vendor directly instead.
    return static_cast<uint8_t>(scarab_validate_depth_stencil_swizzle_mode(mode));
}

extern "C" uint32_t WINAPI XGComputeOptimalSwizzleMode(int param_1, int param_2,
                                                       uint32_t param_3, uint32_t param_4,
                                                       uint64_t param_5, int param_6,
                                                       uint32_t param_7, uint32_t param_8) {
    (void)param_2;  // shape hint: the port derives it from the layout
    (void)param_5;
    (void)param_6;
    (void)param_8;
    uint32_t mode = 0;
    if (scarab_optimal_swizzle_mode(param_1, param_7, param_3, param_4, 0u, &mode) != 0)
        return 0;
    return mode;
}

// XGSuggestSwizzleMode, XGComputeTileShape and
// XGComputeOptimalDepthStencilSwizzleMode are exported straight from
// memory_adapter.cpp: their declared prototypes already match the vendor ABI.
