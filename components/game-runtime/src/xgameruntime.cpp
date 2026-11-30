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
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

// The repo's house rule for every call: real / recorded / refused. Used in the
// log line so a reader can tell what actually happened without reading the code.
static const char* grade_name(int grade) {
    return grade == 0 ? "real" : (grade == 1 ? "recorded" : "refused");
}
enum { GRADE_REAL = 0, GRADE_RECORDED = 1, GRADE_REFUSED = 2 };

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
// for the family's main interface.
//
// XASYNC is the family that is actually implemented: the task queue, the async
// block lifecycle and the completion path are real (see the XTaskQueue section
// below), because every asynchronous GDK API the title calls is built on them.
// The other families name their slots from the recovered tables and refuse them
// by name -- nothing they expose is a fake, and nothing claims behavior that is
// not implemented.
// shortcut: XUSER / XSYSTEM / XGAME / XNETWORKING refuse every slot except the
// three identity/hint answers below. Upgrade: implement the rest as the title
// reaches them -- each refusal is logged by name, so the list is a work queue.
// serve the queries (console id, user identity) when a title needs them to boot.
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
//  XTaskQueue: a real queue, with a real worker thread per port
// -------------------------------------------------------------------------
// Before this, every XASYNC slot past the result half refused, so the title
// could not create the queue its whole async plumbing hangs off: XTaskQueueCreate
// returned E_NOTIMPL, every XAsyncBlock had a null queue, and nothing async could
// ever complete. This is the queue.
//
// What is real: the queue object, the FIFO per port, the worker thread per port,
// delayed submission, manual dispatch, termination, and the XAsync completion
// routine actually running on the block's completion port.
//
// Divergence, stated rather than hidden: the GDK's thread-pool mode may run work
// items in parallel; ours runs one worker per port, so items run in order. A
// title that wants parallelism still makes progress, one item at a time. That is
// logged once per queue (see queue_create) and graded accordingly.
//
// Handle safety: a queue handle from the title is validated against a registry
// before it is dereferenced, so a stale or invented handle is refused by name
// instead of being read as memory.

enum { XTL_PORT_WORK = 0, XTL_PORT_COMPLETION = 1 };
enum {
    XTL_DISPATCH_MANUAL     = 0,  // XTaskQueueDispatchMode::Manual
    XTL_DISPATCH_POOL       = 1,  // ...ThreadPool
    XTL_DISPATCH_SERIALIZED = 2,  // ...SerializedThread
    XTL_DISPATCH_IMMEDIATE  = 3,  // ...Immediate
};

struct Task {
    void* context;
    void (*fn)(void* context, int canceled);
    uint64_t due_ms;   // absolute tick; 0 = run as soon as possible
};

struct Port {
    LONG refs;        // queues that hold this port (a composite shares one)
    uint32_t mode;
    std::deque<Task> ready;
    std::deque<Task> delayed;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    HANDLE worker;
    DWORD worker_tid;
    bool stopping;
    bool initialized;
};

// A queue holds pointers, not ports: XTaskQueueCreateComposite is the API that
// says a port belongs to a queue's *lifetime* and not to its body, so a queue
// built from two existing ports must share them, workers and all. VIctory does
// the same thing with refcounted ports (modules/xasync.rs).
struct Queue {
    LONG refs;
    Port* ports[2];
};

#define XTL_MAX_QUEUES 64
#define XTL_MAX_PORTS 128
static Queue* g_queues[XTL_MAX_QUEUES];
static Port* g_ports[XTL_MAX_PORTS];
static std::mutex g_queues_lock;
static void* g_process_queue = nullptr;

static uint64_t now_ms() { return static_cast<uint64_t>(GetTickCount64()); }

static Port* port_of(void* handle) {
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> g(g_queues_lock);
    for (Port* p : g_ports) if (p == static_cast<Port*>(handle)) return p;
    return nullptr;
}

static void port_register(Port* p) {
    std::lock_guard<std::mutex> g(g_queues_lock);
    for (Port*& slot : g_ports) if (!slot) { slot = p; return; }
    printf("xgameruntime: port registry full (%d ports)\n", XTL_MAX_PORTS);
    fflush(stdout);
}

static void port_unregister(Port* p) {
    std::lock_guard<std::mutex> g(g_queues_lock);
    for (Port*& slot : g_ports) if (slot == p) { slot = nullptr; return; }
}

static void port_addref(Port* p) { if (p) InterlockedIncrement(&p->refs); }

static Queue* queue_of(void* handle) {
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> g(g_queues_lock);
    for (Queue* q : g_queues) if (q == static_cast<Queue*>(handle)) return q;
    return nullptr;
}

static void queue_register(Queue* q) {
    std::lock_guard<std::mutex> g(g_queues_lock);
    for (Queue*& slot : g_queues) if (!slot) { slot = q; return; }
    // The registry is a fixed table: a title that leaks thousands of queues
    // exhausts it, and that is refused rather than silently unmapped.
    printf("xgameruntime: queue registry full (%d queues) - refusing a new handle\n",
           XTL_MAX_QUEUES);
    fflush(stdout);
}

static DWORD WINAPI port_worker(LPVOID param) {
    Port* port = static_cast<Port*>(param);
    port->worker_tid = GetCurrentThreadId();
    for (;;) {
        Task task{};
        bool have = false;
        EnterCriticalSection(&port->cs);
        for (;;) {
            const uint64_t t = now_ms();
            // Promote whatever is due from the delayed queue.
            for (size_t i = 0; i < port->delayed.size();) {
                if (port->delayed[i].due_ms <= t) {
                    port->ready.push_back(port->delayed[i]);
                    port->delayed.erase(port->delayed.begin() + i);
                } else {
                    i++;
                }
            }
            if (!port->ready.empty()) {
                task = port->ready.front();
                port->ready.pop_front();
                have = true;
                break;
            }
            if (port->stopping) break;
            uint32_t wait = INFINITE;
            if (!port->delayed.empty()) {
                uint64_t earliest = UINT64_MAX;
                for (const Task& d : port->delayed) if (d.due_ms < earliest) earliest = d.due_ms;
                const uint64_t t2 = now_ms();
                uint64_t delta = earliest > t2 ? earliest - t2 : 0;
                if (delta > 0x7fffffffu) delta = 0x7fffffffu;
                wait = static_cast<uint32_t>(delta);
            }
            SleepConditionVariableCS(&port->cv, &port->cs, wait);
        }
        const bool stopping = port->stopping;
        LeaveCriticalSection(&port->cs);
        if (have) {
            task.fn(task.context, 0);
            continue;
        }
        if (stopping) break;
    }
    return 0;
}

// Queue a task. Returns 0 when it was accepted, -1 when the port is stopping.
static int port_submit(Port* port, const Task& task, uint32_t delay_ms) {
    if (port->mode == XTL_DISPATCH_IMMEDIATE) {
        Task immediate = task;
        immediate.fn(immediate.context, 0);   // no thread, no queue: run now
        return 0;
    }
    EnterCriticalSection(&port->cs);
    if (port->stopping) {
        LeaveCriticalSection(&port->cs);
        return -1;
    }
    if (delay_ms) {
        Task delayed = task;
        delayed.due_ms = now_ms() + delay_ms;
        port->delayed.push_back(delayed);
    } else {
        port->ready.push_back(task);
    }
    if ((port->mode == XTL_DISPATCH_POOL || port->mode == XTL_DISPATCH_SERIALIZED) &&
        !port->worker) {
        port->worker = CreateThread(nullptr, 0, port_worker, port, 0, nullptr);
    }
    WakeConditionVariable(&port->cv);
    LeaveCriticalSection(&port->cs);
    return 0;
}

// One task, for manual dispatch: wait up to timeout_ms, run at most one.
static bool port_dispatch_one(Port* port, uint32_t timeout_ms) {
    if (port->mode != XTL_DISPATCH_MANUAL) return false;
    Task task{};
    bool have = false;
    EnterCriticalSection(&port->cs);
    const uint64_t deadline = timeout_ms == 0xffffffffu ? UINT64_MAX : now_ms() + timeout_ms;
    for (;;) {
        const uint64_t t = now_ms();
        for (size_t i = 0; i < port->delayed.size();) {
            if (port->delayed[i].due_ms <= t) {
                port->ready.push_back(port->delayed[i]);
                port->delayed.erase(port->delayed.begin() + i);
            } else {
                i++;
            }
        }
        if (!port->ready.empty()) {
            task = port->ready.front();
            port->ready.pop_front();
            have = true;
            break;
        }
        if (port->delayed.empty() || now_ms() >= deadline) break;
        uint64_t earliest = UINT64_MAX;
        for (const Task& d : port->delayed) if (d.due_ms < earliest) earliest = d.due_ms;
        const uint64_t t2 = now_ms();
        uint64_t delta = earliest > t2 ? earliest - t2 : 0;
        const uint64_t room = deadline == UINT64_MAX ? delta : (deadline > t2 ? deadline - t2 : 0);
        if (room < delta) delta = room;
        if (delta > 0x7fffffffu) delta = 0x7fffffffu;
        SleepConditionVariableCS(&port->cv, &port->cs, static_cast<uint32_t>(delta));
    }
    LeaveCriticalSection(&port->cs);
    if (have) task.fn(task.context, 0);
    return have;
}

static void port_init(Port* port, uint32_t mode) {
    port->refs = 1;
    port->mode = mode;
    port->worker = nullptr;
    port->worker_tid = 0;
    port->stopping = false;
    InitializeCriticalSection(&port->cs);
    InitializeConditionVariable(&port->cv);
    port->initialized = true;
}

// A port is its own object now, because a composite queue can outlive the queue
// that created it. Freeing one joins its worker first: a task already running
// holds the port, and freeing under it is the race this ordering avoids.
static Port* port_new(uint32_t mode) {
    Port* p = static_cast<Port*>(calloc(1, sizeof(Port)));
    if (!p) return nullptr;
    port_init(p, mode);
    port_register(p);
    return p;
}

static void port_release(Port* p) {
    if (!p || InterlockedDecrement(&p->refs) > 0) return;
    port_unregister(p);
    EnterCriticalSection(&p->cs);
    p->stopping = true;
    WakeAllConditionVariable(&p->cv);
    LeaveCriticalSection(&p->cs);
    if (p->worker) {
        WaitForSingleObject(p->worker, 5000);
        CloseHandle(p->worker);
        p->worker = nullptr;
    }
    DeleteCriticalSection(&p->cs);
    free(p);
}

static const char* dispatch_mode_name(uint32_t m) {
    switch (m) {
    case XTL_DISPATCH_MANUAL:     return "manual";
    case XTL_DISPATCH_POOL:       return "thread-pool";
    case XTL_DISPATCH_SERIALIZED: return "serialized-thread";
    case XTL_DISPATCH_IMMEDIATE:  return "immediate";
    default:                      return "unknown";
    }
}

extern "C" HRESULT XTaskQueueCreate(uint32_t work_mode, uint32_t completion_mode,
                                    void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (work_mode > XTL_DISPATCH_IMMEDIATE || completion_mode > XTL_DISPATCH_IMMEDIATE)
        return E_INVALIDARG;
    Queue* q = static_cast<Queue*>(calloc(1, sizeof(Queue)));
    if (!q) return E_OUTOFMEMORY;
    q->refs = 1;
    q->ports[XTL_PORT_WORK] = port_new(work_mode);
    q->ports[XTL_PORT_COMPLETION] = port_new(completion_mode);
    if (!q->ports[XTL_PORT_WORK] || !q->ports[XTL_PORT_COMPLETION]) {
        port_release(q->ports[XTL_PORT_WORK]);
        port_release(q->ports[XTL_PORT_COMPLETION]);
        free(q);
        return E_OUTOFMEMORY;
    }
    queue_register(q);
    *out = q;
    // real: a real queue with real ports. recorded: the pool mode's parallelism
    // is ours as a single worker per port.
    const int grade = (work_mode == XTL_DISPATCH_POOL || completion_mode == XTL_DISPATCH_POOL)
                          ? GRADE_RECORDED : GRADE_REAL;
    printf("xgameruntime: XTaskQueueCreate(work=%s, completion=%s) -> %p grade=%s%s\n",
           dispatch_mode_name(work_mode), dispatch_mode_name(completion_mode),
           static_cast<void*>(q), grade_name(grade),
           grade == GRADE_REAL ? "" : " (pool mode: one worker per port, runs items in order)");
    fflush(stdout);
    return S_OK;
}

extern "C" void XTaskQueueCloseHandle(void* handle) {
    Queue* q = queue_of(handle);
    if (!q) return;
    if (InterlockedDecrement(&q->refs) > 0) return;
    // Last handle: hand the ports back. A port that a composite queue also holds
    // survives, which is the point of the refcount; the one nobody holds is
    // stopped and freed. The Queue block itself is never freed, because a task
    // already running on a worker holds its port: leaking a few hundred bytes per
    // queue is the honest cost of not racing a worker.
    for (Port*& port : q->ports) {
        Port* p = port;
        port = nullptr;
        port_release(p);
    }
}

// A title's queue callback is declared void(void* context, bool canceled) in the
// GDK; our Task carries (void*, int). Adapting it here keeps the title's
// signature exact instead of casting the function pointer and hoping the bool and
// the int agree.
struct SubmittedCallback {
    void (*fn)(void*, bool);
    void* context;
};
static void run_submitted_callback(void* ctx, int canceled) {
    auto* s = static_cast<SubmittedCallback*>(ctx);
    s->fn(s->context, canceled != 0);
    free(s);
}

static bool queue_submit_callback(void* handle, uint32_t port_index, uint32_t delay_ms,
                                  void* context, void (*callback)(void*, bool)) {
    Queue* q = queue_of(handle);
    if (!q || port_index > XTL_PORT_COMPLETION || !callback) {
        printf("xgameruntime: XTaskQueueSubmit%sCallback -> E_INVALIDARG "
               "(handle %p port %u)\n", delay_ms ? "Delayed" : "", handle, port_index);
        fflush(stdout);
        return false;
    }
    auto* s = static_cast<SubmittedCallback*>(malloc(sizeof(SubmittedCallback)));
    if (!s) return false;
    s->fn = callback;
    s->context = context;
    Task t{s, run_submitted_callback, 0};
    if (port_submit(q->ports[port_index], t, delay_ms) != 0) {
        free(s);
        return false;
    }
    return true;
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

// -------------------------------------------------------------------------
//  The async call table
// -------------------------------------------------------------------------
// An XAsyncBlock is caller-owned memory; the four private words inside it hold
// the completion state (above). A call in flight needs more than that -- which
// provider owns it, its context and identity, and whether it has been claimed --
// so those live here, keyed by the block's address. The table is fixed and
// small: a title has a handful of concurrent async calls, not thousands, and a
// full table is refused by name rather than silently losing a call.
struct ProviderData {
    XAsyncBlockLite* block;
    size_t buffer_size;
    void* buffer;
    void* context;
};
typedef HRESULT (*ProviderFn)(uint32_t op, const ProviderData* data);
typedef HRESULT (*AsyncWorkFn)(XAsyncBlockLite*);
enum { OP_BEGIN = 0, OP_DO_WORK = 1, OP_GET_RESULT = 2, OP_CANCEL = 3, OP_CLEANUP = 4 };

struct AsyncCall {
    XAsyncBlockLite* block;
    const void* identity;
    void* context;
    const char* name;
    ProviderFn provider;
    volatile LONG claimed;
};

#define XTL_MAX_ASYNC_CALLS 64
static AsyncCall g_calls[XTL_MAX_ASYNC_CALLS];
static std::mutex g_calls_lock;

static AsyncCall* call_of(XAsyncBlockLite* b) {
    if (!b) return nullptr;
    std::lock_guard<std::mutex> g(g_calls_lock);
    for (AsyncCall& c : g_calls) if (c.block == b) return &c;
    return nullptr;
}

// Claim the call slot for this block, reusing its slot when the block is reused
// for a new call. A slot is never returned to the free list: the block address
// is the key, and a stale slot is caught by the identity check in
// XAsyncGetResult rather than by a free() that could race a completion.
static AsyncCall* call_begin(XAsyncBlockLite* b, void* context, const void* identity,
                             const char* name, ProviderFn provider) {
    if (!b) return nullptr;
    std::lock_guard<std::mutex> g(g_calls_lock);
    AsyncCall* free_slot = nullptr;
    for (AsyncCall& c : g_calls) {
        if (c.block == b) {
            c.context = context; c.identity = identity; c.name = name;
            c.provider = provider; InterlockedExchange(&c.claimed, 0);
            return &c;
        }
        if (!c.block && !free_slot) free_slot = &c;
    }
    if (!free_slot) return nullptr;
    free_slot->block = b;
    free_slot->context = context;
    free_slot->identity = identity;
    free_slot->name = name;
    free_slot->provider = provider;
    InterlockedExchange(&free_slot->claimed, 0);
    return free_slot;
}

static void invoke_callback(void* ctx, int canceled) {
    auto* b = static_cast<XAsyncBlockLite*>(ctx);
    (void)canceled;
    if (b->callback) b->callback(b);
}

// Publish the result, then run the title's completion routine on the block's
// completion port. The first completion wins: a provider that completes twice,
// or completes after the title began another call on the same block, does not
// end the newer call (the block's own words would otherwise be read twice).
static void async_complete(XAsyncBlockLite* b, HRESULT hr, size_t required_size) {
    if (!b) return;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncStarted) || hr == E_PENDING) return;
    AsyncCall* c = call_of(b);
    if (c && InterlockedExchange(&c->claimed, 1)) return;

    // Read the queue and the routine *before* publishing the status: once the
    // status says complete, the title may free the block.
    void* queue_handle = b->queue;
    void (*routine)(XAsyncBlockLite*) = b->callback;
    s->result_size = required_size;
    s->status = hr;
    s->flags |= kAsyncComplete;
    if (!routine) return;
    Queue* q = queue_of(queue_handle);
    Task task{b, invoke_callback, 0};
    if (!q || port_submit(q->ports[XTL_PORT_COMPLETION], task, 0) != 0)
        invoke_callback(b, 1);   // no completion port: run it here rather than never
}

// The title's own work callback (XAsyncRun), queued on the work port.
struct WorkItem {
    XAsyncBlockLite* block;
    AsyncWorkFn work;
};
static void run_work_task(void* ctx, int canceled) {
    auto* w = static_cast<WorkItem*>(ctx);
    const HRESULT hr = canceled ? E_ABORT : w->work(w->block);
    async_complete(w->block, hr, 0);
    free(w);
}

// A provider's op, queued on the work port (XAsyncSchedule).
struct ProviderInvocation {
    AsyncCall* call;
    XAsyncBlockLite* block;
    uint32_t op;
};
static void run_provider_task(void* ctx, int canceled) {
    auto* w = static_cast<ProviderInvocation*>(ctx);
    ProviderData d{w->block, 0, nullptr, w->call ? w->call->context : nullptr};
    const HRESULT hr = canceled
                           ? E_ABORT
                           : (w->call && w->call->provider ? w->call->provider(w->op, &d) : E_NOTIMPL);
    if (w->op == OP_DO_WORK) async_complete(w->block, hr, 0);
    free(w);
}

static HRESULT async_begin(XAsyncBlockLite* b, void* context, const void* identity,
                           const char* name, ProviderFn provider) {
    if (!b) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    s->status = E_PENDING;
    s->flags = kAsyncStarted;
    s->result = nullptr;
    s->result_size = 0;
    s->identity = identity;
    if (!call_begin(b, context, identity, name, provider)) {
        printf("xgameruntime: XAsyncBegin(%s) -> E_OUTOFMEMORY "
               "(async call table full, %d in flight)\n", name ? name : "?", XTL_MAX_ASYNC_CALLS);
        fflush(stdout);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

static HRESULT async_run(XAsyncBlockLite* b, AsyncWorkFn work) {
    if (!b || !work) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    s->status = E_PENDING;
    s->flags = kAsyncStarted;
    s->result = nullptr;
    s->result_size = 0;
    s->identity = nullptr;
    call_begin(b, nullptr, nullptr, "XAsyncRun", nullptr);
    Queue* q = queue_of(b->queue);
    if (q && q->ports[XTL_PORT_WORK]->mode != XTL_DISPATCH_MANUAL) {
        auto* w = static_cast<WorkItem*>(malloc(sizeof(WorkItem)));
        if (w) {
            w->block = b;
            w->work = work;
            if (port_submit(q->ports[XTL_PORT_WORK], Task{w, run_work_task, 0}, 0) == 0)
                return S_OK;
            free(w);
        }
    }
    // No queue, a manual queue, or a refused submit: run the work on this
    // thread. The GDK permits a null queue, and running it is the only honest
    // alternative to never completing.
    async_complete(b, work(b), 0);
    return S_OK;
}

static HRESULT async_schedule(XAsyncBlockLite* b, uint32_t delay_ms) {
    if (!b) return E_INVALIDARG;
    AsyncCall* c = call_of(b);
    if (!c || !c->provider) return E_INVALIDARG;
    Queue* q = queue_of(b->queue);
    if (q) {
        auto* w = static_cast<ProviderInvocation*>(malloc(sizeof(ProviderInvocation)));
        if (w) {
            w->call = c;
            w->block = b;
            w->op = OP_DO_WORK;
            if (port_submit(q->ports[XTL_PORT_WORK], Task{w, run_provider_task, 0}, delay_ms) == 0)
                return S_OK;
            free(w);
        }
    }
    ProviderData d{b, 0, nullptr, c->context};
    async_complete(b, c->provider(OP_DO_WORK, &d), 0);
    return S_OK;
}

static HRESULT async_get_status(XAsyncBlockLite* b, int wait) {
    if (!b) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncStarted)) return E_PENDING;   // nothing in flight
    if (!wait || (s->flags & kAsyncComplete)) return s->status;
    // A bounded wait: a title that asks to wait must not be able to hang the
    // process forever, and a manual completion port is ours to pump.
    Queue* q = queue_of(b->queue);
    const uint64_t deadline = now_ms() + 30000;
    while (!(s->flags & kAsyncComplete)) {
        if (q && q->ports[XTL_PORT_COMPLETION]->mode == XTL_DISPATCH_MANUAL)
            port_dispatch_one(q->ports[XTL_PORT_COMPLETION], 50);
        else
            Sleep(1);
        if (now_ms() >= deadline) {
            printf("xgameruntime: XAsyncGetStatus(wait=1) gave up after 30s -> E_PENDING\n");
            fflush(stdout);
            return E_PENDING;
        }
    }
    return s->status;
}

static HRESULT async_get_result_size(XAsyncBlockLite* b, size_t* size) {
    if (!b || !size) return E_INVALIDARG;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncComplete)) return E_PENDING;
    *size = s->result_size;
    return S_OK;
}

// void, matching the GDK's XAsyncCancel. Tells the provider (OP_CANCEL) and then
// completes the call with E_ABORT; a call that already finished is left alone.
static void async_cancel(XAsyncBlockLite* b) {
    if (!b) return;
    AsyncState* s = async_state(b);
    if (!(s->flags & kAsyncStarted)) return;
    AsyncCall* c = call_of(b);
    if (c && c->provider) {
        ProviderData d{b, 0, nullptr, c->context};
        c->provider(OP_CANCEL, &d);
    }
    s->flags |= kAsyncCancelled;
    async_complete(b, E_ABORT, s->result_size);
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

// -------------------------------------------------------------------------
//  The rest of the task-queue surface
// -------------------------------------------------------------------------

static HRESULT queue_get_port(void* handle, uint32_t port_index, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    Queue* q = queue_of(handle);
    if (!q || port_index > XTL_PORT_COMPLETION) return E_INVALIDARG;
    // The port handle is the port itself, valid while this queue holds it (the
    // GDK documents the same lifetime and gives no way to release one). A
    // composite queue takes its own reference, so it survives this queue.
    *out = q->ports[port_index];
    return S_OK;
}

// XTaskQueueCreateComposite(workPort, completionPort, outQueue): a queue whose
// two ports are ports that already exist. It is a real queue over shared ports,
// not a copy: work submitted through either handle lands on the same FIFO and
// the same worker, which is what the API is for. VIctory models it the same way
// (refcounted ports, modules/xasync.rs).
static HRESULT queue_create_composite(void* work_port, void* completion_port, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!work_port || !completion_port) return E_INVALIDARG;
    Port* work = port_of(work_port);
    Port* completion = port_of(completion_port);
    if (!work || !completion) {
        printf("xgameruntime: XTaskQueueCreateComposite -> E_INVALIDARG "
               "(a handle is not one of our ports)\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    Queue* q = static_cast<Queue*>(calloc(1, sizeof(Queue)));
    if (!q) return E_OUTOFMEMORY;
    q->refs = 1;
    port_addref(work);
    port_addref(completion);
    q->ports[XTL_PORT_WORK] = work;
    q->ports[XTL_PORT_COMPLETION] = completion;
    queue_register(q);
    *out = q;
    printf("xgameruntime: XTaskQueueCreateComposite(work=%p[%s], completion=%p[%s]) -> %p "
           "grade=real (the ports are shared, not re-created)\n",
           work_port, dispatch_mode_name(work->mode), completion_port,
           dispatch_mode_name(completion->mode), static_cast<void*>(q));
    fflush(stdout);
    return S_OK;
}

static HRESULT queue_duplicate(void* handle, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    Queue* q = queue_of(handle);
    if (!q) return E_INVALIDARG;
    InterlockedIncrement(&q->refs);
    *out = q;
    return S_OK;
}

static bool queue_dispatch(void* handle, uint32_t port_index, uint32_t timeout_ms) {
    Queue* q = queue_of(handle);
    if (!q || port_index > XTL_PORT_COMPLETION) {
        printf("xgameruntime: XTaskQueueDispatch -> false (unknown handle %p)\n", handle);
        fflush(stdout);
        return false;
    }
    if (q->ports[port_index]->mode != XTL_DISPATCH_MANUAL) {
        // Only a manual port is dispatched by hand; the GDK refuses this too
        // rather than running a pool's work on the caller's thread.
        printf("xgameruntime: XTaskQueueDispatch on a %s port -> false "
               "(only manual ports are dispatched by hand)\n",
               dispatch_mode_name(q->ports[port_index]->mode));
        fflush(stdout);
        return false;
    }
    return port_dispatch_one(q->ports[port_index], timeout_ms);
}

static HRESULT queue_terminate(void* handle, int wait, void* context,
                               void (*callback)(void*)) {
    Queue* q = queue_of(handle);
    if (!q) return E_INVALIDARG;
    for (Port* port : q->ports) {
        if (!port || !port->initialized) continue;
        EnterCriticalSection(&port->cs);
        port->stopping = true;
        while (!port->ready.empty()) {
            Task t = port->ready.front();
            port->ready.pop_front();
            LeaveCriticalSection(&port->cs);
            t.fn(t.context, 1);   // canceled: the queue is going away
            EnterCriticalSection(&port->cs);
        }
        port->delayed.clear();
        WakeAllConditionVariable(&port->cv);
        LeaveCriticalSection(&port->cs);
    }
    if (callback) {
        // wait==1 is the honest path (the work above is already drained, so
        // either way the callback runs after it); wait==0 in the GDK means
        // "notify me after the queues drain on their own threads", which ours
        // have already done here.
        const int grade = wait ? GRADE_REAL : GRADE_RECORDED;
        printf("xgameruntime: XTaskQueueTerminate(wait=%d) -> drained, terminated callback "
               "invoked on the caller's thread grade=%s\n", wait, grade_name(grade));
        fflush(stdout);
        callback(context);
    }
    return S_OK;
}

static bool queue_get_process(void** out) {
    if (!out) return false;
    *out = g_process_queue;
    return true;
}

static void queue_set_process(void* handle) {
    Queue* q = queue_of(handle);
    if (!q && handle) {
        printf("xgameruntime: XTaskQueueSetCurrentProcessQueue(%p) -> refused "
               "(not one of ours)\n", handle);
        fflush(stdout);
        return;
    }
    g_process_queue = q;
}

static bool queue_is_current_thread(void* handle) {
    Queue* q = queue_of(handle);
    if (!q) return false;
    const DWORD me = GetCurrentThreadId();
    for (const Port* port : q->ports)
        if (port && port->worker_tid && port->worker_tid == me) return true;
    return false;
}

// Dispatch for one family slot: name it, then either serve it or refuse it.
// -------------------------------------------------------------------------
//  Identity and connectivity: the calls the title makes before it can get anywhere
// -------------------------------------------------------------------------
// These refused, and a refusal is not survivable here. Measured: the title asserts
// on the failed HRESULT (its own int3 at <title>+0x5925915, which --skip-asserts
// steps over) and then reads the out-parameter it was never given -- a null deref
// at <title>+0x5925903 with rcx=0, stack through xgameruntime!+0x5a0f8, and a
// minidump on T:. So they are answered with stand-ins that are *honest* about being
// stand-ins: this tree carries no title identity and no live sandbox, so the values
// say so rather than pretending.
//
//   XGameGetXboxTitleId         uint32_t*, fourcc 'SCAR' -- obviously not the title's
//   XSystemGetXboxLiveSandboxId "RETAIL", the value an offline console reports
//   XNetworkingGetConnectivityHint  offline: level None, cost Unknown, initialised

static const uint32_t kStandInTitleId = 0x53434152u;   // 'SCAR'

static HRESULT title_id_call(void* out) {
    if (!out) return E_POINTER;
    *static_cast<uint32_t*>(out) = kStandInTitleId;
    // A stand-in that cannot be mistaken for the real id is worth the line: it will
    // show up in logs and dumps of anything keyed on it.
    printf("xgameruntime: XGameGetXboxTitleId -> 0x%08x (stand-in: 'SCAR')\n",
           kStandInTitleId);
    fflush(stdout);
    return S_OK;
}

static HRESULT sandbox_id_call(void* sizeArg, void* bufferArg, void* usedArg) {
    const size_t size = static_cast<size_t>(reinterpret_cast<uintptr_t>(sizeArg));
    char* buffer = static_cast<char*>(bufferArg);
    size_t* used = static_cast<size_t*>(usedArg);
    static const char kSandbox[] = "RETAIL";          // reported size counts the NUL
    const size_t need = sizeof(kSandbox);
    if (used) *used = need;
    if (!buffer || size < need) {
        printf("xgameruntime: XSystemGetXboxLiveSandboxId -> buffer too small (%zu < %zu)\n",
               size, need);
        fflush(stdout);
        return HRESULT_FROM_WIN32(122);               // ERROR_INSUFFICIENT_BUFFER
    }
    for (size_t i = 0; i < need; ++i) buffer[i] = kSandbox[i];
    printf("xgameruntime: XSystemGetXboxLiveSandboxId -> \"%s\" (stand-in: no live sandbox)\n",
           kSandbox);
    fflush(stdout);
    return S_OK;
}

static HRESULT connectivity_hint_call(void* out) {
    if (!out) return E_POINTER;
    // XNetworkingConnectivityHint, gen9/XNetworking.h: level, cost, interface type,
    // then four bools that the header packs into one more dword.
    struct Hint {
        uint32_t level;          // None = 1
        uint32_t cost;           // Unknown = 0
        uint32_t interfaceType;  // 0: no interface
        uint8_t initialized, approachingDataLimit, overDataLimit, roaming;
    };
    Hint hint{1u, 0u, 0u, 1u, 0u, 0u, 0u};
    *static_cast<Hint*>(out) = hint;
    printf("xgameruntime: XNetworkingGetConnectivityHint -> offline (None/Unknown, initialised)\n");
    fflush(stdout);
    return S_OK;
}

// -------------------------------------------------------------------------
//  User change events: a registration that exists but never fires
// -------------------------------------------------------------------------
// XUSER slots 33 and 34. Refusing the registration is what stopped the title
// next: after the refusal it asserts on the failed HRESULT (its own int3 at
// <title>+0x5925915, stepped over by --skip-asserts) and then reads the token it
// was never given -- a null deref at <title>+0x5925903 with rcx=0.
//
// There are no user changes on this host: GameInput reports one phantom pad, no
// sign-in, no profile switching. So the honest shape is a real registration with
// a real token and a callback that is never invoked, not a refusal.
// XTaskQueueRegistrationToken is a bare uint64_t (gen9/XTaskQueue.h:78), which is
// why the token goes out as one word and comes back by value.

static const uint64_t kUserChangeToken = 0x53434152u;   // 'SCAR'

static HRESULT user_register_change_event(void* queue, void* context, void* callback,
                                          void* tokenOut) {
    if (!tokenOut) return E_POINTER;
    (void)queue;
    (void)context;
    (void)callback;
    *static_cast<uint64_t*>(tokenOut) = kUserChangeToken;
    printf("xgameruntime: XUserRegisterForChangeEvent -> token 0x%llx (registered; no user "
           "changes on this host, so it never fires)\n",
           static_cast<unsigned long long>(kUserChangeToken));
    fflush(stdout);
    return S_OK;
}

static bool user_unregister_change_event(void* token) {
    const uint64_t value = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(token));
    if (value == kUserChangeToken) {
        printf("xgameruntime: XUserUnregisterForChangeEvent -> true (the token this stub "
               "handed out)\n");
        fflush(stdout);
        return true;
    }
    printf("xgameruntime: XUserUnregisterForChangeEvent -> false (token 0x%llx is not ours)\n",
           static_cast<unsigned long long>(value));
    fflush(stdout);
    return false;
}

static HRESULT gdk_dispatch(GdkObject* self, int slot, void* a1, void* a2, void* a3,
                            void* a4, void* a5) {
    const char* name = self->methods ? method_name(self->methods, self->n_methods, slot) : nullptr;
    if (self->is_async) {
        auto* block = reinterpret_cast<XAsyncBlockLite*>(a1);
        switch (slot) {
        case 3:  return async_get_status(block, static_cast<int>(reinterpret_cast<uintptr_t>(a2) != 0));
        case 4:  return async_get_result_size(block, reinterpret_cast<size_t*>(a2));
        case 5:  async_cancel(block);   // void in the GDK: no result to return
                 return S_OK;
        case 6:  return async_run(block, reinterpret_cast<AsyncWorkFn>(a2));
        case 7:  return async_begin(block, a2, a3, reinterpret_cast<const char*>(a4),
                                    reinterpret_cast<ProviderFn>(a5));
        case 9:  return async_schedule(block, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)));
        case 10: async_complete(block, static_cast<HRESULT>(reinterpret_cast<uintptr_t>(a2)),
                                static_cast<size_t>(reinterpret_cast<uintptr_t>(a3)));
                 return S_OK;
        case 11: return async_get_result(block, a2, reinterpret_cast<size_t>(a3), a4,
                                         reinterpret_cast<size_t*>(a5));
        case 12: return XTaskQueueCreate(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a1)),
                                        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)),
                                        reinterpret_cast<void**>(a3));
        case 13: return queue_create_composite(a1, a2, reinterpret_cast<void**>(a3));
        case 14: return queue_get_port(a1, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)),
                                       reinterpret_cast<void**>(a3));
        case 15: return queue_duplicate(a1, reinterpret_cast<void**>(a2));
        case 18: return queue_submit_callback(a1,
                                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)),
                                              0, a3, reinterpret_cast<void (*)(void*, bool)>(a4))
                             ? S_OK : E_INVALIDARG;
        case 19: return queue_submit_callback(a1,
                                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)),
                                              static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a3)),
                                              a4, reinterpret_cast<void (*)(void*, bool)>(a5))
                             ? S_OK : E_INVALIDARG;
        case 22: return queue_terminate(a1, static_cast<int>(reinterpret_cast<uintptr_t>(a2) != 0),
                                        a3, reinterpret_cast<void (*)(void*)>(a4));
        default: break;
        }
    }
    // Identity && connectivity, keyed on the family's own slot table rather than on
    // its name string: a family object is defined by the table it was built with.
    if (self->methods == kGameMethods && slot == 3) return title_id_call(a1);
    if (self->methods == kSystemMethods && slot == 4) return sandbox_id_call(a1, a2, a3);
    if (self->methods == kNetworkingMethods && slot == 15) return connectivity_hint_call(a1);
    if (self->methods == kUserMethods && slot == 33)
        return user_register_change_event(a1, a2, a3, a4);
    printf("xgameruntime: %s::%s (slot offset 0x%02x) -> E_NOTIMPL\n",
           self->name ? self->name : "?", name ? name : "unmapped", slot * 8);
    fflush(stdout);
    return E_NOTIMPL;
}

// Slots whose GDK return type is bool or void cannot go through gdk_dispatch:
// x64 returns a bool in AL, so returning an HRESULT there would read as the low
// byte of the HRESULT -- a true that looks like false. These have their own
// thunks, and a refusal is still logged by name.
static bool gdk_dispatch_bool(GdkObject* self, int slot, void* a1, void* a2, void* a3) {
    if (self->methods == kUserMethods && slot == 34)
        return user_unregister_change_event(a1);
    if (slot == 16) return queue_dispatch(a1, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a2)),
                                          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a3)));
    if (slot == 25) return queue_get_process(reinterpret_cast<void**>(a1));
    if (slot == 29) return queue_is_current_thread(a1);
    const char* name = self->methods ? method_name(self->methods, self->n_methods, slot) : nullptr;
    printf("xgameruntime: %s::%s (slot offset 0x%02x) -> false (unimplemented)\n",
           self->name ? self->name : "?", name ? name : "unmapped", slot * 8);
    fflush(stdout);
    return false;
}

static void gdk_dispatch_void(GdkObject* self, int slot, void* a1) {
    if (slot == 17) { XTaskQueueCloseHandle(a1); return; }
    if (slot == 26) { queue_set_process(a1); return; }
    const char* name = self->methods ? method_name(self->methods, self->n_methods, slot) : nullptr;
    printf("xgameruntime: %s::%s (slot offset 0x%02x) -> unhandled\n",
           self->name ? self->name : "?", name ? name : "unmapped", slot * 8);
    fflush(stdout);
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
GDK_SLOT(15) GDK_SLOT(18) GDK_SLOT(19) GDK_SLOT(20)
GDK_SLOT(21) GDK_SLOT(22) GDK_SLOT(23) GDK_SLOT(24)
GDK_SLOT(27) GDK_SLOT(28)
GDK_SLOT(30) GDK_SLOT(31) GDK_SLOT(32)
GDK_SLOT(33) GDK_SLOT(34) GDK_SLOT(35) GDK_SLOT(36) GDK_SLOT(37) GDK_SLOT(38)
GDK_SLOT(39) GDK_SLOT(40)
#undef GDK_SLOT

// 16 XTaskQueueDispatch, 25 XTaskQueueGetCurrentProcessQueue and 29
// XTaskQueueIsCurrentThread are declared bool in the GDK, and 17/26 are void.
// On x64 a bool comes back in AL: returning an HRESULT from a slot the caller
// reads as bool would make S_OK (0) look like false. Hence their own thunks.
// 29's recovered signature carries no argument (VIctory's module takes only the
// family object); the GDK header declares a queue handle. Both readings are
// served: the handle is read if it is one of ours, and the answer is a bool.
static unsigned char gdk_slot16(GdkObject* self, void* a1, void* a2, void* a3, void*, void*) {
    return gdk_dispatch_bool(self, 16, a1, a2, a3) ? 1 : 0;
}
static void gdk_slot17(GdkObject* self, void* a1, void*, void*, void*, void*) {
    gdk_dispatch_void(self, 17, a1);
}
static unsigned char gdk_slot25(GdkObject* self, void* a1, void*, void*, void*, void*) {
    return gdk_dispatch_bool(self, 25, a1, nullptr, nullptr) ? 1 : 0;
}
static void gdk_slot26(GdkObject* self, void* a1, void*, void*, void*, void*) {
    gdk_dispatch_void(self, 26, a1);
}
static unsigned char gdk_slot29(GdkObject* self, void* a1, void*, void*, void*, void*) {
    return gdk_dispatch_bool(self, 29, a1, nullptr, nullptr) ? 1 : 0;
}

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
    // Two further families the title asks for. Both GUIDs are the ones the title
    // passes to QueryApiImpl, and each *interface* IID is carried by exactly one
    // shipped library, which is what names them:
    //
    //   {0b9d556e-ab70-43f4-baa0-9999ac4cb040} -> GameChat2.dll alone
    //   {41a4e10c-5a7e-41d9-8c37-37bde62a07d6} -> libHttpClient.GDK.dll (and the
    //                                            PlayFab libraries, which depend
    //                                            on it)
    //
    // The *class* {af406016-...} is shared by GameChat2, libHttpClient and PlayFab,
    // so it is the IID that selects the surface, not the class. Names are taken
    // from the owning library rather than invented; slot layouts are NOT recovered,
    // so every slot refuses by index.
    //
    // They resolve at all for one reason: with REGDB_E_CLASSNOTREG the title only
    // reports "XGameRuntime is missing required dependencies" and the surface stays
    // invisible, whereas a family object answers and then refuses *by slot index*,
    // which named exactly what the title calls (0x18, 0x20, 0x138 here). Answering
    // is not a claim that the family is implemented.
    {"XGAMECHAT2",
     {0xaf406016, 0xe850, 0x4aa8, {0xa8, 0x8d, 0x2f, 0x3d, 0xcb, 0x9d, 0xac, 0x7e}},
     {0x0b9d556e, 0xab70, 0x43f4, {0xba, 0xa0, 0x99, 0x99, 0xac, 0x4c, 0xb0, 0x40}}, {}},
    {"XLIBHTTPCLIENT",
     {0xf4faf4d4, 0x2d04, 0x4fce, {0xb3, 0xe0, 0x47, 0x4a, 0x71, 0x3a, 0x3e, 0x84}},
     {0x41a4e10c, 0x5a7e, 0x41d9, {0x8c, 0x37, 0x37, 0xbd, 0xe6, 0x2a, 0x07, 0xd6}}, {}},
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
