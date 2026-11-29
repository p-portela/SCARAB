// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// xgameruntime: the GDK system runtime the title loads by name.
//
// The title loads `xgameruntime.dll` with LOAD_LIBRARY_SEARCH_SYSTEM32 and then
// resolves the GDK bootstrap through GetProcAddress: QueryApiImpl,
// InitializeApiImpl(Ex/Ex2), XErrorReport and UninitializeApiImpl. Every GDK
// API the title calls reaches this shim through that indirection, so the
// families it asks QueryApiImpl for -- not this file -- are the real surface.
//
// The bootstrap exports succeed: this shim is the implementation and it is
// loaded. QueryApiImpl answers a family it does not implement with
// REGDB_E_CLASSNOTREG and names the GUID it was asked for: the honest answer,
// and the one that says what to implement next.

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

static void print_guid(const char* what, const GUID* g) {
    if (!g) return;
    printf("xgameruntime: %s {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n", what,
           static_cast<unsigned long>(g->Data1), g->Data2, g->Data3, g->Data4[0], g->Data4[1],
           g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    fflush(stdout);
}

extern "C" HRESULT InitializeApiImpl(uint64_t gdk, uint64_t os) {
    printf("xgameruntime: InitializeApiImpl(gdk=%llx os=%llx)\n", gdk, os);
    fflush(stdout);
    return S_OK;
}

extern "C" HRESULT InitializeApiImplEx(uint64_t gdk, uint64_t os, uint64_t flags) {
    printf("xgameruntime: InitializeApiImplEx(gdk=%llx os=%llx flags=%llx)\n", gdk, os, flags);
    fflush(stdout);
    return S_OK;
}

extern "C" HRESULT InitializeApiImplEx2(uint64_t gdk, uint64_t os, uint64_t flags, void* options) {
    printf("xgameruntime: InitializeApiImplEx2(gdk=%llx os=%llx flags=%llx options=%p)\n", gdk, os,
           flags, options);
    fflush(stdout);
    return S_OK;
}

extern "C" void UninitializeApiImpl(void) {}

// The GDK families the title queries (per its own QueryApiImpl calls and the
// xcl gdk_table GUIDs). Each family gets one object that answers QueryInterface
// for the family's main interface and refuses every method loudly: nothing it
// exposes is a fake, it does not claim behavior that is not implemented.
// shortcut: every slot refuses; the axes that matter (XAsync run/complete,
// XSystem queries) are the first to implement.
struct Method;   // recovered slot table entry; defined below

struct GdkObject {
    void** vtable;
    const char* name;
    GUID iid;
    volatile LONG refs;      // static objects: never reaches zero, never freed
    const Method* methods;   // recovered slot table, or null when unknown
    int n_methods;
    bool is_async;           // this family's slots are the XAsync/XTaskQueue set
    void* last_arg;          // first argument of the most recent call
};

static bool guid_eq(const GUID& a, const GUID& b) {
    return a.Data1 == b.Data1 && a.Data2 == b.Data2 && a.Data3 == b.Data3 &&
           a.Data4[0] == b.Data4[0] && a.Data4[1] == b.Data4[1] && a.Data4[2] == b.Data4[2] &&
           a.Data4[3] == b.Data4[3] && a.Data4[4] == b.Data4[4] && a.Data4[5] == b.Data4[5] &&
           a.Data4[6] == b.Data4[6] && a.Data4[7] == b.Data4[7];
}

// Every COM object must answer IID_IUnknown: middleware that validates by QI
// treats E_NOINTERFACE as "this object is not usable". The family's own
// interface and IUnknown both resolve to the same object.
static const GUID IID_IUNKNOWN_ = {0x00000000, 0x0000, 0x0000,
                                   {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

static ULONG gdk_addref(GdkObject* self);   // defined below

static HRESULT gdk_qi(GdkObject* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    if (!guid_eq(self->iid, *riid) && !guid_eq(IID_IUNKNOWN_, *riid)) return E_NOINTERFACE;
    *out = self;
    gdk_addref(self);   // a successful QueryInterface hands out a reference
    return S_OK;
}

// The family objects are static, so they are never destroyed and the count only
// has to behave: it moves on AddRef/Release, and never reaches zero, because
// reporting 0 would tell a caller the object it still holds is gone.
static ULONG gdk_addref(GdkObject* self) {
    ULONG n = static_cast<ULONG>(InterlockedIncrement(&self->refs));
    return n ? n : 1;
}

static ULONG gdk_release(GdkObject* self) {
    LONG n = InterlockedDecrement(&self->refs);
    if (n < 1) {
        InterlockedExchange(&self->refs, 1);
        return 1;
    }
    return static_cast<ULONG>(n);
}

// -------------------------------------------------------------------------
//  Family slot tables
// -------------------------------------------------------------------------
// A GDK family is a COM object whose vtable *positions* are the ABI: the
// title's static libraries ask QueryApiImpl for a family and then call fixed
// slot indices. Without the order a family can only be refused wholesale -- and
// a wrong order is worse than a refusal, which is the bug the D3D12 extension
// slots had.
//
// The layout below is taken from VIctory (GPL-3.0), whose HLE module records the
// per-family slot order recovered from the public GDK static libraries.
struct Method { int slot; const char* name; };

static const Method kAsyncMethods[] = {
    {3, "XAsyncGetStatus"},        {4, "XAsyncGetResultSize"},
    {5, "XAsyncCancel"},           {6, "XAsyncRun"},
    {7, "XAsyncBegin"},            {9, "XAsyncSchedule"},
    {10, "XAsyncComplete"},        {11, "XAsyncGetResult"},
    {12, "XTaskQueueCreate"},      {13, "XTaskQueueCreateComposite"},
    {14, "XTaskQueueGetPort"},     {15, "XTaskQueueDuplicateHandle"},
    {16, "XTaskQueueDispatch"},    {17, "XTaskQueueCloseHandle"},
    {18, "XTaskQueueSubmitCallback"}, {19, "XTaskQueueSubmitDelayedCallback"},
    {22, "XTaskQueueTerminate"},   {23, "XTaskQueueRegisterMonitor"},
    {24, "XTaskQueueUnregisterMonitor"}, {25, "XTaskQueueGetCurrentProcessQueue"},
    {26, "XTaskQueueSetCurrentProcessQueue"}, {29, "XTaskQueueIsCurrentThread"},
};

// XUSER: 32 named slots, 3..34. Names are the GDK's own API functions, checked
// against XUser.h; slots VIctory records as unimplemented (6, 16-18, 26-32) keep
// their names so a refusal says which call it was.
static const Method kUserMethods[] = {
    {3, "XUserDuplicateHandle"},   {4, "XUserCloseHandle"},
    {5, "XUserCompare"},           {6, "XUserGetMaxUsers"},
    {7, "XUserAddAsync"},          {8, "XUserAddResult"},
    {9, "XUserGetLocalId"},        {10, "XUserFindUserByLocalId"},
    {11, "XUserGetId"},            {12, "XUserFindUserById"},
    {13, "XUserGetIsGuest"},       {14, "XUserGetState"},
    {15, "XUserGetGamertag"},      {16, "XUserGetGamerPictureAsync"},
    {17, "XUserGetGamerPictureResultSize"}, {18, "XUserGetGamerPictureResult"},
    {19, "XUserGetAgeGroup"},      {20, "XUserCheckPrivilege"},
    {21, "XUserResolvePrivilegeWithUiAsync"}, {22, "XUserResolvePrivilegeWithUiResult"},
    {23, "XUserGetTokenAndSignatureAsync"},   {24, "XUserGetTokenAndSignatureResultSize"},
    {25, "XUserGetTokenAndSignatureResult"},
    {26, "XUserGetTokenAndSignatureUtf16Async"},
    {27, "XUserGetTokenAndSignatureUtf16ResultSize"},
    {28, "XUserGetTokenAndSignatureUtf16Result"},
    {29, "XUserResolveIssueWithUiAsync"},     {30, "XUserResolveIssueWithUiResult"},
    {31, "XUserResolveIssueWithUiUtf16Async"}, {32, "XUserResolveIssueWithUiUtf16Result"},
    {33, "XUserRegisterForChangeEvent"},      {34, "XUserUnregisterForChangeEvent"},
};

// XSYSTEM: 3 slots. The console ID is what titles actually ask for.
static const Method kSystemMethods[] = {
    {3, "XSystemGetConsoleId"},
    {4, "XSystemGetXboxLiveSandboxId"},
    {5, "XSystemGetAppSpecificDeviceId"},
};

// XGAME: the title interface, 2 slots.
static const Method kGameMethods[] = {
    {3, "XGameGetXboxTitleId"},
    {4, "XLaunchNewGame"},
};

// XNETWORKING: 15 slots -- the local UDP multiplayer port, then the security
// information pair, then the connectivity hint.
static const Method kNetworkingMethods[] = {
    {3, "XNetworkingQueryPreferredLocalUdpMultiplayerPort"},
    {4, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync"},
    {5, "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsyncResult"},
    {6, "XNetworkingRegisterPreferredLocalUdpMultiplayerPortChanged"},
    {7, "XNetworkingUnregisterPreferredLocalUdpMultiplayerPortChanged"},
    {8, "XNetworkingQuerySecurityInformationForUrlAsync"},
    {9, "XNetworkingQuerySecurityInformationForUrlAsyncResultSize"},
    {10, "XNetworkingQuerySecurityInformationForUrlAsyncResult"},
    {11, "XNetworkingQuerySecurityInformationForUrlUtf16Async"},
    {12, "XNetworkingQuerySecurityInformationForUrlUtf16AsyncResultSize"},
    {13, "XNetworkingQuerySecurityInformationForUrlUtf16AsyncResult"},
    {14, "XNetworkingVerifyServerCertificate"},
    {15, "XNetworkingGetConnectivityHint"},
    {16, "XNetworkingRegisterConnectivityHintChanged"},
    {17, "XNetworkingUnregisterConnectivityHintChanged"},
};

// The count is derived, never written down.
template <size_t N>
static constexpr int method_count(const Method (&)[N]) { return static_cast<int>(N); }

static const char* method_name(const Method* table, int count, int slot) {
    for (int i = 0; i < count; ++i)
        if (table[i].slot == slot) return table[i].name;
    return nullptr;
}

// -------------------------------------------------------------------------
//  XAsync completion state
// -------------------------------------------------------------------------
// An XAsyncBlock is caller-owned memory: queue, context, callback, then four
// pointer-sized words of private storage. Completion state lives in those
// words, so this needs no side table and no allocation.
struct AsyncState {
    HRESULT status;
    unsigned flags;        // kAsync*
    void* result;
    size_t result_size;
    const void* identity;
};
enum : unsigned { kAsyncStarted = 1u, kAsyncComplete = 2u, kAsyncCancelled = 4u };
// Layout-compatible with the GDK's XAsyncBlock; the launcher shims cannot
// include the vendor header, so the shape is stated here and checked below.
struct XAsyncBlockLite {
    void* queue;
    void* context;
    void (*callback)(XAsyncBlockLite*);
    unsigned char internal[sizeof(void*) * 4];
};

static AsyncState* async_state(XAsyncBlockLite* b) {
    static_assert(sizeof(AsyncState) <= sizeof(b->internal),
                  "XAsyncBlock::internal is where completion state lives");
    return reinterpret_cast<AsyncState*>(b->internal);
}

static HRESULT async_get_status(XAsyncBlockLite* b) {
    if (!b) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncStarted)) return E_PENDING;   // nothing in flight
    return s->status;
}

static HRESULT async_get_result_size(XAsyncBlockLite* b, size_t* size) {
    if (!b || !size) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncComplete)) return E_PENDING;
    *size = s->result_size;
    return S_OK;
}

static HRESULT async_cancel(XAsyncBlockLite* b) {
    if (!b) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    s->flags |= kAsyncCancelled;
    s->status = E_ABORT;
    return S_OK;
}

// mingw's headers do not define this one; the GDK's value is 0x8000000E.
static const HRESULT kEIllegalMethodCall = static_cast<HRESULT>(0x8000000EL);

static HRESULT async_get_result(XAsyncBlockLite* b, const void* identity, size_t buffer_size,
                                void* buffer, size_t* buffer_used) {
    if (!b) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncComplete)) return E_PENDING;
    if (s->flags & kAsyncCancelled) return E_ABORT;
    if (identity && s->identity && identity != s->identity) return kEIllegalMethodCall;
    if (buffer_used) *buffer_used = s->result_size;
    if (s->result_size == 0) return S_OK;
    if (!buffer) return E_POINTER;
    if (buffer_size < s->result_size) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    memcpy(buffer, s->result, s->result_size);
    return S_OK;
}

// Dispatch for one family slot: name it, then either serve it or refuse it.
static HRESULT gdk_dispatch(GdkObject* self, int slot, void* a1, void* a2, void* a3,
                            void* a4, void* a5) {
    const char* name = self->methods ? method_name(self->methods, self->n_methods, slot) : nullptr;
    if (self->is_async) {
        auto* block = reinterpret_cast<XAsyncBlockLite*>(a1);
        switch (slot) {
        case 3:  return async_get_status(block);
        case 4:  return async_get_result_size(block, reinterpret_cast<size_t*>(a2));
        case 5:  return async_cancel(block);
        case 11: return async_get_result(block, a2, reinterpret_cast<size_t>(a3), a4,
                                         reinterpret_cast<size_t*>(a5));
        default: break;
        }
    }
    printf("xgameruntime: %s::%s (slot offset 0x%02x) -> E_NOTIMPL\n",
           self->name ? self->name : "?", name ? name : "unmapped", slot * 8);
    fflush(stdout);
    return E_NOTIMPL;
}

// One thunk per slot, so a call can name the slot it landed on. Five arguments
// are captured because the widest slot this layer serves takes five; a slot
// with fewer simply never reads the extras.
#define GDK_SLOT(n) \
    static HRESULT gdk_slot##n(GdkObject* self, void* a1, void* a2, void* a3, void* a4, \
                               void* a5) { \
        return gdk_dispatch(self, n, a1, a2, a3, a4, a5); \
    }
GDK_SLOT(3) GDK_SLOT(4) GDK_SLOT(5) GDK_SLOT(6) GDK_SLOT(7) GDK_SLOT(8)
GDK_SLOT(9) GDK_SLOT(10) GDK_SLOT(11) GDK_SLOT(12) GDK_SLOT(13) GDK_SLOT(14)
GDK_SLOT(15) GDK_SLOT(16) GDK_SLOT(17) GDK_SLOT(18) GDK_SLOT(19) GDK_SLOT(20)
GDK_SLOT(21) GDK_SLOT(22) GDK_SLOT(23) GDK_SLOT(24) GDK_SLOT(25) GDK_SLOT(26)
GDK_SLOT(27) GDK_SLOT(28) GDK_SLOT(29) GDK_SLOT(30) GDK_SLOT(31) GDK_SLOT(32)
GDK_SLOT(33) GDK_SLOT(34) GDK_SLOT(35) GDK_SLOT(36) GDK_SLOT(37) GDK_SLOT(38)
GDK_SLOT(39) GDK_SLOT(40)
#undef GDK_SLOT

static const void* GDK_VTBL[] = {
    (const void*)&gdk_qi,  (const void*)&gdk_addref, (const void*)&gdk_release,
    (const void*)&gdk_slot3,  (const void*)&gdk_slot4,  (const void*)&gdk_slot5,
    (const void*)&gdk_slot6,  (const void*)&gdk_slot7,  (const void*)&gdk_slot8,
    (const void*)&gdk_slot9,  (const void*)&gdk_slot10, (const void*)&gdk_slot11,
    (const void*)&gdk_slot12, (const void*)&gdk_slot13, (const void*)&gdk_slot14,
    (const void*)&gdk_slot15, (const void*)&gdk_slot16, (const void*)&gdk_slot17,
    (const void*)&gdk_slot18, (const void*)&gdk_slot19, (const void*)&gdk_slot20,
    (const void*)&gdk_slot21, (const void*)&gdk_slot22, (const void*)&gdk_slot23,
    (const void*)&gdk_slot24, (const void*)&gdk_slot25, (const void*)&gdk_slot26,
    (const void*)&gdk_slot27, (const void*)&gdk_slot28, (const void*)&gdk_slot29,
    (const void*)&gdk_slot30, (const void*)&gdk_slot31, (const void*)&gdk_slot32,
    (const void*)&gdk_slot33, (const void*)&gdk_slot34, (const void*)&gdk_slot35,
    (const void*)&gdk_slot36, (const void*)&gdk_slot37, (const void*)&gdk_slot38,
    (const void*)&gdk_slot39, (const void*)&gdk_slot40,
};
// Derived, never written down: an earlier revision's commit message claimed 40
// slots while the table held 41. Sizing it here keeps the number honest.
static constexpr size_t GDK_VTBL_LEN = sizeof(GDK_VTBL) / sizeof(GDK_VTBL[0]);

struct Family {
    const char* name;
    GUID clsid;
    GUID iid;
    GdkObject object;
};

static Family g_families[] = {
    {"XASYNC",
     {0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}},
     {0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}}, {}},
    {"XSYSTEM",
     {0xe349bd1a, 0xfc20, 0x4e40, {0xb9, 0x9c, 0x41, 0x78, 0xcc, 0x6b, 0x40, 0x9f}},
     {0x1861cf2e, 0xe18b, 0x4834, {0xa9, 0xf5, 0xb4, 0xa4, 0xe6, 0xef, 0xb4, 0xcf}}, {}},
    {"XUSER",
     {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}},
     {0x01acd177, 0x91f9, 0x4763, {0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0}}, {}},
    {"XGAME",
     {0x973a344e, 0x24bf, 0x4d0f, {0x84, 0x57, 0x56, 0xc5, 0x34, 0x89, 0x2b, 0x29}},
     {0x2549f142, 0x6419, 0x4a06, {0x97, 0xb5, 0x93, 0x1a, 0xab, 0x7c, 0x2f, 0x34}}, {}},
    {"XNETWORKING",
     {0x37e56907, 0x2f10, 0x41e8, {0xb7, 0x2f, 0x36, 0xed, 0xb1, 0x85, 0x33, 0x1a}},
     {0xbf2346b2, 0x39af, 0x4658, {0xb5, 0xea, 0x44, 0x71, 0x3c, 0x7e, 0x83, 0xb3}}, {}},
};

static void init_families() {
    printf("xgameruntime: %zu vtable slots per family object\n", GDK_VTBL_LEN);
    fflush(stdout);
    for (auto& f : g_families) {
        f.object.vtable = const_cast<void**>(GDK_VTBL);
        f.object.name = f.name;
        f.object.iid = f.iid;
        f.object.refs = 1;
        f.object.methods = nullptr;
        f.object.n_methods = 0;
        f.object.is_async = false;
        f.object.last_arg = nullptr;
        // Only the family whose slot order is recovered gets a named table.
        // A family without one still answers IUnknown and refuses by slot,
        // which is honest; inventing an order would not be.
        if (std::strcmp(f.name, "XASYNC") == 0) {
            f.object.methods = kAsyncMethods;
            f.object.n_methods = method_count(kAsyncMethods);
            f.object.is_async = true;
        } else if (std::strcmp(f.name, "XUSER") == 0) {
            f.object.methods = kUserMethods;
            f.object.n_methods = method_count(kUserMethods);
        } else if (std::strcmp(f.name, "XSYSTEM") == 0) {
            f.object.methods = kSystemMethods;
            f.object.n_methods = method_count(kSystemMethods);
        } else if (std::strcmp(f.name, "XGAME") == 0) {
            f.object.methods = kGameMethods;
            f.object.n_methods = method_count(kGameMethods);
        } else if (std::strcmp(f.name, "XNETWORKING") == 0) {
            f.object.methods = kNetworkingMethods;
            f.object.n_methods = method_count(kNetworkingMethods);
        }
    }
}

extern "C" HRESULT QueryApiImpl(const GUID* clsid, const GUID* iid, void** out) {
    if (out) *out = nullptr;
    if (!clsid || !iid) return E_INVALIDARG;
    init_families();
    for (auto& f : g_families) {
        // IUnknown resolves too: QueryApiImpl is "create the object and QI it",
        // so refusing IUnknown here would contradict gdk_qi answering it.
        if (guid_eq(f.clsid, *clsid) &&
            (guid_eq(f.iid, *iid) || guid_eq(IID_IUNKNOWN_, *iid))) {
            *out = &f.object;
            return S_OK;
        }
    }
    // A family we do not implement: refuse loudly and name it.
    print_guid("QueryApiImpl class", clsid);
    print_guid("QueryApiImpl interface", iid);
    return REGDB_E_CLASSNOTREG;
}

extern "C" void XErrorReport(HRESULT hr, const char* message) {
    printf("xgameruntime: XErrorReport %08lx: %s\n", static_cast<unsigned long>(hr),
           message ? message : "(null)");
    fflush(stdout);
}

extern "C" HRESULT XGameRuntimeInitialize(void) { return S_OK; }

// Declared in the GDK's XGameUI.h; the signatures below match the declared
// arity and widths. The enum parameter is held as uint32_t because that header
// is a GDK header and cannot be shipped here -- the declared enum is
// `enum class XGameUiTextEntryInputScope : uint32_t`, so the ABI matches. Both
// refuse: there is no platform UI for this layer to show.
//   XGameUiShowPlayerProfileCardAsync(XAsyncBlock*, XUserHandle, uint64_t)
//   XGameUiShowTextEntryAsync(XAsyncBlock*, const char*, const char*,
//                             const char*, uint32_t inputScope, uint32_t maxLen)
// Upgrade: back the async block and complete it, when a title waits on it.
extern "C" HRESULT XGameUiShowPlayerProfileCardAsync(void* async, void* requesting_user,
                                                     uint64_t target_player) {
    (void)async; (void)requesting_user; (void)target_player;
    printf("xgameruntime: XGameUiShowPlayerProfileCardAsync (no platform UI)\n");
    fflush(stdout);
    return E_NOTIMPL;
}

extern "C" HRESULT XGameUiShowTextEntryAsync(void* async, const char* title_text,
                                             const char* description_text, const char* default_text,
                                             uint32_t input_scope, uint32_t max_text_length) {
    (void)async; (void)title_text; (void)description_text; (void)default_text;
    (void)input_scope; (void)max_text_length;
    printf("xgameruntime: XGameUiShowTextEntryAsync (no platform UI)\n");
    fflush(stdout);
    return E_NOTIMPL;
}
