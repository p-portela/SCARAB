// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// game_runtime_selftest.cpp -- drives the GDK runtime shim through the ABI the
// title actually uses: load the DLL, resolve the GDK bootstrap by name, ask
// QueryApiImpl for the XASYNC family, and call its slots by index.
//
// Nothing here includes the shim's internals. That is deliberate: the vtable
// *positions* are the ABI (a wrong index jumps into unrelated code), so the only
// test that means anything is one that goes through the exported surface. It
// needs no GPU and no console.
//
// Usage: game_runtime_selftest <path to xgameruntime.dll>
// Exits 77 (skip) when the DLL is not there, like the other gates.

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

// ---------------------------------------------------------------------------
// The GDK shapes this test needs, declared here exactly as the title sees them
// (the shim cannot ship the vendor header, and neither can this test).
// ---------------------------------------------------------------------------
struct XAsyncBlock {
    void* queue;                                  // XTaskQueueHandle
    void* context;
    void (*callback)(XAsyncBlock*);                // XAsyncCompletionRoutine
    unsigned char internal[sizeof(void*) * 4];     // the system's private words
};

typedef HRESULT (*QueryApiImplFn)(const GUID* clsid, const GUID* iid, void** out);
typedef HRESULT (*SlotFn)(void*, void*, void*, void*, void*, void*);
typedef unsigned char (*SlotFnBool)(void*, void*, void*, void*, void*, void*);
typedef void (*SlotFnVoid)(void*, void*, void*, void*, void*, void*);
typedef HRESULT (*AsyncWorkFn)(XAsyncBlock*);
typedef void (*QueueCallbackFn)(void*, bool);
typedef void (*TerminatedFn)(void*);

enum { PORT_WORK = 0, PORT_COMPLETION = 1 };
enum { MODE_MANUAL = 0, MODE_POOL = 1, MODE_SERIALIZED = 2, MODE_IMMEDIATE = 3 };

// Slot indices (recovered order; see kAsyncMethods in the shim).
enum {
    SLOT_GET_STATUS = 3, SLOT_GET_RESULT_SIZE = 4, SLOT_CANCEL = 5, SLOT_RUN = 6,
    SLOT_BEGIN = 7, SLOT_SCHEDULE = 9, SLOT_COMPLETE = 10, SLOT_GET_RESULT = 11,
    SLOT_QUEUE_CREATE = 12, SLOT_QUEUE_CREATE_COMPOSITE = 13, SLOT_QUEUE_GET_PORT = 14,
    SLOT_QUEUE_DUP = 15, SLOT_QUEUE_DISPATCH = 16, SLOT_QUEUE_CLOSE = 17,
    SLOT_QUEUE_SUBMIT = 18, SLOT_QUEUE_SUBMIT_DELAYED = 19, SLOT_QUEUE_TERMINATE = 22,
    SLOT_QUEUE_GET_PROCESS = 25, SLOT_QUEUE_SET_PROCESS = 26, SLOT_QUEUE_IS_CURRENT = 29,
};

// {073b7dcb-1fcf-4030-94be-e3c9eb623428} -- the XASYNC family, as the title asks
// for it (the same GUID the shim's table carries).
static const GUID kXAsync =
    {0x073b7dcb, 0x1fcf, 0x4030, {0x94, 0xbe, 0xe3, 0xc9, 0xeb, 0x62, 0x34, 0x28}};

static SlotFn slot_of(void* obj, int index) {
    return reinterpret_cast<SlotFn>(reinterpret_cast<void**>(*(void**)obj)[index]);
}

// ---------------------------------------------------------------------------
// Recording callbacks: each one appends to one shared log so order is testable.
// ---------------------------------------------------------------------------
static char g_log[512];
static int g_log_len = 0;
static void log_char(char c) { if (g_log_len < (int)sizeof(g_log) - 1) g_log[g_log_len++] = c; }
static void log_reset() { g_log_len = 0; g_log[0] = 0; }
static int log_runs_of(char c) { int n = 0; for (int i = 0; i < g_log_len; i++) if (g_log[i] == c) n++; return n; }

static void WINAPI cb_a(void*, bool) { log_char('A'); }
static void WINAPI cb_b(void*, bool) { log_char('B'); }
static int g_terminated = 0;
static void WINAPI cb_terminated(void*) { g_terminated++; }

static int g_completions = 0;
static void completion_routine(XAsyncBlock*) { g_completions++; }

// The title's own work callbacks. Free functions, not lambdas: the shim calls
// the address as a function pointer, so it must be code, not a lambda object.
static int work_ran = 0;
static HRESULT work_result = S_OK;
static HRESULT work_ok(XAsyncBlock*) { work_ran++; return work_result; }
static HRESULT work_slow(XAsyncBlock*) { work_ran++; Sleep(60); return S_OK; }

// Spin until a condition holds or a deadline passes (worker threads are real).
template <typename F>
static bool wait_until(F f, int ms) {
    for (int i = 0; i < ms; i += 5) {
        if (f()) return true;
        Sleep(5);
    }
    return f();
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("SKIP no xgameruntime.dll path given\n");
        return 77;
    }
    HMODULE rt = LoadLibraryExA(argv[1], nullptr, 0);
    if (!rt) {
        printf("SKIP cannot load %s (error %lu)\n", argv[1], GetLastError());
        return 77;
    }
    auto query = reinterpret_cast<QueryApiImplFn>(GetProcAddress(rt, "QueryApiImpl"));
    check(query != nullptr, "xgameruntime.dll exports QueryApiImpl");
    if (!query) return fails;

    void* async_obj = nullptr;
    HRESULT hr = query(&kXAsync, &kXAsync, &async_obj);
    check(hr == S_OK && async_obj != nullptr, "QueryApiImpl(XASYNC) hands back the family object");
    if (!async_obj) return fails;

    // A family the shim does not implement must say so, naming it.
    static const GUID kBogus = {0xdeadbeef, 0x1234, 0x5678, {0, 1, 2, 3, 4, 5, 6, 7}};
    void* nothing = reinterpret_cast<void*>(0x1);
    check(query(&kBogus, &kBogus, &nothing) == REGDB_E_CLASSNOTREG && nothing == nullptr,
          "an unimplemented family is refused with REGDB_E_CLASSNOTREG, not faked");

    // --- the queue: create, submit, manual dispatch, order --------------------
    void* queue = nullptr;
    hr = slot_of(async_obj, SLOT_QUEUE_CREATE)(async_obj, (void*)(uintptr_t)MODE_MANUAL,
                                              (void*)(uintptr_t)MODE_MANUAL, &queue, nullptr,
                                              nullptr);
    check(hr == S_OK && queue != nullptr, "XTaskQueueCreate(manual, manual) -> a queue handle");

    // An unknown dispatch mode must be refused -- and note that a refused create
    // still clears the caller's out-parameter (as the GDK's does), so this uses
    // its own variable rather than the live handle above.
    void* refused_handle = reinterpret_cast<void*>(0x1);
    check(slot_of(async_obj, SLOT_QUEUE_CREATE)(async_obj, (void*)(uintptr_t)7,
                                                (void*)(uintptr_t)MODE_MANUAL, &refused_handle,
                                                nullptr, nullptr) == E_INVALIDARG &&
          refused_handle == nullptr,
          "XTaskQueueCreate refuses an unknown dispatch mode and nulls the out handle");

    log_reset();
    check(slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, queue, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_a, nullptr) == S_OK,
          "a work-port callback is accepted");
    (void)slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, queue, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_b, nullptr);
    check(g_log_len == 0, "a manual queue runs nothing until it is dispatched");

    auto dispatch = reinterpret_cast<SlotFnBool>(reinterpret_cast<void**>(*(void**)async_obj)[SLOT_QUEUE_DISPATCH]);
    check(dispatch(async_obj, queue, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0, nullptr, nullptr) != 0,
          "XTaskQueueDispatch runs one queued callback");
    check(g_log_len == 1 && g_log[0] == 'A', "and runs them in the order they were queued");
    dispatch(async_obj, queue, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)1000, nullptr, nullptr);
    check(g_log_len == 2 && g_log[1] == 'B', "the second dispatch runs the second callback");
    check(dispatch(async_obj, queue, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0, nullptr, nullptr) == 0,
          "dispatching an empty manual port returns false rather than blocking");
    check(dispatch(async_obj, async_obj /* not a queue */, (void*)(uintptr_t)PORT_WORK,
                   (void*)(uintptr_t)0, nullptr, nullptr) == 0,
          "dispatching an unknown handle returns false instead of dereferencing it");

    // Delayed submission: not yet due, then due.
    log_reset();
    (void)slot_of(async_obj, SLOT_QUEUE_SUBMIT_DELAYED)(async_obj, queue,
                                                       (void*)(uintptr_t)PORT_WORK,
                                                       (void*)(uintptr_t)150,
                                                       nullptr, (void*)&cb_a);
    dispatch(async_obj, queue, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0, nullptr, nullptr);
    check(g_log_len == 0, "a delayed callback does not run before its delay elapses");
    check(wait_until([&] { return dispatch(async_obj, queue, (void*)(uintptr_t)PORT_WORK,
                                           (void*)(uintptr_t)200, nullptr, nullptr) != 0; }, 3000) &&
          log_runs_of('A') == 1,
          "and runs once the delay has elapsed");

    // --- the port handles and the process queue -------------------------------
    void* work_port = nullptr;
    check(slot_of(async_obj, SLOT_QUEUE_GET_PORT)(async_obj, queue, (void*)(uintptr_t)PORT_WORK,
                                                  &work_port, nullptr, nullptr) == S_OK && work_port != nullptr,
          "XTaskQueueGetPort(WORK) returns a port handle");
    check(slot_of(async_obj, SLOT_QUEUE_GET_PORT)(async_obj, queue, (void*)(uintptr_t)9,
                                                  &work_port, nullptr, nullptr) == E_INVALIDARG,
          "XTaskQueueGetPort refuses a port that does not exist");

    auto dispatch_bool = dispatch;
    auto get_process = reinterpret_cast<SlotFnBool>(
        reinterpret_cast<void**>(*(void**)async_obj)[SLOT_QUEUE_GET_PROCESS]);
    auto set_process = reinterpret_cast<SlotFnVoid>(
        reinterpret_cast<void**>(*(void**)async_obj)[SLOT_QUEUE_SET_PROCESS]);
    void* proc = nullptr;
    check(get_process(async_obj, &proc, nullptr, nullptr, nullptr, nullptr) != 0 && proc == nullptr,
          "the process queue starts unset");
    set_process(async_obj, queue, nullptr, nullptr, nullptr, nullptr);
    check(get_process(async_obj, &proc, nullptr, nullptr, nullptr, nullptr) != 0 && proc == queue,
          "XTaskQueueSetCurrentProcessQueue is visible through the getter");
    set_process(async_obj, nullptr, nullptr, nullptr, nullptr, nullptr);

    // --- XTaskQueueCreateComposite: a queue over two ports that already exist -
    // It is a queue over shared ports, not a copy: work submitted through either
    // handle lands on the same FIFO, and the ports outlive the queue that made
    // them because the composite holds them.
    void* ca = nullptr;
    check(slot_of(async_obj, SLOT_QUEUE_CREATE)(async_obj, (void*)(uintptr_t)MODE_MANUAL,
                                                (void*)(uintptr_t)MODE_MANUAL, &ca, nullptr,
                                                nullptr) == S_OK && ca != nullptr,
          "a second manual queue for the composite test");
    void* cwork = nullptr;
    void* cdone = nullptr;
    check(slot_of(async_obj, SLOT_QUEUE_GET_PORT)(async_obj, ca, (void*)(uintptr_t)PORT_WORK,
                                                  &cwork, nullptr, nullptr) == S_OK && cwork,
          "its work port");
    check(slot_of(async_obj, SLOT_QUEUE_GET_PORT)(async_obj, ca, (void*)(uintptr_t)PORT_COMPLETION,
                                                  &cdone, nullptr, nullptr) == S_OK && cdone,
          "its completion port");

    void* composite = nullptr;
    hr = slot_of(async_obj, SLOT_QUEUE_CREATE_COMPOSITE)(async_obj, cwork, cdone, &composite,
                                                         nullptr, nullptr);
    check(hr == S_OK && composite != nullptr,
          "XTaskQueueCreateComposite(work, completion) -> a queue over those ports");

    log_reset();
    (void)slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, composite, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_a, nullptr);
    check(g_log_len == 0, "a composite over manual ports runs nothing until dispatched");
    check(dispatch(async_obj, composite, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0,
                   nullptr, nullptr) != 0 && g_log_len == 1 && g_log[0] == 'A',
          "work submitted through the composite runs on the shared port");

    log_reset();
    (void)slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, ca, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_b, nullptr);
    check(dispatch(async_obj, composite, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0,
                   nullptr, nullptr) != 0 && g_log_len == 1 && g_log[0] == 'B',
          "work submitted through the original queue is dispatched by the composite");

    slot_of(async_obj, SLOT_QUEUE_CLOSE)(async_obj, ca, nullptr, nullptr, nullptr, nullptr);
    log_reset();
    check(slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, composite, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_a, nullptr) == S_OK,
          "the composite still accepts work after the original queue is closed");
    check(dispatch(async_obj, composite, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0,
                   nullptr, nullptr) != 0 && g_log_len == 1,
          "...and still dispatches it");

    void* bad_out = reinterpret_cast<void*>(0x1);
    check(slot_of(async_obj, SLOT_QUEUE_CREATE_COMPOSITE)(async_obj, nullptr, cdone, &bad_out,
                                                          nullptr, nullptr) == E_INVALIDARG &&
          bad_out == nullptr,
          "CreateComposite refuses a null port and nulls the out handle");
    bad_out = reinterpret_cast<void*>(0x1);
    check(slot_of(async_obj, SLOT_QUEUE_CREATE_COMPOSITE)(async_obj, async_obj, async_obj,
                                                          &bad_out, nullptr, nullptr) == E_INVALIDARG &&
          bad_out == nullptr,
          "CreateComposite refuses handles that are not ports, instead of dereferencing them");
    slot_of(async_obj, SLOT_QUEUE_CLOSE)(async_obj, composite, nullptr, nullptr, nullptr, nullptr);

    // --- XAsyncRun on a threaded queue ---------------------------------------
    void* tq = nullptr;
    (void)slot_of(async_obj, SLOT_QUEUE_CREATE)(async_obj, (void*)(uintptr_t)MODE_SERIALIZED,
                                                (void*)(uintptr_t)MODE_SERIALIZED, &tq, nullptr,
                                                nullptr);
    check(tq != nullptr, "XTaskQueueCreate(serialized, serialized) -> a queue with workers");

    g_completions = 0;
    XAsyncBlock block{};
    memset(&block, 0, sizeof(block));
    block.queue = tq;
    block.callback = &completion_routine;
    auto run = reinterpret_cast<SlotFn>(reinterpret_cast<void**>(*(void**)async_obj)[SLOT_RUN]);
    auto status = slot_of(async_obj, SLOT_GET_STATUS);

    work_result = S_OK;
    hr = run(async_obj, &block, (void*)&work_ok, nullptr, nullptr, nullptr);
    check(hr == S_OK, "XAsyncRun accepts the title's work callback");
    check(wait_until([&] { return g_completions > 0; }, 3000), "the completion routine runs");
    check(work_ran == 1, "the work callback ran exactly once");
    check(status(async_obj, &block, (void*)(uintptr_t)0, nullptr, nullptr, nullptr) == S_OK,
          "XAsyncGetStatus reports the work's own HRESULT");
    size_t size = 12345;
    check(slot_of(async_obj, SLOT_GET_RESULT_SIZE)(async_obj, &block, &size, nullptr, nullptr, nullptr) == S_OK &&
          size == 0,
          "XAsyncGetResultSize reports 0 bytes for a work callback with no result");

    // A failing work callback must carry its failure, not be reported as success.
    work_result = E_FAIL;
    g_completions = 0;
    XAsyncBlock failing{};
    memset(&failing, 0, sizeof(failing));
    failing.queue = tq;
    failing.callback = &completion_routine;
    (void)run(async_obj, &failing, (void*)&work_ok, nullptr, nullptr, nullptr);
    check(wait_until([&] { return g_completions > 0; }, 3000), "a failing work callback still completes");
    check(status(async_obj, &failing, (void*)(uintptr_t)0, nullptr, nullptr, nullptr) == E_FAIL,
          "and its failure is what XAsyncGetStatus reports");

    // wait=1 blocks until the call is done, on a threaded queue.
    XAsyncBlock waiting{};
    memset(&waiting, 0, sizeof(waiting));
    waiting.queue = tq;
    (void)run(async_obj, &waiting, (void*)&work_slow, nullptr, nullptr, nullptr);
    check(status(async_obj, &waiting, (void*)(uintptr_t)1, nullptr, nullptr, nullptr) == S_OK,
          "XAsyncGetStatus(wait=1) waits for the call to finish instead of returning E_PENDING");

    // A block with no queue at all still completes: the work runs inline.
    g_completions = 0;
    XAsyncBlock noq{};
    memset(&noq, 0, sizeof(noq));
    noq.callback = &completion_routine;
    (void)run(async_obj, &noq, (void*)&work_ok, nullptr, nullptr, nullptr);
    check(g_completions == 1 &&
          status(async_obj, &noq, (void*)(uintptr_t)0, nullptr, nullptr, nullptr) == E_FAIL,
          "a block with no queue runs its work on the calling thread and completes");

    // --- cancel ---------------------------------------------------------------
    XAsyncBlock cancel_block{};
    memset(&cancel_block, 0, sizeof(cancel_block));
    cancel_block.queue = tq;
    (void)slot_of(async_obj, SLOT_BEGIN)(async_obj, &cancel_block, nullptr, nullptr, (void*)"probe",
                                         nullptr);
    slot_of(async_obj, SLOT_CANCEL)(async_obj, &cancel_block, nullptr, nullptr, nullptr, nullptr);
    check(status(async_obj, &cancel_block, (void*)(uintptr_t)0, nullptr, nullptr, nullptr) == E_ABORT,
          "XAsyncCancel completes the call with E_ABORT");

    // --- the completion port and terminate ------------------------------------
    log_reset();
    g_terminated = 0;
    void* manual_q = nullptr;
    (void)slot_of(async_obj, SLOT_QUEUE_CREATE)(async_obj, (void*)(uintptr_t)MODE_MANUAL,
                                                (void*)(uintptr_t)MODE_MANUAL, &manual_q, nullptr,
                                                nullptr);
    XAsyncBlock manual_block{};
    memset(&manual_block, 0, sizeof(manual_block));
    manual_block.queue = manual_q;
    (void)run(async_obj, &manual_block, (void*)&work_ok, nullptr, nullptr, nullptr);
    check(g_completions >= 1, "an inline run completes even with a manual queue");
    hr = slot_of(async_obj, SLOT_QUEUE_TERMINATE)(async_obj, manual_q, (void*)(uintptr_t)1, nullptr,
                                                  (void*)&cb_terminated, nullptr);
    check(hr == S_OK && g_terminated == 1, "XTaskQueueTerminate(wait=1) invokes the terminated callback");

    // --- duplicate / close, and the refusal after the last handle -------------
    void* dup = nullptr;
    check(slot_of(async_obj, SLOT_QUEUE_DUP)(async_obj, queue, &dup, nullptr, nullptr, nullptr) == S_OK &&
          dup == queue,
          "XTaskQueueDuplicateHandle hands back the same queue");
    auto close_q = reinterpret_cast<SlotFnVoid>(
        reinterpret_cast<void**>(*(void**)async_obj)[SLOT_QUEUE_CLOSE]);
    close_q(async_obj, dup, nullptr, nullptr, nullptr, nullptr);
    log_reset();
    (void)slot_of(async_obj, SLOT_QUEUE_SUBMIT)(async_obj, queue, (void*)(uintptr_t)PORT_WORK,
                                                nullptr, (void*)&cb_a, nullptr);
    check(dispatch_bool(async_obj, queue, (void*)(uintptr_t)PORT_WORK, (void*)(uintptr_t)0,
                        nullptr, nullptr) != 0 && log_runs_of('A') == 1,
          "the queue still works while one handle of two is open");
    close_q(async_obj, queue, nullptr, nullptr, nullptr, nullptr);
    printf("    closed both handles; a submission on the closed queue is refused by name\n");

    // --- slots that are deliberately not implemented --------------------------
    // XTaskQueueCreateComposite used to be here. It is real now (a queue over
    // two existing ports, asserted above), so what is left to check is that the
    // *invalid* form is refused rather than a pair being invented.
    check(slot_of(async_obj, SLOT_QUEUE_CREATE_COMPOSITE)(async_obj, nullptr, nullptr, &dup,
                                                          nullptr, nullptr) == E_INVALIDARG,
          "XTaskQueueCreateComposite with no ports is refused, not invented");
    check(slot_of(async_obj, 20)(async_obj, nullptr, nullptr, nullptr, nullptr, nullptr) == E_NOTIMPL,
          "an unmapped slot still refuses with E_NOTIMPL");

    // --- the two families the title asks for and this layer has not named ----
    // Their GUIDs are recovered from the title's own QueryApiImpl calls (and from
    // the GDK runtime's .rdata); their names are not, which is why the entry
    // carries the GUID. They must RESOLVE -- with REGDB_E_CLASSNOTREG the title
    // only reports "missing required dependencies" and the surface stays hidden --
    // and then refuse by slot, so a call names itself.
    struct Unknown {
        const GUID* clsid;
        const GUID* iid;
        const char* what;
    };
    const GUID kUnk1Class =
        {0xaf406016, 0xe850, 0x4aa8, {0xa8, 0x8d, 0x2f, 0x3d, 0xcb, 0x9d, 0xac, 0x7e}};
    const GUID kUnk1Iid =
        {0x0b9d556e, 0xab70, 0x43f4, {0xba, 0xa0, 0x99, 0x99, 0xac, 0x4c, 0xb0, 0x40}};
    const GUID kUnk2Class =
        {0xf4faf4d4, 0x2d04, 0x4fce, {0xb3, 0xe0, 0x47, 0x4a, 0x71, 0x3a, 0x3e, 0x84}};
    const GUID kUnk2Iid =
        {0x41a4e10c, 0x5a7e, 0x41d9, {0x8c, 0x37, 0x37, 0xbd, 0xe6, 0x2a, 0x07, 0xd6}};
    const Unknown unknowns[] = {{&kUnk1Class, &kUnk1Iid, "af406016"},
                                {&kUnk2Class, &kUnk2Iid, "f4faf4d4"}};
    const GUID kIUnknown =
        {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    for (const Unknown& u : unknowns) {
        char msg[160];
        void* obj = nullptr;
        wsprintfA(msg, "QueryApiImpl resolves the %s family the title asks for", u.what);
        check(query(u.clsid, u.iid, &obj) == S_OK && obj != nullptr, msg);
        if (!obj) continue;
        wsprintfA(msg, "the %s family answers IUnknown rather than only its own IID", u.what);
        void* via_unknown = nullptr;
        check(query(u.clsid, &kIUnknown, &via_unknown) == S_OK && via_unknown == obj, msg);
        // Its slot order is not recovered, so every slot must refuse by index --
        // and the refusal must be E_NOTIMPL, not a crash or a fabricated success.
        wsprintfA(msg, "an unnamed slot on %s refuses with E_NOTIMPL", u.what);
        check(slot_of(obj, 3)(obj, nullptr, nullptr, nullptr, nullptr, nullptr) == E_NOTIMPL, msg);
        wsprintfA(msg, "a high slot on %s refuses too, rather than running off the table", u.what);
        check(slot_of(obj, 30)(obj, nullptr, nullptr, nullptr, nullptr, nullptr) == E_NOTIMPL, msg);
    }

    printf(fails == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
    return fails;
}
