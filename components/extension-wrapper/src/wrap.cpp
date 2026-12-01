// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  wrap.cpp -- wrapper layer: owns the console (Scarlett) D3D12 extension surface
//              and forwards the PC surface to a real PC D3D12 object.
// ===========================================================================
// WHY A WRAPPER IS NEEDED
// The bridge (bridge/) forwards the *free functions* of the console runtime to
// PC d3d12.dll. That is enough for the standard API but not for the extension
// surface: the console appends methods to the PC interfaces (the UMD reports
// errors as "ID3D12Device::CreateCommandQueueX ...", i.e. X methods sit on the
// device vtable) and adds a console-only command-list type. A plain PC device
// object handed to the title cannot serve those calls. The objects returned to
// the title must therefore be wrappers: identical in their PC part, extended in
// their console part.
//
// WHY THE WRAPPER INHERITS FROM THE REAL INTERFACES
// The classes derive from the genuine Agility SDK interfaces and mark every
// forwarded method `override`, so the compiler verifies all 53 (device) and 76
// (command list) signatures against the real ABI. There is no hand-maintained
// vtable and no chance of an off-by-one slot in the part that is known. Only the
// appended console methods have an assumed order, and those are instrumented.
//
// PROVENANCE: wrap/console_extensions.h, wrap/iid_provenance.json.
//   names + D3D12CONS_* symbols: recovered from the console UMD's validation
//   strings. Ordering: settled from the console header's own function table,
//   dumped by tools/dump_console_interfaces.py into docs/*.tsv and generated into
//   the tables below -- and machine-checked by G5's slot-layout test against both
//   that record and a retail title's measured call sites (78-80). The QI audit
//   stays on as the *runtime* instrument: what it names is an IID nobody has
//   classified yet, which is how the remaining gaps get closed.
//   Residual assumption: the handful of methods the header does NOT declare
//   (FillRawBuffer, FillMemoryWithPattern, the "-" rows in
//   docs/console-extension-slots.md) have inferred signatures. Everything else in
//   that position refuses by name, so a wrong guess there cannot silently serve a
//   method at the wrong index.
// ===========================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <new>

#include "console_extensions.h"

// --------------------------------------------------------------------------
// logging + QueryInterface audit
// --------------------------------------------------------------------------
// One logger, shared with the bridge: components/common/include/module_log.h.
// It is named after *this* module. The copy that used to live here took the host
// executable's path and appended ".wrap.log" to it unchecked, which wrote past a
// MAX_PATH buffer whenever that path was long; the shared version refuses
// instead of truncating.
#include "module_log.h"

static scarab::ModuleLog g_log;
static volatile LONG g_qi_audit = 1;   // on: a denied QI is the usual first wall

static void wlog(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    g_log.vlog(static_cast<const void*>(&g_log), L".wrap.log", fmt, ap);
    va_end(ap);
}

// One refusal for every console extension slot this layer does not implement.
// It names the slot index, which is the only fact the generated stubs cannot
// infer: a title that dies here can be traced back to a specific ABI position.
static HRESULT refuse_slot(int slot) {
    wlog("console extension X-slot %d -> E_NOTIMPL (not implemented by this layer)", slot);
    return E_NOTIMPL;
}

// The console's absolute slot number, for a method the PC header does not declare
// at all: there is no function of ours to permute into that position.
static HRESULT console_slot_refusal(int slot, const char* name) {
    static const char* seen[32] = {};
    static unsigned n = 0;
    for (unsigned i = 0; i < n; i++)
        if (seen[i] == name) return E_NOTIMPL;
    if (n < 32) {
        seen[n++] = name;
        wlog("console slot %d (%s) -> E_NOTIMPL (no PC method of that name; the "
             "console vtable is in place, the implementation is not)", slot, name);
    }
    return E_NOTIMPL;
}

extern "C" void scarab_wrapper_set_qi_audit(int on) {
    InterlockedExchange(&g_qi_audit, on ? 1 : 0);
}

static void audit_qi(const char* who, REFIID riid, HRESULT hr) {
    if (!InterlockedCompareExchange(&g_qi_audit, 0, 0)) return;
    wlog("QI %-8s { %08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x } -> 0x%08lx",
         who, riid.Data1, riid.Data2, riid.Data3,
         riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
         riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7], (unsigned long)hr);
}

// --------------------------------------------------------------------------
// IID tables
// --------------------------------------------------------------------------
#include "iid_console.inc"     // 60 console-specific GUIDs exported by the runtime

static bool eq(REFIID a, REFIID b) { return memcmp(&a, &b, sizeof(IID)) == 0; }

// PC IIDs answered with the *wrapper*, so interception survives repeated QI.
// The console header gives ID3D12Device8 the GUID the PC SDK used before it was
// renumbered (728f1fa2 vs 9218e6bb). A console caller asks for the console one,
// so both are answered by this object.
static const IID IID_ID3D12Device8Console =
    {0x728f1fa2, 0xea11, 0x4a9f, {0x9b, 0x52, 0x9b, 0x42, 0xa4, 0x84, 0xd5, 0xc9}};

static const IID* const kDevicePcIids[] = {
    &IID_IUnknown, &IID_ID3D12Object, &IID_ID3D12DeviceChild, &IID_ID3D12Pageable,
    &IID_ID3D12Device, &IID_ID3D12Device1, &IID_ID3D12Device2,
    &IID_ID3D12Device3, &IID_ID3D12Device4,
    // Console callers ask for versions the PC runtime here does not implement
    // (a GDKX sample asks for Device8). The object is the console one either way:
    // anything above Device4 that reaches an unfilled slot is refused by name,
    // which is the same contract the X block already keeps.
    &IID_ID3D12Device5, &IID_ID3D12Device6, &IID_ID3D12Device7, &IID_ID3D12Device8,
    &IID_ID3D12Device8Console,
};
// The console header gives ID3D12GraphicsCommandList6 the GUID the PC SDK used
// before it was renumbered (4024-474c vs e548-4cfa), the same split as Device8.
static const IID IID_ID3D12GraphicsCommandList6Console =
    {0xc3827890, 0x4024, 0x474c, {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};

static const IID* const kListPcIids[] = {
    &IID_IUnknown, &IID_ID3D12Object, &IID_ID3D12DeviceChild, &IID_ID3D12Pageable,
    &IID_ID3D12CommandList,
    &IID_ID3D12GraphicsCommandList, &IID_ID3D12GraphicsCommandList1,
    &IID_ID3D12GraphicsCommandList2, &IID_ID3D12GraphicsCommandList3,
    &IID_ID3D12GraphicsCommandList4, &IID_ID3D12GraphicsCommandList5,
    &IID_ID3D12GraphicsCommandList6, &IID_ID3D12GraphicsCommandList6Console,
};

// --------------------------------------------------------------------------
// Command list wrapper
//
// One class serves both the graphics list and the DMA list. It implements the
// full console list interface (ID3D12ConsDmaCommandList = graphics extensions +
// DMA extensions); m_isDma decides whether QI answers for the DMA IID. The
// console DMA IID is the one console interface IID that is *proven* - it is
// exported by the console runtime at ordinal 100 - so this needs no guessing.

// --------------------------------------------------------------------------
// DXGI surface the console expects and the PC device does not answer.
//
// A GDKX sample uses DXGI for one thing: IDXGIDevice1 -> GetAdapter ->
// EnumOutputs(0) -> IDXGIOutput, then hands that output to SetFrameIntervalX.
// Scarlett has exactly one display, so the PC translation is one adapter and
// one output; nothing is scanned out through them (PresentX does that).
// Everything not needed for that chain is refused by name.
// --------------------------------------------------------------------------
struct StubAdapter;

struct StubOutput : public IDXGIOutput {
    LONG m_ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        static const IID* const kIids[] = {&IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIOutput};
        for (auto* iid : kIids)
            if (eq(riid, *iid)) { *ppv = static_cast<IDXGIOutput*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC* d) override {
        if (!d) return E_POINTER;
        memset(d, 0, sizeof(*d));
        memcpy(d->DeviceName, "\\\\.\\DISPLAY1", sizeof("\\\\.\\DISPLAY1"));
        d->AttachedToDesktop = TRUE;
        d->DesktopCoordinates = {0, 0, 1920, 1080};
        d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT, UINT, UINT* n, DXGI_MODE_DESC* d) override {
        // One mode, 1920x1080@60: the console reports the panel it is on, and
        // the host window is created at that size by the sample.
        if (n && !d) { *n = 1; return S_OK; }
        if (n && d && *n >= 1) {
            memset(d, 0, sizeof(*d));
            d->Width = 1920; d->Height = 1080;
            d->RefreshRate = {60, 1};
            d->Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d->Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
            *n = 1;
            return S_OK;
        }
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC*, DXGI_MODE_DESC* m, IUnknown*) override {
        if (!m) return E_POINTER;
        memset(m, 0, sizeof(*m));
        m->Width = 1920; m->Height = 1080;
        m->RefreshRate = {60, 1};
        m->Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE WaitForVBlank() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown*, BOOL) override { return E_NOTIMPL; }
    void ReleaseOwnership() override {}
    HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }

    // --- console-appended, after every PC method ---------------------------
    // d3d12_xs.h's DXGIOutput_Function_Table ends with GetRefreshRate,
    // GetAspectRatio and GetDisplayModeListX, so a console caller reaches them
    // in exactly these three slots past the PC interface. Declaring them here,
    // after the overrides above, puts them where that caller looks. The mode
    // struct is mirrored because the GDK headers clash with the mingw ones in
    // this translation unit; the layout is copied field for field.
    struct XboxModeDesc {
        UINT Width, Height;
        DXGI_RATIONAL RefreshRate;
        DXGI_FORMAT Format;
        DXGI_MODE_SCANLINE_ORDER ScanlineOrdering;
        DXGI_MODE_SCALING Scaling;
        UINT Flags;   // DXGIXBOX_MODE_FLAGS: 0x1 = variable refresh rate
    };

    virtual HRESULT STDMETHODCALLTYPE GetRefreshRate(DXGI_RATIONAL* r) {
        if (!r) return E_POINTER;
        r->Numerator = 120; r->Denominator = 1;
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE GetAspectRatio(DXGI_RATIONAL* r) {
        if (!r) return E_POINTER;
        r->Numerator = 16; r->Denominator = 9;
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE GetDisplayModeListX(DXGI_FORMAT fmt, UINT, UINT* count,
                                                          XboxModeDesc* modes) {
        if (!count) return E_POINTER;
        // One panel, two rates: the console reports the modes it can scan out,
        // and the sample derives its supported frame intervals from them.
        const unsigned kModes = 2;
        if (!modes) { *count = kModes; return S_OK; }
        if (*count < kModes) return E_INVALIDARG;
        const UINT rates[kModes] = {120, 60};
        for (unsigned i = 0; i < kModes; i++) {
            XboxModeDesc& m = modes[i];
            memset(&m, 0, sizeof(m));
            m.Width = 1920; m.Height = 1080;
            m.RefreshRate.Numerator = rates[i]; m.RefreshRate.Denominator = 1;
            m.Format = fmt;
            m.Flags = 0;   // no VRR: the host window cannot switch it on
        }
        *count = kModes;
        return S_OK;
    }
};

struct StubAdapter : public IDXGIAdapter1 {
    LONG m_ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        static const IID* const kIids[] = {&IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIAdapter,
                                           &IID_IDXGIAdapter1};
        for (auto* iid : kIids)
            if (eq(riid, *iid)) { *ppv = static_cast<IDXGIAdapter1*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE EnumOutputs(UINT index, IDXGIOutput** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (index != 0) return DXGI_ERROR_NOT_FOUND;   // the console has one panel
        *out = new (std::nothrow) StubOutput();
        if (!*out) return E_OUTOFMEMORY;
        wlog("DXGI EnumOutputs(0) -> stub output (one panel, as on the console)");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC* d) override {
        if (!d) return E_POINTER;
        memset(d, 0, sizeof(*d));
        memcpy(d->Description, "Scarab host adapter", sizeof("Scarab host adapter"));
        d->DedicatedVideoMemory = 12ull * 1024 * 1024 * 1024;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1* d) override {
        if (!d) return E_POINTER;
        memset(d, 0, sizeof(*d));
        memcpy(d->Description, "Scarab host adapter", sizeof("Scarab host adapter"));
        d->DedicatedVideoMemory = 12ull * 1024 * 1024 * 1024;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID, LARGE_INTEGER*) override { return E_NOTIMPL; }
};

struct StubDxgiDevice : public IDXGIDevice1 {
    LONG m_ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        static const IID* const kIids[] = {&IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDevice,
                                           &IID_IDXGIDevice1};
        for (auto* iid : kIids)
            if (eq(riid, *iid)) { *ppv = static_cast<IDXGIDevice1*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** out) override {
        if (!out) return E_POINTER;
        *out = new (std::nothrow) StubAdapter();
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC*, UINT, DXGI_USAGE,
                                            const DXGI_SHARED_RESOURCE*, IDXGISurface**) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const*, DXGI_RESIDENCY*, UINT) override {
        return S_OK;   // a console title polls this; "fully resident" is true here
    }
    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* p) override {
        if (p) *p = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* p) override {
        if (p) *p = 1;
        return S_OK;
    }
};

// --------------------------------------------------------------------------
// Private unwrap interface (never exported)
//
// The PC runtime only accepts objects it created: ExecuteCommandLists downcasts
// its arguments to its own vtable and asserts otherwise (measured -- vkd3d says
// "unsafe_impl_from_ID3D12CommandList Failed assertion"). A wrapper list is not
// one of its objects, so the queue has to swap it back for the PC list behind
// it. This interface is how it asks, without guessing from pointers.
// --------------------------------------------------------------------------
static const IID IID_IScarabPcObject =
    {0x9d3f0a51, 0x2b6c, 0x4e8a, {0x9c, 0x11, 0x7f, 0x3e, 0x52, 0xaa, 0x0d, 0x41}};

struct IScarabPcObject : public IUnknown {
    virtual void* STDMETHODCALLTYPE ScarabPcObject() = 0;
};

// --------------------------------------------------------------------------
// Console vtable order: the graphics command list
// --------------------------------------------------------------------------
// The console declares 45 extension methods at absolute 62 -- before the methods
// ID3D12GraphicsCommandList1..6 add -- and the PC header can only append them
// after. So the object owns a permuted copy of its own table, exactly as the
// device does, with one difference: the PC header has no method at all for 21 of
// the console's positions (DispatchRaysX, SyncTopOfPipeX, ...), and those get a
// generated refusal thunk. docs/console-graphics-list.tsv is the committed order
// the map is generated from.
#include "gen_gfxlist_vtable.inc"

static void** g_gfxlist_own_vtable = nullptr;


// A permutation can name a class slot that holds no function -- the class's own
// table is shorter than the console's. Installing such an entry and calling it
// jumps into the middle of this DLL, which is exactly what a GDKX sample did.
// Any entry that is not executable memory becomes a named refusal instead.
static bool is_code(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD ex = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                     PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & ex) != 0;
}

// The class's own vtable length, measured from the object: it ends at the first
// entry that is not code. A permutation generated from the header can name slots
// past that end (the console declares more methods than this class implements),
// and reading them picks up whatever .rdata sits next -- including another
// vtable's code pointers, which is how a call ends up in an unrelated function.
static unsigned own_vtable_length(void** own) {
    unsigned n = 0;
    while (n < 512 && is_code(own[n])) n++;
    return n;
}

static void** console_gfxlist_vtable(void** own) {
    static void** table = nullptr;
    if (table) return table;
    auto** t = new (std::nothrow) void*[kGfxListConsoleSlots];
    if (!t) return own;   // out of memory: keep the PC order rather than crash
    const unsigned ownLen = own_vtable_length(own);
    for (unsigned i = 0; i < kGfxListConsoleSlots; i++) {
        const unsigned short to = kGfxListConsoleToOwn[i];
        // `to >= ownLen` means the class has no such slot: refuse by name rather
        // than read the next object's memory.
        void* f = (to == kGfxListHole || to >= ownLen) ? const_cast<void*>(kGfxListHoles[i])
                                                       : own[to];
        t[i] = is_code(f) ? f : const_cast<void*>(kGfxListHoles[i]);
    }
    g_gfxlist_own_vtable = own;
    table = t;
    int rejected = 0;
    for (unsigned i = 0; i < kGfxListConsoleSlots; i++) {
        if (t[i] == const_cast<void*>(kGfxListHoles[i]) && kGfxListConsoleToOwn[i] != kGfxListHole) {
            if (rejected++ < 8)
                wlog("gfxlist slot %u: own[%u] (-> %p) is not code -> refusal", i,
                     kGfxListConsoleToOwn[i], own[kGfxListConsoleToOwn[i]]);
        }
    }
    wlog("gfxlist table %p from own %p, %u slots, %d rejected, slot32=%p slot2=%p",
         (void*)t, (void*)own, kGfxListConsoleSlots, rejected, t[32], t[2]);
    return t;
}

// The console's D3D12_RESOURCE_STATE_PRESENT is its own bit (gen9/d3d12_xs.h:
// 0x100000), not the PC header's 0, && it is only legal there because the resource
// was created with ALLOW_DISPLAY for the compositor to scan out. With no scanout on
// this host the state has to become one the host accepts, && it has to become the
// *same* one at creation && in every barrier that names it, or the state machine
// desynchronises. A barrier carrying 0x100000 is rejected by the host, && that is
// not a lost barrier but a poisoned list: vkd3d then refuses Close() with
// E_INVALIDARG && the frame never executes.
static UINT console_state_to_host(const D3D12_RESOURCE_DESC* desc, UINT state) {
    const UINT kConsPresent = 0x100000u;
    if (state != kConsPresent) return state;
    return (desc && (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
               ? (UINT)D3D12_RESOURCE_STATE_RENDER_TARGET
               : (UINT)D3D12_RESOURCE_STATE_COMMON;
}

struct CommandListWrapper : public ID3D12ConsDmaCommandList, public IScarabPcObject {
    ID3D12GraphicsCommandList6* m_pc;       // +0x10
    // A console caller inlines commands as packet writes into the object's putter
    // (gen9/d3d12_xs.h, D3D12XboxPutBuffer): every inline method first tests
    // `m_Putter.m_pCurrent < m_Putter.m_pLimit_*` and, when that passes, writes the
    // packet at m_pCurrent. This object owns no packet buffer, so the putter is
    // filled with "already full": current is a sentinel above every limit and all
    // limits are null, so every test fails and every console call falls back to
    // CommandListFunction() -- the function table at qword 0, which this class
    // installs. These fields sit where the console's putter sits *by measurement*:
    // on this object m_pCurrent reads +0x18 and m_pLimit_Draw +0x28, and a Draw
    // packet landing at these members was exactly the old failure. The asserts below
    // make any layout drift a build error instead of a silent packet write.
    void* m_consolePutCurrent = reinterpret_cast<void*>(static_cast<size_t>(-1)); // +0x18 m_pCurrent
    void* m_consolePutLimit = nullptr;             // +0x20 m_pLimit
    void* m_consolePutLimitDraw = nullptr;         // +0x28 m_pLimit_Draw
    void* m_consolePutLimitApi = nullptr;          // +0x30 m_pLimit_Api
    void* m_consolePutUnbiasedApi = nullptr;       // +0x38 m_pUnbiasedLimit_Api
    ID3D12DeviceX*              m_device;   // owning wrapper, not addref'd
    ID3D12Device4*              m_pcDevice; // PC device, not addref'd; backs fills
    LONG m_ref;
    bool m_isDma;
    UINT m_backStencilRef;                  // PC has a front reference only

    // Fill sources stay alive until this list is destroyed: a fill only
    // *records* the copy, so releasing the upload before the GPU runs the list
    // would be a use-after-free. Dropping them with the list is the same
    // lifetime D3D12 already requires of the list relative to its execution.
    struct FillUpload { ID3D12Resource* res; FillUpload* next; };
    FillUpload* m_fillUploads;

    CommandListWrapper(ID3D12GraphicsCommandList6* pc, ID3D12DeviceX* dev, bool isDma,
                       ID3D12Device4* pcDevice = nullptr)
        : m_pc(pc), m_device(dev), m_pcDevice(pcDevice), m_ref(1), m_isDma(isDma),
          m_backStencilRef(0), m_fillUploads(nullptr) {
        // The offsets the console's putter reads on this object, asserted rather than
        // assumed: an unasserted drift here writes packets into whatever member moved.
        static_assert(__builtin_offsetof(CommandListWrapper, m_consolePutCurrent) == 0x18,
                      "console list m_Putter.m_pCurrent must sit at +0x18");
        static_assert(__builtin_offsetof(CommandListWrapper, m_consolePutLimitDraw) == 0x28,
                      "console list m_Putter.m_pLimit_Draw must sit at +0x28");
        static_assert(__builtin_offsetof(CommandListWrapper, m_consolePutLimit) == 0x20,
                      "console list m_Putter.m_pLimit must sit at +0x20");
        static_assert(__builtin_offsetof(CommandListWrapper, m_consolePutLimitApi) == 0x30,
                      "console list m_Putter.m_pLimit_Api must sit at +0x30");
        static_assert(__builtin_offsetof(CommandListWrapper, m_consolePutUnbiasedApi) == 0x38,
                      "console list m_Putter.m_pUnbiasedLimit_Api must sit at +0x38");
        // A graphics list gets the console order. A DMA list does NOT yet: the
        // console's ID3D12XboxDmaCommandList is its own 34-slot interface, so
        // permuting this object to the graphics order would put fill and copy
        // calls at positions that belong to a different interface. Until that
        // class exists (docs/console-vtable-layout.md), the DMA object keeps the
        // class order, which is wrong for a console DMA caller but never routes a
        // fill to an unrelated method.
        if (!m_isDma) {
            auto*** self = reinterpret_cast<void***>(this);
            *self = console_gfxlist_vtable(*self);
            wlog("gfxlist obj %p pc %p vtable %p (own %p)", (void*)this, (void*)m_pc,
                 (void*)*self, (void*)g_gfxlist_own_vtable);
        }
    }
    virtual ~CommandListWrapper() {
        while (m_fillUploads) {
            FillUpload* n = m_fillUploads->next;
            if (m_fillUploads->res) m_fillUploads->res->Release();
            delete m_fillUploads;
            m_fillUploads = n;
        }
    }

    // Record `SizeBytes` of `Value` at `Offset` into a buffer.
    //
    // D3D12 has no pattern fill -- the console's command processor does it in
    // hardware -- so the PC equivalent is the one this runtime does have: the
    // value materialised once in a mapped UPLOAD buffer and copied into the
    // destination by the copy engine in chunks. That is a real translation of
    // the documented semantics (every 4-byte word of the range becomes Value),
    // not a stand-in for it.
    bool record_uniform_fill(ID3D12Resource* pResource, UINT64 Offset, UINT64 SizeBytes,
                             UINT32 Value, const char* what) {
        if (!pResource) {
            wlog("%s: null resource -> refused (nothing recorded)", what);
            return false;
        }
        if (SizeBytes == 0) {
            wlog("%s: zero size -> nothing to do", what);
            return true;
        }
        if (!m_pc || !m_pcDevice) {
            wlog("%s: no PC command list/device bound -> refused (nothing recorded)", what);
            return false;
        }

        const UINT64 kChunk = 64ull * 1024ull;
        const UINT64 chunk = SizeBytes < kChunk ? SizeBytes : kChunk;

        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;

        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = chunk;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ID3D12Resource* up = nullptr;
        HRESULT hr = m_pcDevice->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_ID3D12Resource, (void**)&up);
        if (FAILED(hr) || !up) {
            wlog("%s: upload buffer creation failed (0x%08lx) -> refused, nothing recorded",
                 what, (unsigned long)hr);
            return false;
        }

        void* p = nullptr;
        D3D12_RANGE noRead = {0, 0};
        hr = up->Map(0, &noRead, &p);
        if (FAILED(hr) || !p) {
            wlog("%s: upload buffer Map failed (0x%08lx) -> refused, nothing recorded",
                 what, (unsigned long)hr);
            up->Release();
            return false;
        }
        for (UINT64 i = 0; i + 4 <= chunk; i += 4) memcpy((unsigned char*)p + i, &Value, 4);
        if (chunk & 3ull)
            memcpy((unsigned char*)p + (chunk & ~3ull), &Value, (size_t)(chunk & 3ull));
        up->Unmap(0, nullptr);

        // The console call states no resource-state requirement because its
        // command processor handles coherence; on PC the copy engine needs
        // COPY_DEST. COMMON is the state a buffer is created in and the state it
        // is left in afterwards; a resource already in another state is a
        // caller error the debug layer reports rather than one this code guesses
        // its way out of.
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = pResource;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        m_pc->ResourceBarrier(1, &b);

        UINT64 done = 0, copies = 0;
        while (done < SizeBytes) {
            const UINT64 n = (SizeBytes - done < chunk) ? (SizeBytes - done) : chunk;
            m_pc->CopyBufferRegion(pResource, Offset + done, up, 0, n);
            done += n;
            copies++;
        }

        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        m_pc->ResourceBarrier(1, &b);

        // Lease the upload. If even the lease node cannot be allocated the
        // buffer is leaked on purpose rather than released: the recorded copy
        // would otherwise read freed memory when the GPU runs it.
        FillUpload* node = new (std::nothrow) FillUpload;
        if (!node) {
            wlog("%s: could not track the upload buffer -> leaking it on purpose so the "
                 "recorded copy stays valid", what);
        } else {
            node->res = up;
            node->next = m_fillUploads;
            m_fillUploads = node;
        }

        wlog("%s(res=%p, off=%llu, size=%llu, value=0x%x) -> real: %llu-byte upload, "
             "%llu CopyBufferRegion, COMMON->COPY_DEST->COMMON",
             what, pResource, (unsigned long long)Offset, (unsigned long long)SizeBytes,
             Value, (unsigned long long)chunk, (unsigned long long)copies);
        return true;
    }

    // ---- IUnknown: hand-written, QI is where the console IIDs are served -----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        for (auto* iid : kListPcIids)
            if (eq(riid, *iid)) {
                *ppv = static_cast<ID3D12GraphicsCommandList6*>(this);
                AddRef(); audit_qi("list", riid, S_OK);
                return S_OK;
            }
        if (m_isDma && eq(riid, IID_ID3D12ConsDmaCommandList)) {
            *ppv = static_cast<ID3D12ConsDmaCommandList*>(this);
            AddRef(); audit_qi("dma-list", riid, S_OK);
            return S_OK;
        }
        if (eq(riid, IID_IScarabPcObject)) {
            *ppv = static_cast<IScarabPcObject*>(this);
            AddRef();
            return S_OK;
        }
        // Unknown IID. If we serve it from the PC object the caller gets an
        // UNWRAPPED object and interception is lost for that interface, so log it
        // loudly: an entry here is exactly how the missing console IIDs
        // (ID3D12ConsComputeCommandList et al.) will be identified at runtime.
        if (m_pc) {
            HRESULT hr = m_pc->QueryInterface(riid, ppv);
            audit_qi("list", riid, hr);
            if (SUCCEEDED(hr))
                wlog("QI list: UNKNOWN IID %08lx-%04x served unwrapped by the PC object",
                     riid.Data1, riid.Data2);
            return hr;
        }
        audit_qi("list", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) {
            if (m_pc) m_pc->Release();
            // The destructor is reached through the vtable on this toolchain (an
            // explicit `this->~T()` still emits a dispatch through the vptr), and
            // the console table has no destructor entries -- its tail belongs to
            // console methods. So put the class's own table back first, destroy,
            // then free the block we allocated.
            auto*** self = reinterpret_cast<void***>(this);
            if (!m_isDma && g_gfxlist_own_vtable) *self = g_gfxlist_own_vtable;
            this->~CommandListWrapper();
            ::operator delete(this);
        }
        return (ULONG)r;
    }
    void* STDMETHODCALLTYPE ScarabPcObject() override { return m_pc; }

    // ---- generated ABI-exact forwarding (76 methods) -------------------------
    // Includes CopyResource, which the DMA interface also declares: the forward
    // to the PC list is the correct behaviour for a DMA engine copy, so it is
    // deliberately left to the generated code rather than duplicated by hand.
#include "gen_clist.inc"

    // Console slot 26. Translated rather than forwarded: see console_state_to_host.
    // A transition to or from the console's PRESENT bit is rewritten to the state the
    // resource was actually created in, on both sides of the barrier.
    void STDMETHODCALLTYPE ResourceBarrier(UINT numBarriers,
                                           const D3D12_RESOURCE_BARRIER* pBarriers) override {
        if (!m_pc || !numBarriers || !pBarriers) return;
        D3D12_RESOURCE_BARRIER stackBarriers[8];
        D3D12_RESOURCE_BARRIER* b = numBarriers <= 8
            ? stackBarriers : new (std::nothrow) D3D12_RESOURCE_BARRIER[numBarriers];
        if (!b) {   // out of memory: forward untranslated rather than drop the barrier
            m_pc->ResourceBarrier(numBarriers, pBarriers);
            return;
        }
        for (UINT i = 0; i < numBarriers; i++) {
            b[i] = pBarriers[i];
            if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
            D3D12_RESOURCE_DESC d = {};
            ID3D12Resource* res = b[i].Transition.pResource;
            if (res) res->GetDesc(&d);
            const UINT before = (UINT)b[i].Transition.StateBefore;
            const UINT after = (UINT)b[i].Transition.StateAfter;
            b[i].Transition.StateBefore = (D3D12_RESOURCE_STATES)console_state_to_host(&d, before);
            b[i].Transition.StateAfter = (D3D12_RESOURCE_STATES)console_state_to_host(&d, after);
            if (before != (UINT)b[i].Transition.StateBefore || after != (UINT)b[i].Transition.StateAfter)
                wlog("gfxlist ResourceBarrier: console PRESENT(0x100000) rewritten 0x%x -> 0x%x",
                     before, after);
        }
        m_pc->ResourceBarrier(numBarriers, b);
        if (b != stackBarriers) delete[] b;
    }

    // Hand-written for the same reason as the device's interception points: this is
    // where the frame's last recorded call shows up, and a silent forward leaves a
    // failing Close() with no trace. Console slot 9 is this method.
    HRESULT STDMETHODCALLTYPE Close() override {
        HRESULT hr = m_pc ? m_pc->Close() : E_POINTER;
        wlog("gfxlist Close() this=%p -> 0x%08lx (pc list %p)", (void*)this, (unsigned long)hr,
             (void*)m_pc);
        return hr;
    }

    // The title must get the *wrapper* device back, or it loses interception on
    // its next CreateCommandList.
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override {
        if (!ppvDevice) return E_POINTER;
        if (m_device) return m_device->QueryInterface(riid, ppvDevice);
        *ppvDevice = nullptr;
        return E_NOINTERFACE;
    }

    // ---- console extensions: graphics list ---------------------------------
    // Header signature: (DepthBias, DepthBiasClamp, SlopeScaledDepthBias,
    // DepthClipEnable). The clip-enable argument was missing from the earlier
    // inferred form.
    void STDMETHODCALLTYPE RSSetDepthBiasX(INT DepthBias, FLOAT DepthBiasClamp,
                                           FLOAT SlopeScaledDepthBias,
                                           BOOL DepthClipEnable) override {
        // No PC forward exists: D3D12 moved depth bias into the PSO
        // (D3D12_RASTERIZER_DESC::DepthBias/DepthBiasClamp/SlopeScaledDepthBias),
        // so unlike D3D11 there is no rasterizer bias command-list state to set.
        // Recorded with values so a future PSO-patching pass can honour it.
        wlog("RSSetDepthBiasX(%d, %f, %f, clip=%d) -> recorded only (PC depth bias lives in the PSO)",
             DepthBias, DepthBiasClamp, SlopeScaledDepthBias, DepthClipEnable ? 1 : 0);
    }

    void STDMETHODCALLTYPE FillMemoryWithPattern(ID3D12Resource* pResource, UINT64 Offset,
                                                 UINT64 SizeBytes, UINT Pattern) override {
        // The pattern is one 32-bit value repeated, so a size that is not a
        // multiple of 4 would need a partial write of the pattern. The console
        // does not define one; refusing is the only answer that cannot be wrong.
        if ((SizeBytes & 3ull) != 0) {
            wlog("FillMemoryWithPattern: SizeBytes %llu is not a multiple of 4 -> refused "
                 "(a 32-bit pattern cannot be written to a partial word)",
                 (unsigned long long)SizeBytes);
            return;
        }
        record_uniform_fill(pResource, Offset, SizeBytes, Pattern, "FillMemoryWithPattern");
    }

    void STDMETHODCALLTYPE OMSetSampleMaskX(UINT SampleMask) override {
        // PC sample mask is a PSO field (D3D12_BLEND_DESC::SampleMask), not
        // dynamic command-list state, so it cannot be forwarded. Recorded.
        wlog("OMSetSampleMaskX(0x%x) -> recorded only (PC sample mask is a PSO field)", SampleMask);
    }

    void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT Front, UINT Back) override {
        m_backStencilRef = Back;
        wlog("OMSetFrontAndBackStencilRef(front=%u, back=%u) -> front forwarded, back recorded "
             "(PC exposes only the front reference)", Front, Back);
        if (m_pc) m_pc->OMSetStencilRef(Front);
    }

    // ---- every remaining console slot, in ABI order ------------------------
    // Generated from console_slots.json. The five names this list shares with
    // the DMA interface below are emitted once: a single override satisfies
    // both declarations.
#include "gen_id3d12graphicscommandlistx_impl.inc"
#include "gen_id3d12consdmacommandlist_impl.inc"

    // ---- console extensions: DMA list --------------------------------------
    void STDMETHODCALLTYPE FillRawBuffer(ID3D12Resource* pResource, UINT64 Offset,
                                         UINT64 SizeBytes, UINT Value) override {
        // Enforce the UMD's own rule first, so a malformed call is rejected the
        // way the console rejects it: "ID3D12ConsDmaCommandList::FillRawBuffer -
        // SizeBytes must be DWORD aligned."
        if ((SizeBytes & 3ull) != 0) {
            wlog("FillRawBuffer: SizeBytes %llu is not DWORD aligned -> rejected (matches UMD)",
                 (unsigned long long)SizeBytes);
            return;
        }
        record_uniform_fill(pResource, Offset, SizeBytes, Value, "FillRawBuffer");
    }
};

// --------------------------------------------------------------------------
// Command queue wrapper
//
// Why it exists: ID3D12CommandQueue::ExecuteCommandLists only accepts objects the
// runtime itself created. A wrapper list is not one of its objects -- the PC
// runtime downcasts the pointer to its own vtable and asserts (measured under
// vkd3d: "unsafe_impl_from_ID3D12CommandList Failed assertion"). So the queue is
// where a wrapper list is swapped back for the PC list behind it. Without this a
// console list can be created, filled and closed -- and never executed, which
// made every command-list work in this layer unobservable.
// --------------------------------------------------------------------------
// The console queue order is generated, not assumed: docs/console-command-queue.tsv
// is flattened from the header's own function table, and Signal lands at absolute
// slot 16, PresentX at 32 (measured twice: the header table and a live sample's call).
// Assuming the PC order instead shifted every call by two and killed WaitForGpu.
#include "gen_queue_vtable.inc"

// PresentX is the console's scanout: the app hands over its render targets and
// the compositor shows them. There is no scanout here, so this reads the plane
// back and blits it into the process's window. Declared ahead of the table so
// the generated hole for console slot 29 can point at it.
// The console's scanout is the HDR backbuffer, R10G10B10A2. GDI only takes 8-bit
// channels, so the readback is converted to BGRX first: blitting the raw words shows
// the 10-bit fields as garbage channels (which reads as a flat, near-black frame).
static bool readback_to_bgrx(UINT fmt, const void* src, UINT w, UINT h, unsigned char* dst) {
    if (fmt != DXGI_FORMAT_R10G10B10A2_UNORM) return false;
    const UINT* s = static_cast<const UINT*>(src);
    for (UINT i = 0; i < w * h; i++) {
        const UINT v = s[i];
        dst[i * 4 + 0] = (unsigned char)(((v >> 20) & 0x3FFu) >> 2);   // B
        dst[i * 4 + 1] = (unsigned char)(((v >> 10) & 0x3FFu) >> 2);   // G
        dst[i * 4 + 2] = (unsigned char)((v & 0x3FFu) >> 2);           // R
        dst[i * 4 + 3] = 255;
    }
    return true;
}

// SCARAB_DUMP_FRAMES=<n>: write the first n scanned-out frames as binary PPM. The
// pixels this layer presents are otherwise only visible on the screen, and a Wayland
// session refuses root-window captures, so the dump is the evidence.
static void dump_frame_ppm(const void* bgrx, UINT w, UINT h) {
    static int budget = -1;
    static int seq = 0;
    if (budget < 0) {
        const char* env = getenv("SCARAB_DUMP_FRAMES");
        budget = env ? atoi(env) : 0;
    }
    if (budget <= 0) return;
    budget--;
    char path[64];
    snprintf(path, sizeof(path), "scarab-frame-%d.ppm", ++seq);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    const unsigned char* s = static_cast<const unsigned char*>(bgrx);
    for (UINT i = 0; i < w * h; i++) {
        const unsigned char rgb[3] = {s[i * 4 + 2], s[i * 4 + 1], s[i * 4 + 0]};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    wlog("PresentX: wrote %s (%ux%u)", path, w, h);
}

static HRESULT STDMETHODCALLTYPE queue_presentx(void* self, UINT planeCount,
                                                const void* planes, const void* params);

static void** console_queue_vtable(void** own) {
    static void** table = nullptr;
    if (table) return table;
    const unsigned total = kQueueConsoleSlots + 3;
    auto** t = new (std::nothrow) void*[total];
    if (!t) return own;   // out of memory: keep the PC order rather than crash
    // Same as the device table: the console queue function table omits the
    // IUnknown trio, so console index i is absolute slot i + 3.
    for (unsigned i = 0; i < 3; i++) t[i] = own[i];
    const unsigned ownLen = own_vtable_length(own);
    for (unsigned i = 0; i < kQueueConsoleSlots; i++) {
        const unsigned short to = kQueueConsoleToOwn[i];
        if (to != kQueueHole && to >= ownLen)
            wlog("queue table: console slot %u maps to own[%u] past the class (len %u)", i, to,
                 ownLen);
        void* f = (to == kQueueHole || to >= ownLen) ? const_cast<void*>(kQueueHoles[i]) : own[to];
        // A hole whose thunk is missing still must not become a null slot.
        t[i + 3] = is_code(f) ? f : const_cast<void*>(kQueueHoles[i]);
    }
    for (unsigned i = total; i < kQueueOwnSlots; i++) t[i - 1] = own[i - 1];
    if (getenv("SCARAB_NO_PRESENTX") == nullptr)
        t[29 + 3] = const_cast<void*>(reinterpret_cast<const void*>(&queue_presentx));
    table = t;
    return t;
}

struct QueueWrapper : public ID3D12CommandQueue, public IScarabPcObject {
    ID3D12CommandQueue* m_pc;
    LONG m_ref;

    explicit QueueWrapper(ID3D12CommandQueue* pc) : m_pc(pc), m_ref(1) {
        // SCARAB_NO_QUEUE_TABLE=1 keeps the class order, to tell a bad
        // permutation apart from a bad forward.
        char flag[8] = {};
        const bool keepOwn = GetEnvironmentVariableA("SCARAB_NO_QUEUE_TABLE", flag, sizeof(flag)) != 0;
        auto*** self = reinterpret_cast<void***>(this);
        void** own = *self;
        if (!keepOwn) *self = console_queue_vtable(own);
        wlog("queue obj %p table %p own %p%s", (void*)this, (void*)*self, (void*)own,
             keepOwn ? " (class order)" : "");
    }
    virtual ~QueueWrapper() {}

    ID3D12CommandQueue* pc() const { return m_pc; }   // for the present blit
    // The queue's table is the console's, so a PC-order caller cannot reach the
    // queue's own methods through it (PC Signal is slot 14; the console keeps
    // InsertGpuMarker there). This is the door for the PC side.
    void* STDMETHODCALLTYPE ScarabPcObject() override { return m_pc; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        static const IID* const kIids[] = {
            &IID_IUnknown, &IID_ID3D12Object, &IID_ID3D12DeviceChild,
            &IID_ID3D12Pageable, &IID_ID3D12CommandQueue,
        };
        for (auto* iid : kIids)
            if (eq(riid, *iid)) {
                *ppv = static_cast<ID3D12CommandQueue*>(this);
                AddRef();
                audit_qi("queue", riid, S_OK);
                return S_OK;
            }
        if (eq(riid, IID_IScarabPcObject)) {
            *ppv = static_cast<IScarabPcObject*>(this);
            AddRef();
            return S_OK;
        }
        if (m_pc) {
            HRESULT hr = m_pc->QueryInterface(riid, ppv);
            audit_qi("queue", riid, hr);
            if (SUCCEEDED(hr))
                wlog("QI queue: UNKNOWN IID %08lx-%04x served unwrapped by the PC object",
                     riid.Data1, riid.Data2);
            return hr;
        }
        audit_qi("queue", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) { if (m_pc) m_pc->Release(); delete this; }
        return (ULONG)r;
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override {
        if (!ppvDevice) return E_POINTER;
        *ppvDevice = nullptr;
        if (m_pc) return m_pc->GetDevice(riid, ppvDevice);
        return E_NOINTERFACE;
    }

    // The point of the wrapper: replace every list we own with the PC object it
    // forwards to, and pass anything else through untouched (a title may hold a
    // plain PC list it created itself).
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT NumCommandLists,
                                               ID3D12CommandList* const* ppCommandLists) override {
        wlog("queue ExecuteCommandLists(%u) first=%p", NumCommandLists,
             NumCommandLists ? (void*)ppCommandLists[0] : nullptr);
        if (!m_pc) {
            wlog("ExecuteCommandLists(%u) with no PC queue -> refused", NumCommandLists);
            return;
        }
        if (NumCommandLists == 0) {
            m_pc->ExecuteCommandLists(0, ppCommandLists);
            return;
        }
        if (!ppCommandLists) {
            wlog("ExecuteCommandLists(%u): null array -> refused", NumCommandLists);
            return;
        }

        ID3D12CommandList* onStack[32];
        ID3D12CommandList** lists = onStack;
        if (NumCommandLists > 32) {
            lists = new (std::nothrow) ID3D12CommandList*[NumCommandLists];
            if (!lists) {
                wlog("ExecuteCommandLists(%u): out of memory unwrapping -> refused",
                     NumCommandLists);
                return;
            }
        }

        UINT swapped = 0;
        for (UINT i = 0; i < NumCommandLists; i++) {
            ID3D12CommandList* l = ppCommandLists[i];
            lists[i] = l;
            if (!l) continue;
            IScarabPcObject* u = nullptr;
            if (SUCCEEDED(l->QueryInterface(IID_IScarabPcObject, (void**)&u)) && u) {
                void* pc = u->ScarabPcObject();
                u->Release();
                if (pc) {
                    lists[i] = static_cast<ID3D12CommandList*>(pc);
                    swapped++;
                }
            }
        }

        m_pc->ExecuteCommandLists(NumCommandLists, lists);
        if (swapped)
            wlog("ExecuteCommandLists(%u) -> %u wrapper list(s) replaced by their PC list",
                 NumCommandLists, swapped);
        if (lists != onStack) delete[] lists;
    }

    // ---- generated ABI-exact forwarding (ID3D12CommandQueue) -----------------
#include "gen_queue.inc"
};

// --------------------------------------------------------------------------
// Device wrapper
// --------------------------------------------------------------------------
// --------------------------------------------------------------------------
// Console vtable order
// --------------------------------------------------------------------------
// The console declares its 39 extension methods at absolute 44 -- between
// ID3D12Device's own methods and the thirteen that ID3D12Device1..4 add -- while
// the PC header puts Device1..4 at 44 and can only append extensions after them.
// Inheriting ID3D12Device4 therefore cannot put the extensions where a console
// title looks for them (docs/console-vtable-layout.md has the evidence).
//
// So the object owns a permuted *copy* of its own vtable: the same functions,
// reached at the console's positions. Nothing is re-implemented and no signature
// is restated; only the order changes.
//
//   console 0..43   -> own 0..43    (IUnknown, Object, ID3D12Device)
//   console 44..82  -> own 57..95   (the 39 extensions)
//   console 83..95  -> own 44..56   (ID3D12Device1..4 additions)
//   console 96..    -> own 96..     (the destructor slots, left where they are)
static void** g_device_own_vtable = nullptr;

// 96 interface slots + the class's two destructor entries.
#include "gen_device_vtable.inc"

static constexpr unsigned CONSOLE_DEVICE_SLOTS = 123;   // 3 + 117 + a tail

static void** console_device_vtable(void** own) {
    static void** table = nullptr;
    if (table) return table;
    auto** t = new (std::nothrow) void*[CONSOLE_DEVICE_SLOTS];
    if (!t) return own;   // out of memory: keep the PC order rather than crash
    // The console's device function table is generated from the header
    // (docs/console-device.tsv, tools/gen_vtable_order.py --spec device) and
    // omits the IUnknown trio, so console index i is absolute slot i + 3. The
    // table is 117 entries long: 78 of them land on methods this class has, and
    // the rest are refusal thunks that name the slot.
    for (unsigned i = 0; i < 3; i++) t[i] = own[i];
    const unsigned ownLen = own_vtable_length(own);
    for (unsigned i = 0; i < kDeviceConsoleSlots; i++) {
        const unsigned short to = kDeviceConsoleToOwn[i];
        // Past the class's own vtable there is no method to call: the console
        // declares more device methods than this class implements, and this
        // table said own[117] for a class that ends at own[97].
        const bool outOfRange = (to != kDeviceHole && to >= ownLen);
        void* f = (to == kDeviceHole || outOfRange) ? const_cast<void*>(kDeviceHoles[i]) : own[to];
        t[i + 3] = is_code(f) ? f : const_cast<void*>(kDeviceHoles[i]);
    }
    // Entries past the console table are the class's own (destructor thunks):
    // `delete this` reaches them at their own indices, so they stay put.
    for (unsigned i = 3 + kDeviceConsoleSlots; i < CONSOLE_DEVICE_SLOTS; i++) t[i] = own[i];
    g_device_own_vtable = own;
    table = t;
    return t;
}


// PresentX: console scanout, served here as a readback plus a GDI blit.
//
// PlaneCount == 0 is the console's "blank the screen" step: there is nothing to
// scan out, so it is a no-op that succeeds rather than a refusal -- refusing it
// failed every sample at its first frame setup.
// Diagnostics write one line about the first candidate window and stop: the lookup
// runs on every present, so per-call logging would be the whole log.
static bool g_presentWindowLogged = false;

static HWND find_process_window() {
    struct Ctx { DWORD pid; HWND found; int seen; int mine; };
    Ctx ctx{ GetCurrentProcessId(), nullptr, 0, 0 };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        Ctx* c = reinterpret_cast<Ctx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        c->seen++;
        if (pid != c->pid) return TRUE;
        c->mine++;
        // One line per window of this process, once: the present path needs *some*
        // window to blit into and this is where that decision is made.
        if (g_presentWindowLogged) return TRUE;
        g_presentWindowLogged = true;
        {
            RECT r = {};
            GetWindowRect(h, &r);
            char title[64] = {};
            GetWindowTextA(h, title, sizeof(title) - 1);
            wlog("present window candidate %p visible=%d owner=%p rect=%ld,%ld %ldx%ld title='%s'",
                 (void*)h, (int)IsWindowVisible(h), (void*)GetWindow(h, GW_OWNER),
                 r.left, r.top, r.right - r.left, r.bottom - r.top, title);
        }
        if (!IsWindowVisible(h)) return TRUE;
        if (GetWindow(h, GW_OWNER)) return TRUE;   // top-level only
        c->found = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.found) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            wlog("present window lookup: %d top-level windows, %d of them this process, none usable",
                 ctx.seen, ctx.mine);
        }
    }
    return ctx.found;
}

static HRESULT STDMETHODCALLTYPE queue_presentx(void* self, UINT planeCount,
                                                const void* planesV, const void* params) {
    (void)params;
    if (!planeCount || !planesV) {
        wlog("PresentX(planes=0) -> blank step: nothing to scan out on this host");
        return S_OK;
    }
    // D3D12XBOX_PRESENT_PLANE_PARAMETERS (gen9/d3d12_xs.h): Token, ResourceCount,
    // ppResources, ... ppResources is a pointer, so it sits at +0x10 and not at
    // Token+UINT (+0x0c): reading it unaligned picked up padding and handed this path
    // a 0xffffffffffffffff resource. Named with asserted offsets for that reason.
    struct ConsolePresentPlane {
        UINT64 Token;
        UINT ResourceCount;
        UINT Pad;
        ID3D12Resource* const* ppResources;
    };
    static_assert(__builtin_offsetof(ConsolePresentPlane, ppResources) == 0x10,
                  "console present-plane ppResources must sit at +0x10");
    const ConsolePresentPlane* plane = static_cast<const ConsolePresentPlane*>(planesV);
    UINT resourceCount = plane->ResourceCount;
    ID3D12Resource* const* resources = plane->ppResources;
    if (!resourceCount || !resources || !resources[0]) {
        wlog("PresentX(planes=%u) -> plane 0 has no resource", planeCount);
        return E_INVALIDARG;
    }
    ID3D12Resource* rt = resources[0];
    HWND hwnd = find_process_window();
    if (!hwnd) { wlog("PresentX: no visible top-level window for this process"); return S_OK; }

    ID3D12Device* dev = nullptr;
    rt->GetDevice(IID_ID3D12Device, (void**)&dev);
    if (!dev) return E_FAIL;

    D3D12_RESOURCE_DESC rd = {};
    rt->GetDesc(&rd);
    D3D12_RESOURCE_DESC bd = rd;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = rd.Width * rd.Height * 4;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc = {1, 0};
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    ID3D12Resource* rb = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_ID3D12Resource, (void**)&rb))) {
        dev->Release();
        wlog("PresentX: readback buffer allocation failed");
        return S_OK;
    }

    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;
    HRESULT hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void**)&alloc);
    if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                   IID_ID3D12GraphicsCommandList, (void**)&list);
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void**)&fence);
    if (SUCCEEDED(hr)) { ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); hr = ev ? S_OK : E_FAIL; }

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    // The state the host believes the resource is in is the *translated* one (see
    // console_state_to_host): the app left it in console-PRESENT, which this layer
    // rewrote to RENDER_TARGET. Naming PC PRESENT here instead describes a state the
    // host never recorded, and the copy is then rejected.
    const D3D12_RESOURCE_STATES hostPresent =
        (D3D12_RESOURCE_STATES)console_state_to_host(&rd, 0x100000u);
    b.Transition.StateBefore = hostPresent;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (SUCCEEDED(hr)) {
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        src.pResource = rt;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = rb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = rd.Format;
        dst.PlacedFootprint.Footprint.Width = (UINT)rd.Width;
        dst.PlacedFootprint.Footprint.Height = (UINT)rd.Height;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = (UINT)(rd.Width * 4);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = hostPresent;
        list->ResourceBarrier(1, &b);
        hr = list->Close();
    }

    ID3D12CommandQueue* q = self ? reinterpret_cast<QueueWrapper*>(self)->pc() : nullptr;
    if (SUCCEEDED(hr) && q) {
        ID3D12CommandList* lists[] = { list };
        q->ExecuteCommandLists(1, lists);
        if (SUCCEEDED(q->Signal(fence, 1)) &&
            SUCCEEDED(fence->SetEventOnCompletion(1, ev)) &&
            WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0) {
            void* mapped = nullptr;
            D3D12_RANGE read{0, (SIZE_T)(rd.Width * rd.Height * 4)};
            if (SUCCEEDED(rb->Map(0, &read, &mapped)) && mapped) {
                const size_t need = (size_t)rd.Width * rd.Height * 4;
                static unsigned char* converted = nullptr;
                static size_t convertedSize = 0;
                if (convertedSize < need) {
                    free(converted);
                    converted = static_cast<unsigned char*>(malloc(need));
                    convertedSize = converted ? need : 0;
                }
                const void* pixels = mapped;
                if (converted && readback_to_bgrx(rd.Format, mapped, (UINT)rd.Width,
                                                  (UINT)rd.Height, converted))
                    pixels = converted;

                BITMAPINFO bi = {};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = (LONG)rd.Width;
                bi.bmiHeader.biHeight = -(LONG)rd.Height;   // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                HDC dc = GetDC(hwnd);
                if (dc) {
                    StretchDIBits(dc, 0, 0, (int)rd.Width, (int)rd.Height, 0, 0, (int)rd.Width,
                                  (int)rd.Height, pixels, &bi, DIB_RGB_COLORS, SRCCOPY);
                    ReleaseDC(hwnd, dc);
                }
                dump_frame_ppm(pixels, (UINT)rd.Width, (UINT)rd.Height);
                D3D12_RANGE none{0, 0};
                rb->Unmap(0, &none);
            }
        }
    }
    if (list) list->Release();
    if (alloc) alloc->Release();
    if (fence) fence->Release();
    if (ev) CloseHandle(ev);
    rb->Release();
    dev->Release();
    return S_OK;
}

// --------------------------------------------------------------------------
// Descriptor heaps need wrapping for the same reason command lists do: the two
// sides disagree about a calling convention.
//
// The console returns D3D12_CPU/GPU_DESCRIPTOR_HANDLE **by value**:
//   d3d12_xs.h:  D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart()
// The PC runtime this layer talks to was built from a header that returns them
// through an out-parameter (the non-MSVC branch, which a mingw-built
// vkd3d-proton takes). A console caller leaves rdx holding whatever it had, and
// the callee writes the handle through it -- a write fault into the caller's own
// image. That is exactly where a GDKX sample died.
//
// So the heap handed to a console caller gets a table whose two handle accessors
// are by-value, computed here from the out-parameter form.
// --------------------------------------------------------------------------
struct DescriptorHeapWrapper;

static UINT64 console_heap_cpu_handle(void* self);
static UINT64 console_heap_gpu_handle(void* self);
static HRESULT STDMETHODCALLTYPE heap_slot_refusal(void*) { return E_NOTIMPL; }

static void** console_heap_vtable(void** own) {
    static void** table = nullptr;
    if (table) return table;
    const unsigned kSlots = 16;   // console slots 0..15; nothing uses 11+ yet
    auto** t = new (std::nothrow) void*[kSlots];
    if (!t) return own;
    const unsigned ownLen = own_vtable_length(own);
    for (unsigned i = 0; i < kSlots; i++)
        t[i] = (i < ownLen) ? own[i]
                            : const_cast<void*>(reinterpret_cast<const void*>(&heap_slot_refusal));
    // console slots 9 and 10 differ in convention, not in meaning
    t[9] = const_cast<void*>(reinterpret_cast<const void*>(&console_heap_cpu_handle));
    t[10] = const_cast<void*>(reinterpret_cast<const void*>(&console_heap_gpu_handle));
    table = t;
    return t;
}

struct DescriptorHeapWrapper : public ID3D12DescriptorHeap {
    ID3D12DescriptorHeap* m_pc;
    LONG m_ref;

    explicit DescriptorHeapWrapper(ID3D12DescriptorHeap* pc) : m_pc(pc), m_ref(1) {
        auto*** self = reinterpret_cast<void***>(this);
        *self = console_heap_vtable(*self);
        wlog("descriptor heap %p wrapped for the console ABI (PC heap %p)", (void*)this, (void*)pc);
    }

    // The PC-ABI accessors: the console-side by-value thunks call them through
    // this object, and the class's own table keeps them at their slots.
    D3D12_CPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart(
        D3D12_CPU_DESCRIPTOR_HANDLE* out) override {
        if (out && m_pc) m_pc->GetCPUDescriptorHandleForHeapStart(out);
        return out;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart(
        D3D12_GPU_DESCRIPTOR_HANDLE* out) override {
        if (out && m_pc) m_pc->GetGPUDescriptorHandleForHeapStart(out);
        return out;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        static const IID* const kIids[] = {&IID_IUnknown, &IID_ID3D12Object, &IID_ID3D12DeviceChild,
                                           &IID_ID3D12Pageable, &IID_ID3D12DescriptorHeap};
        for (auto* iid : kIids)
            if (eq(riid, *iid)) {
                *ppv = static_cast<ID3D12DescriptorHeap*>(this);
                AddRef();
                return S_OK;
            }
        if (m_pc) return m_pc->QueryInterface(riid, ppv);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) { if (m_pc) m_pc->Release(); delete this; }
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* n, void* d) override {
        return m_pc ? m_pc->GetPrivateData(g, n, d) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT n, const void* d) override {
        return m_pc ? m_pc->SetPrivateData(g, n, d) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override {
        return m_pc ? m_pc->SetPrivateDataInterface(g, d) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override { return m_pc ? m_pc->SetName(n) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppv) override {
        return m_pc ? m_pc->GetDevice(riid, ppv) : E_FAIL;
    }
    D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE GetDesc(D3D12_DESCRIPTOR_HEAP_DESC* d) override {
        if (d && m_pc) m_pc->GetDesc(d);
        return d;
    }
};

// The by-value side of the two accessors: a console caller reads the handle from
// the return register, so it is materialised here and returned.
static UINT64 console_heap_cpu_handle(void* self) {
    if (!self) return 0;
    // Straight to the PC heap: going through this object's virtual accessor
    // would re-enter this thunk (the table replaced that slot).
    auto* w = reinterpret_cast<DescriptorHeapWrapper*>(self);
    D3D12_CPU_DESCRIPTOR_HANDLE h = {};
    if (w->m_pc) w->m_pc->GetCPUDescriptorHandleForHeapStart(&h);
    return h.ptr;
}
static UINT64 console_heap_gpu_handle(void* self) {
    if (!self) return 0;
    auto* w = reinterpret_cast<DescriptorHeapWrapper*>(self);
    D3D12_GPU_DESCRIPTOR_HANDLE h = {};
    if (w->m_pc) w->m_pc->GetGPUDescriptorHandleForHeapStart(&h);
    return h.ptr;
}

struct DeviceWrapper : public ID3D12DeviceX {
    ID3D12Device4* m_pc;
    LONG m_ref;
    UINT m_frameInterval;
    // A console-compiled caller decides per call whether to inline the console's
    // own device code or to call out of line, by reading the byte at +0x18
    // (ID3D12Device::m_OutOfLineFlags). Non-zero means "call through the vtable",
    // which is the only path this wrapper can serve. The byte must therefore be
    // 0x18 from the object start and non-zero from construction.
    UINT32 m_consoleOutOfLineFlags;
    UINT m_frameIntervalFlags;

    explicit DeviceWrapper(ID3D12Device4* pc)
        : m_pc(pc), m_ref(1), m_frameInterval(0), m_consoleOutOfLineFlags(1),
          m_frameIntervalFlags(0) {
        // Install the console order last: everything above is base-class
        // construction, and the vptr is final once this body runs.
        auto*** self = reinterpret_cast<void***>(this);
        *self = console_device_vtable(*self);
    }
    virtual ~DeviceWrapper() {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        for (auto* iid : kDevicePcIids)
            if (eq(riid, *iid)) {
                *ppv = static_cast<ID3D12Device4*>(this);
                AddRef(); audit_qi("device", riid, S_OK);
                return S_OK;
            }
        // The console device answers DXGI; the PC one here does not, and a
        // console title needs IDXGIDevice1 only to reach the display object it
        // passes to SetFrameIntervalX.
        if (eq(riid, IID_IDXGIDevice) || eq(riid, IID_IDXGIDevice1) ||
            eq(riid, IID_IDXGIDevice2)) {
            auto* stub = new (std::nothrow) StubDxgiDevice();
            if (!stub) return E_OUTOFMEMORY;
            HRESULT hr = stub->QueryInterface(riid, ppv);
            stub->Release();
            wlog("QI device: DXGI device served by the stub (console display model) -> 0x%08lx",
                 (unsigned long)hr);
            audit_qi("device", riid, hr);
            return hr;
        }
        if (m_pc) {
            HRESULT hr = m_pc->QueryInterface(riid, ppv);
            audit_qi("device", riid, hr);
            if (SUCCEEDED(hr))
                wlog("QI device: UNKNOWN IID %08lx-%04x served unwrapped by the PC object",
                     riid.Data1, riid.Data2);
            return hr;
        }
        audit_qi("device", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) { if (m_pc) m_pc->Release(); delete this; }
        return (ULONG)r;
    }

    // Hand-written (removed from the generated set in tools/gen_wrappers.py):
    // a console caller must get a heap whose handle accessors are by value.
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                    REFIID riid, void** out) override {
        if (!m_pc || !out) return E_POINTER;
        *out = nullptr;
        ID3D12DescriptorHeap* pcHeap = nullptr;
        HRESULT hr = m_pc->CreateDescriptorHeap(desc, IID_ID3D12DescriptorHeap, (void**)&pcHeap);
        if (FAILED(hr) || !pcHeap) return hr;
        auto* w = new (std::nothrow) DescriptorHeapWrapper(pcHeap);
        if (!w) { pcHeap->Release(); return E_OUTOFMEMORY; }
        hr = w->QueryInterface(riid, out);
        w->Release();   // the QI reference is the caller's
        return hr;
    }

    // Hand-written (removed from the generated set in tools/gen_wrappers.py):
    // the console marks scanout resources D3D12_HEAP_FLAG_ALLOW_DISPLAY and the
    // host rejects it on a default heap -- there is no console scanout here, so
    // the flag is dropped and the resource still gets made.
    // shortcut: CreateCommittedResource1 keeps the flag; wire it up if a title uses it.
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES* hp,
                                                      D3D12_HEAP_FLAGS flags,
                                                      const D3D12_RESOURCE_DESC* desc,
                                                      D3D12_RESOURCE_STATES state,
                                                      const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                      void** out) override {
        if (!m_pc) return E_FAIL;
        const bool scanout = (flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) != 0;
        if (scanout) {
            wlog("CreateCommittedResource: dropping D3D12_HEAP_FLAG_ALLOW_DISPLAY (console scanout)");
            flags = (D3D12_HEAP_FLAGS)((UINT)flags & ~(UINT)D3D12_HEAP_FLAG_ALLOW_DISPLAY);
            // The flag is what makes PRESENT legal on the console: it marks the
            // resource as something the compositor scans out. With the flag gone
            // the host rejects that initial state outright (measured: E_INVALIDARG
            // for any format), so the state is translated to the one the app will
            // actually put it in -- a render target if it can be rendered to.
            // The console's PRESENT is its own bit (d3d12_xs.h: 0x100000), not
            // the PC header's 0 -- comparing against the PC value silently never
            // matched and left the host rejecting the call.
            const UINT kConsPresent = 0x100000u;
            if ((UINT)state == kConsPresent) {
                state = (D3D12_RESOURCE_STATES)console_state_to_host(desc, (UINT)state);
                wlog("CreateCommittedResource: console PRESENT(0x%x) -> %s (no scanout here)",
                     kConsPresent, state == D3D12_RESOURCE_STATE_RENDER_TARGET ? "RENDER_TARGET"
                                                                              : "COMMON");
            }
        }
        HRESULT hr = m_pc->CreateCommittedResource(hp, flags, desc, state, clear, riid, out);
        wlog("CreateCommittedResource(heap=%d heapFlags=0x%x resFlags=0x%x fmt=%d %ux%u state=0x%x) -> 0x%08lx",
             hp ? (int)hp->Type : -1, (unsigned)flags, desc ? (unsigned)desc->Flags : 0xffffffff,
             desc ? (int)desc->Format : -1,
             desc ? (unsigned)desc->Width : 0, desc ? (unsigned)desc->Height : 0,
             (unsigned)state, (unsigned long)hr);
        return hr;
    }

    // Hand-written (removed from the generated set in tools/gen_wrappers.py):
    // this is where a queue enters the process, and the wrapper is the only
    // place that can unwrap a console list before submission.
    HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC* pDesc,
                                                 REFIID riid, void** ppCommandQueue) override {
        if (!ppCommandQueue) return E_POINTER;
        *ppCommandQueue = nullptr;
        if (!m_pc) return E_FAIL;

        ID3D12CommandQueue* pc = nullptr;
        HRESULT hr = m_pc->CreateCommandQueue(pDesc, IID_ID3D12CommandQueue, (void**)&pc);
        if (FAILED(hr) || !pc) {
            wlog("CreateCommandQueue: PC runtime refused (0x%08lx)", (unsigned long)hr);
            return hr;
        }
        QueueWrapper* w = new (std::nothrow) QueueWrapper(pc);
        if (!w) { pc->Release(); return E_OUTOFMEMORY; }
        hr = w->QueryInterface(riid, ppCommandQueue);
        w->Release();
        if (FAILED(hr)) pc->Release();
        wlog("CreateCommandQueue(type=%u) -> wrapper, riid %08lx -> 0x%08lx",
             pDesc ? (unsigned)pDesc->Type : 0u, riid.Data1, (unsigned long)hr);
        return hr;
    }

    // ---- generated ABI-exact forwarding (52 methods) -------------------------
#include "gen_device.inc"

    // ---- interception: CreateCommandListX (console creation path) ----------
    // The console declares its own creator, with a desc that carries the list
    // type and node mask. The generated vtable calls this instead of refusing.
    HRESULT STDMETHODCALLTYPE CreateCommandListX(const void* pDesc,
                                                 ID3D12CommandAllocator* pAllocator,
                                                 ID3D12PipelineState* pInitialState,
                                                 REFIID riid, void** ppCommandList) override {
        if (!pDesc) return E_INVALIDARG;
        const UINT type = *static_cast<const UINT*>(pDesc);
        const UINT nodeMask = *(static_cast<const UINT*>(pDesc) + 2);   // Type, Flags, NodeMask
        wlog("CreateCommandListX(type=%u nodeMask=%u) -> CreateCommandList", type, nodeMask);
        return CreateCommandList(nodeMask, static_cast<D3D12_COMMAND_LIST_TYPE>(type),
                                 pAllocator, pInitialState, riid, ppCommandList);
    }

    // ---- interception: CreateCommandList -----------------------------------
    // The UMD states the rule verbatim: "CreateCommandList: An riid of
    // __uuidof(ID3D12ConsDmaCommandList) is required for
    // D3D12CONS_COMMAND_LIST_TYPE_DMA." So this one method is where console
    // command lists enter the process, and it is the wrapper's main hook.
    HRESULT STDMETHODCALLTYPE CreateCommandList(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                ID3D12CommandAllocator* pCommandAllocator,
                                                ID3D12PipelineState* pInitialState,
                                                REFIID riid, void** ppCommandList) override {
        if (!ppCommandList) return E_POINTER;
        *ppCommandList = nullptr;

        const bool isDmaType = ((UINT)type == (UINT)D3D12CONS_COMMAND_LIST_TYPE_DMA);
        const bool isDmaIid  = eq(riid, IID_ID3D12ConsDmaCommandList);
        D3D12_COMMAND_LIST_TYPE pcType = type;

        if (isDmaType) {
            pcType = D3D12_COMMAND_LIST_TYPE_COPY;   // console DMA -> PC copy engine
            if (!isDmaIid)
                wlog("CreateCommandList: DMA list type without the DMA riid "
                     "(the console would reject this; continuing)");
        }
        wlog("CreateCommandList(nodeMask=%u, type=%u%s, alloc=%p, riid=%08lx-%04x) -> %s wrapper",
             nodeMask, (unsigned)type, isDmaType ? " [CONSOLE DMA]" : "", pCommandAllocator,
             riid.Data1, riid.Data2, isDmaIid ? "DMA" : "list");
        if (!m_pc) return E_FAIL;

        // Ask for the highest PC list version so titles needing only the base
        // interface still work if the PC runtime is older than our headers.
        ID3D12GraphicsCommandList6* pc = nullptr;
        bool viaCreate1 = true;
        HRESULT hr = m_pc->CreateCommandList1(nodeMask, pcType, D3D12_COMMAND_LIST_FLAG_NONE,
                                              IID_ID3D12GraphicsCommandList6, (void**)&pc);
        if (FAILED(hr) || !pc) {
            viaCreate1 = false;
            hr = m_pc->CreateCommandList(nodeMask, pcType, pCommandAllocator, pInitialState,
                                         IID_ID3D12GraphicsCommandList6, (void**)&pc);
        }
        if (FAILED(hr) || !pc) {
            wlog("CreateCommandList: PC runtime refused (0x%08lx)", (unsigned long)hr);
            return hr;
        }
        // CreateCommandList1 ignores the initial state, so re-apply it if the
        // caller supplied one.
        if (viaCreate1 && (pCommandAllocator || pInitialState))
            pc->Reset(pCommandAllocator, pInitialState);

        CommandListWrapper* w = new (std::nothrow) CommandListWrapper(pc, this, isDmaIid, m_pc);
        if (!w) { pc->Release(); return E_OUTOFMEMORY; }
        hr = w->QueryInterface(riid, ppCommandList);
        w->Release();
        return hr;
    }

    // ---- console device extensions -----------------------------------------
    // Signature from the console header: (pDesc, riid, ppCommandQueue). The
    // earlier two-extra-argument form was inferred from the UMD's message and was
    // wrong -- the header is the contract.
    HRESULT STDMETHODCALLTYPE CreateCommandQueueX(const void* pDesc, REFIID riid,
                                                 void** ppCommandQueue) override {
        // UMD: "shader-based command queues only support
        // D3D12_COMMAND_LIST_TYPE_COMPUTE." PC has no shader-based queue concept,
        // so this cannot be forwarded 1:1.
        wlog("CreateCommandQueueX(desc=%p, riid=%08lx) -> E_NOTIMPL "
             "(PC has no shader-based command queue)", pDesc, riid.Data1);
        if (ppCommandQueue) *ppCommandQueue = nullptr;
        return E_NOTIMPL;
    }

    // The console reports frame pipeline statistics through this call; a PC
    // runtime has no equivalent numbers. Reporting zeros with S_OK would be the
    // silent success AGENTS.md §4 forbids, so it refuses and says why.
    HRESULT STDMETHODCALLTYPE GetFrameStatisticsX(UINT64 Token, UINT TypeSet, UINT* pCount,
                                                  void* pStatistics) override {
        if (pCount) *pCount = 0;
        wlog("GetFrameStatisticsX(token=0x%llx, typeSet=0x%x) -> E_NOTIMPL "
             "(PC has no console frame-pipeline statistics)", (unsigned long long)Token, TypeSet);
        return E_NOTIMPL;
    }

    // Header signature: (Type, IntervalOffsetInMicroseconds, pAncillarySignalList,
    // Flags). The earlier two-argument form came from the UMD message, not the API.
    HRESULT STDMETHODCALLTYPE ScheduleFrameEventX(UINT Type, UINT IntervalOffsetInMicroseconds,
                                                  void* pAncillarySignalList, UINT Flags) override {
        wlog("ScheduleFrameEventX(type=%u, offsetUs=%u, list=%p, flags=0x%x) -> recorded "
             "(PC has no frame-event scheduler; a title waiting on it will not be woken)",
             Type, IntervalOffsetInMicroseconds, pAncillarySignalList, Flags);
        return S_OK;
    }

    // There is no frame-event scheduler here, so a wait would never return. The
    // honest PC equivalent is "the event has already happened": record it and
    // succeed, and hand back the null pipeline token the console uses for that.
    HRESULT STDMETHODCALLTYPE WaitFrameEventX(UINT Type, UINT TimeOutInMs, void* pAncillaryWaitList,
                                              UINT Flags, UINT64* pToken) override {
        wlog("WaitFrameEventX(type=%u, timeoutMs=%u, list=%p, flags=0x%x) -> recorded "
             "(no frame-event scheduler: reported as already signalled)", Type, TimeOutInMs,
             pAncillaryWaitList, Flags);
        if (pToken) *pToken = 0;
        return S_OK;
    }

    // Header signature: (pOutputSyncTarget, LengthInMicroseconds, PeriodInIntervals,
    // Flags). The console declares the first argument as IDXGIOutput*; it is
    // carried as void* because this translation unit does not include dxgi.h and
    // the pointer is opaque here -- same width, same ABI.
    HRESULT STDMETHODCALLTYPE SetFrameIntervalX(void* pOutputSyncTarget,
                                                UINT LengthInMicroseconds, UINT PeriodInIntervals,
                                                UINT Flags) override {
        m_frameInterval = LengthInMicroseconds; m_frameIntervalFlags = Flags;
        wlog("SetFrameIntervalX(output=%p, lengthUs=%u, period=%u, flags=0x%x) -> recorded "
             "(PC presentation timing is DXGI's)", pOutputSyncTarget, LengthInMicroseconds,
             PeriodInIntervals, Flags);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetDebugErrorFilterX(UINT ErrorIdentifier, UINT FilterFlags) override {
        // Mirror the UMD's validation so a title relying on the rejection behaves
        // identically here: "Invalid ErrorIdentifier 0x%X."
        if (ErrorIdentifier == 0 || ErrorIdentifier > 0xFFFF) {
            wlog("SetDebugErrorFilterX: invalid ErrorIdentifier 0x%X (matches UMD rejection)",
                 ErrorIdentifier);
            return E_INVALIDARG;
        }
        wlog("SetDebugErrorFilterX(0x%X, 0x%X) -> recorded", ErrorIdentifier, FilterFlags);
        return S_OK;
    }

    // ---- every remaining console slot, in ABI order ------------------------
    // Generated from console_slots.json: 33 device slots this layer does not
    // implement, each refusing by index.
#include "gen_id3d12devicex_impl.inc"
};

// --------------------------------------------------------------------------
// entry points for the bridge
// --------------------------------------------------------------------------
extern "C" HRESULT scarab_wrap_device(void* pcDevice, REFIID riid, void** ppv) {
    if (!pcDevice || !ppv) return E_POINTER;
    *ppv = nullptr;

    // NEVER blind-cast the PC device up to a version it may not implement.
    // A device created as ID3D12Device may be exactly that; treating it as
    // ID3D12Device4 would put methods past the end of its vtable, and any call
    // to one would jump into whatever bytes follow - an execute-access
    // violation, not a clean failure. Ask for the version we need instead.
    // (This bug was caught by bridge/tools/integration_test.cpp, which is the
    //  reason that test exists.)
    static const IID* const kVersions[] = {
        &IID_ID3D12Device4, &IID_ID3D12Device3, &IID_ID3D12Device2,
        &IID_ID3D12Device1, &IID_ID3D12Device,
    };
    ID3D12Device4* pc4 = nullptr;
    for (auto* iid : kVersions) {
        void* p = nullptr;
        HRESULT qhr = ((IUnknown*)pcDevice)->QueryInterface(*iid, &p);
        if (FAILED(qhr) || !p) continue;
        if (eq(*iid, IID_ID3D12Device4)) { pc4 = (ID3D12Device4*)p; break; }
        ((IUnknown*)p)->Release();
        wlog("scarab_wrap_device: PC device lacks ID3D12Device4 (has %08lx)", iid->Data1);
    }
    if (!pc4) {
        wlog("scarab_wrap_device: PC device does not implement ID3D12Device4; refusing to "
             "wrap. The device will go out unwrapped and console extension calls will not "
             "be served - which is the safe failure.");
        return E_NOINTERFACE;
    }

    static_assert(__builtin_offsetof(DeviceWrapper, m_consoleOutOfLineFlags) == 0x18,
                  "console ID3D12Device::m_OutOfLineFlags must sit at +0x18");
    DeviceWrapper* w = new (std::nothrow) DeviceWrapper(pc4);
    if (!w) return E_OUTOFMEMORY;
    HRESULT hr = w->QueryInterface(riid, ppv);
    w->Release();
    wlog("scarab_wrap_device(%p, %08lx) -> 0x%08lx", pcDevice, riid.Data1, (unsigned long)hr);
    return hr;
}

// --------------------------------------------------------------------------
// self-test: exercises the wrapper's own logic with no GPU and no device.
// A null PC object is passed on purpose: QI routing, refcounting, validation and
// unknown-slot logging must all behave without one.
// --------------------------------------------------------------------------
// A PC-compiled caller cannot reach the queue's own methods through the wrapper:
// the queue's table is the console's order, where the PC slot 14 (Signal) is the
// console's InsertGpuMarker. The layer's own PC-side work goes through the PC
// object (QueueWrapper::pc(), via IScarabPcObject); this exports that same door so
// a PC-compiled gate can submit-and-signal the way the layer does. Returns null if
// the object is not one of ours.
extern "C" void* scarab_wrap_pc_object(void* wrapper) {
    if (!wrapper) return nullptr;
    IScarabPcObject* u = nullptr;
    if (FAILED(static_cast<IUnknown*>(wrapper)->QueryInterface(IID_IScarabPcObject, (void**)&u)) || !u)
        return nullptr;
    void* pc = u->ScarabPcObject();
    u->Release();
    return pc;
}

extern "C" int scarab_wrapper_selftest(void) {
    int checks = 0, fails = 0;
    wlog("=== wrapper self-test ===");
    scarab_wrapper_set_qi_audit(1);

    DeviceWrapper* d = new DeviceWrapper(nullptr);
    void* pv = nullptr;

    // 1. every PC device IID must be served by the *wrapper*
    for (auto* iid : kDevicePcIids) {
        checks++;
        pv = nullptr;
        HRESULT hr = d->QueryInterface(*iid, &pv);
        if (hr != S_OK || pv != static_cast<ID3D12Device4*>(d)) {
            wlog("FAIL device QI for %08lx", iid->Data1); fails++;
        } else {
            d->Release();
        }
    }
    // 2. a device must NOT serve a command-list IID
    checks++;
    if (d->QueryInterface(IID_ID3D12ConsDmaCommandList, &pv) != E_NOINTERFACE) {
        wlog("FAIL device served a command-list IID"); fails++;
    }

    // 3. a DMA list must serve its proven console IID; a plain list must not
    checks++;
    CommandListWrapper* dm = new CommandListWrapper(nullptr, d, true);
    pv = nullptr;
    if (dm->QueryInterface(IID_ID3D12ConsDmaCommandList, &pv) != S_OK || !pv) {
        wlog("FAIL dma list QI for its own IID"); fails++;
    } else {
        dm->Release();
    }
    checks++;
    CommandListWrapper* gl = new CommandListWrapper(nullptr, d, false);
    if (gl->QueryInterface(IID_ID3D12ConsDmaCommandList, &pv) != E_NOINTERFACE) {
        wlog("FAIL plain list served the DMA IID"); fails++;
    }

    // 3b. the graphics list answers at the console's slots (62 for the first
    // extension, 106 for the last), not after the PC header's version block.
    checks++;
    {
        void** cvl = *reinterpret_cast<void***>(gl);
        if (!g_gfxlist_own_vtable || g_gfxlist_own_vtable[10] != cvl[10] ||
            g_gfxlist_own_vtable[80] != cvl[62] || g_gfxlist_own_vtable[124] != cvl[106]) {
            wlog("FAIL graphics-list permutation (extensions at 62..106)");
            fails++;
        } else {
            // The refusals themselves are asserted from the log by the ad-hoc
            // verifier: the console return type of the first extension
            // (CopyMemoryToMemoryX) is not HRESULT, so reading eax here would
            // assert a register the callee never set. 62 is CopyMemoryToMemoryX,
            // 131 is SyncTopOfPipeX (a slot the PC header has no method for).
            typedef void(STDMETHODCALLTYPE * FnVoid)(void*);
            reinterpret_cast<FnVoid>(cvl[62])(gl);
            reinterpret_cast<FnVoid>(cvl[131])(gl);
        }
    }
    gl->Release();

    // 4. the object answers at the console's positions, not the PC header's ----
    // The console declares its extension block at absolute 44 and puts the
    // ID3D12Device1..4 methods after it; the PC header does the opposite. These
    // checks call through the console slot indices a title uses.
    void** cv = *reinterpret_cast<void***>(d);
    checks++;
    if (!g_device_own_vtable || g_device_own_vtable[57] != cv[44] ||
        g_device_own_vtable[95] != cv[82] || g_device_own_vtable[44] != cv[83] ||
        g_device_own_vtable[56] != cv[95]) {
        wlog("FAIL console vtable permutation (extensions at 44..82, Device1..4 at 83..95)");
        fails++;
    }

    // slot 78 = SetFrameIntervalX(IDXGIOutput*, LengthInMicroseconds,
    //                             PeriodInIntervals, Flags)
    checks++;
    {
        typedef HRESULT(STDMETHODCALLTYPE * Fn)(void*, void*, UINT, UINT, UINT);
        if (reinterpret_cast<Fn>(cv[78])(d, nullptr, 2, 1, 0) != S_OK) {
            wlog("FAIL slot 78 is not SetFrameIntervalX"); fails++;
        }
    }
    // slot 81 = GetFrameStatisticsX(token, typeSet, count, stats). No PC frame
    // statistics exist, so the honest answer is a refusal, with the count zeroed.
    checks++;
    {
        typedef HRESULT(STDMETHODCALLTYPE * Fn)(void*, UINT64, UINT, UINT*, void*);
        UINT statCount = 7;
        if (reinterpret_cast<Fn>(cv[81])(d, 0, 0, &statCount, nullptr) != E_NOTIMPL ||
            statCount != 0) {
            wlog("FAIL slot 81 GetFrameStatisticsX should refuse and report zero"); fails++;
        }
    }
    // slot 69 = SetDebugErrorFilterX: the UMD rejects ErrorIdentifier 0.
    checks++;
    {
        typedef HRESULT(STDMETHODCALLTYPE * Fn)(void*, UINT, UINT);
        if (reinterpret_cast<Fn>(cv[69])(d, 0, 0) != E_INVALIDARG ||
            reinterpret_cast<Fn>(cv[69])(d, 1, 0) != S_OK) {
            wlog("FAIL slot 69 SetDebugErrorFilterX validation"); fails++;
        }
    }
    // slot 48 = CreateCommandQueueX(desc, riid, ppQueue): no shader-based queue
    // on a PC runtime, so it refuses -- at the console's index, not the class's.
    checks++;
    {
        typedef HRESULT(STDMETHODCALLTYPE * Fn)(void*, void*, REFIID, void**);
        if (reinterpret_cast<Fn>(cv[48])(d, nullptr, IID_ID3D12Device, &pv) != E_NOTIMPL) {
            wlog("FAIL slot 48 CreateCommandQueueX should refuse"); fails++;
        }
    }

    // 5. an unimplemented console slot refuses by index, not crash. Slot 44 is
    // CreatePlacedResourceX, the first extension; slot 82 is the last
    // (CreateCounterSetX).
    checks++;
    {
        typedef HRESULT(STDMETHODCALLTYPE * FnNullary)(void*);
        if (reinterpret_cast<FnNullary>(cv[44])(d) != E_NOTIMPL ||
            reinterpret_cast<FnNullary>(cv[82])(d) != E_NOTIMPL) {
            wlog("FAIL extension slots 44/82 should refuse by index"); fails++;
        }
    }

    // 6. console list methods must not touch a null PC and must honour UMD rules.
    // A DMA list: these calls (fills, stencil, depth bias) live on the DMA
    // interface, and a DMA object keeps the class order until it has a class of
    // its own (see the constructor).
    checks++;
    CommandListWrapper* l2 = new CommandListWrapper(nullptr, d, true);
    l2->OMSetFrontAndBackStencilRef(3, 5);      // front forwarded, back recorded
    l2->OMSetSampleMaskX(0xffffffff);           // recorded only
    l2->RSSetDepthBiasX(10, 1.0f, 2.0f, TRUE);  // recorded only
    l2->FillMemoryWithPattern(nullptr, 0, 16, 0xdeadbeef);
    l2->FillRawBuffer(nullptr, 0, 6, 0);        // 6 is not DWORD aligned -> rejected
    l2->FillRawBuffer(nullptr, 0, 8, 0);        // aligned, but no PC list -> refused, no crash
    // slots are void-returning, so reaching the next line is the assertion:
    // NopX is list slot 22 and must refuse quietly rather than jump anywhere.
    l2->NopX();
    l2->Release();

    d->Release();
    wlog("=== self-test done: %d checks, %d failures ===", checks, fails);
    printf("wrapper self-test: %d checks, %d failures\n", checks, fails);
    return fails;
}
