// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  audio_shim -- chad.dll, xapu.dll and AcpHal.dll, as the title loads them
// ===========================================================================
// These three are the console's audio silicon:
//
//   chad.dll    the XDSP audio DSP (declared in mf_x/xdspaudio.h)
//   xapu.dll    the XAPU audio processing unit (mf_x/xapu.h)
//   AcpHal.dll  the ACP/SHAPE/XMA hardware HAL (acphal.h)
//
// A PC has no SHAPE unit, no XMA decoder and no XDSP coprocessor, so these calls
// cannot be translated to hardware. They are not unimplementable, though: the GDK
// ships the headers (xdsp.h, mf_x/xdspaudio.h, mf_x/xapu.h, acphal.h) and a
// sibling GPL-3.0 project implements the same objects in software -- see
// docs/reference-coverage.md. Doing that here is a milestone (object models,
// stream/command flow, and a stated divergence for the transforms), so this module
// does the honest smaller thing: make them *present and named*.
//
// That is worth doing. Without it the title's 19 audio imports resolve to
// anonymous trampolines that print a made-up label; with it they resolve to a
// module whose exports are the console's own names, every call is logged with
// the sequence it occurred in, and the refusal is a real HRESULT the caller can
// handle. The log is the input to implementing any of them properly later.
//
// Arguments are read by nobody: the parameter lists below are `...` on purpose.
// Every one of these is a caller-cleaned x64 call, so ignoring the arguments is
// safe, while guessing a struct layout that the header does not ship here would
// not be. Signatures get filled in from the GDK headers one at a time, against
// observed call sites, as the title reaches them.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>

static HRESULT refuse(const char* name) {
    printf("audio: %s -> E_NOTIMPL (console audio hardware; no PC equivalent)\n", name);
    fflush(stdout);
    return E_NOTIMPL;
}

static uint32_t refuse_u32(const char* name) {
    refuse(name);
    return 0;
}

// --- chad.dll: XDSP --------------------------------------------------------
#define REFUSE_HR(name) extern "C" HRESULT WINAPI name(...) { return refuse(#name); }

REFUSE_HR(XDspConnect)
REFUSE_HR(XDspConnectWithMaximumStreamLimit)
REFUSE_HR(XDspDisconnect)
REFUSE_HR(XDspActivate)
REFUSE_HR(XDspDeactivate)
REFUSE_HR(XDspSubmitCommand)
REFUSE_HR(XDspSubmitCommandWithEnvelope)

// --- xapu.dll: XAPU --------------------------------------------------------
REFUSE_HR(XApuConnect)
REFUSE_HR(XApuDisconnect)
REFUSE_HR(XApuEnqueueCommand)
REFUSE_HR(XApuDequeueResult)
REFUSE_HR(XApuGetUtilization)

extern "C" uint32_t WINAPI XApuGetResultCount(...) { return refuse_u32("XApuGetResultCount"); }

// --- AcpHal.dll: ACP / SHAPE / APU -----------------------------------------
REFUSE_HR(AcpHalCreate)
REFUSE_HR(AcpHalAllocateShapeContexts)
REFUSE_HR(AcpHalReleaseShapeContexts)
REFUSE_HR(ApuAlloc)
REFUSE_HR(ApuCreateHeap)
REFUSE_HR(ApuFree)
REFUSE_HR(ApuHeapGetState)
REFUSE_HR(ApuIsVirtualAddressValid)
REFUSE_HR(ApuMapApuAddress)
REFUSE_HR(ApuMapVirtualAddress)

// The host must be able to load these DLLs for a single unrelated export (each
// .def ships its own subset), so there is nothing else to initialise here.
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
