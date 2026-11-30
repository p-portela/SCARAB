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
//   refused   the other 22 exports. Their signatures are not recovered in this
//             repository (the console header is not shippable), so each logs its
//             own name once and returns E_NOTIMPL. A named refusal is the
//             contract G10 asserts; a silent success would be the bug §4 names.
//             This is the same "safe stub, explicitly" the d3d12_xs bridge keeps
//             for InternalDriverCallX and PixGetPixieEntryPoints.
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

SCARAB_XG_REFUSE(XGComputeBufferLayout)
SCARAB_XG_REFUSE(XGComputeTexture1DLayout)
SCARAB_XG_REFUSE(XGComputeTexture2DLayout)
SCARAB_XG_REFUSE(XGComputeTexture3DLayout)
SCARAB_XG_REFUSE(XGCreateBVHComputer)
SCARAB_XG_REFUSE(XGCreateBVHComputer2)
SCARAB_XG_REFUSE(XGCreateTexture1DComputer)
SCARAB_XG_REFUSE(XGCreateTexture2DComputer)
SCARAB_XG_REFUSE(XGCreateTexture3DComputer)
SCARAB_XG_REFUSE(XGCreateTextureComputer)
SCARAB_XG_REFUSE(XGCreateTextureComputerFromDescriptor)
SCARAB_XG_REFUSE(XGDecodeDCC)
SCARAB_XG_REFUSE(XGDecodeDCCSurface)
SCARAB_XG_REFUSE(XGEnableExclusiveLocking)
SCARAB_XG_REFUSE(XGEncodeDCC)
SCARAB_XG_REFUSE(XGEnterExclusiveLock)
SCARAB_XG_REFUSE(XGInitializeLibrary)
SCARAB_XG_REFUSE(XGLeaveExclusiveLock)
SCARAB_XG_REFUSE(XGSetHardwareVersion)
SCARAB_XG_REFUSE(XGShuffleTextureBufferForDirectStorage)
SCARAB_XG_REFUSE(XGTerminateLibrary)
SCARAB_XG_REFUSE(XGValidateDescriptor)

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
