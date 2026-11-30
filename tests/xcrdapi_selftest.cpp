// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// xcrdapi_selftest.cpp -- drives the DirectStorage shim through the ABI the
// title actually uses: load xcrdapi.dll, resolve DStorageGetFactory by name,
// then call the returned object's slots *by index*.
//
// Nothing here includes the shim's internals. The vtable positions are the ABI
// -- the title reached slot 4 with a path and slot 8 with 32 MB at 0x1428c8c1e
// and 0x141d8e515 -- so slot order is asserted behaviourally: slot 4 must open
// a file, slot 8 must accept the staging-buffer enum. A wrong index lands in
// unrelated code and the behaviour check fails.
//
// The slot order itself comes from the console's own header
// (xbox/include/gen9/dstorage_xs.h, GDK 261000), not from this test:
//   IDStorageFactoryX2 : IUnknown, IDStorageFactoryX, IDStorageFactoryX1
//   0 QI 1 AddRef 2 Release 3 CreateQueue 4 OpenFile 5 CreateStatusArray
//   6 SetCpuAffinity 7 SetDebugFlags 8 SetStagingBufferSize 9 GetStats
//   10 CreateQueue1
//   IDStorageFileX : IUnknown
//   0 QI 1 AddRef 2 Release 3 Close 4 GetHandle
//
// Usage: xcrdapi_selftest <path to xcrdapi.dll>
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

typedef HRESULT (*GetFactoryFn)(const GUID*, void**);
typedef HRESULT (*Slot3Fn)(void*, void*, const GUID*, void**);
typedef HRESULT (*OpenFileFn)(void*, const wchar_t*, const GUID*, void**);
typedef HRESULT (*CreateStatusFn)(void*, uint32_t, const char*, const GUID*, void**);
typedef HRESULT (*SlotU64Fn)(void*, uint64_t);
typedef void (*SetDebugFn)(void*, uint32_t);
typedef HRESULT (*SlotU32Fn)(void*, uint32_t);
typedef void (*GetStatsFn)(void*, void*);
typedef ULONG (*UlFn)(void*);
typedef void (*VoidFn)(void*);
typedef HANDLE (*HandleFn)(void*);

enum { F_QI = 0, F_ADDREF = 1, F_RELEASE = 2, F_CREATE_QUEUE = 3, F_OPEN_FILE = 4,
       F_CREATE_STATUS = 5, F_SET_AFFINITY = 6, F_SET_DEBUG = 7, F_SET_STAGING = 8,
       F_GET_STATS = 9, F_CREATE_QUEUE1 = 10 };
enum { X_QI = 0, X_ADDREF = 1, X_RELEASE = 2, X_CLOSE = 3, X_GET_HANDLE = 4 };

// The three IIDs the title actually names, and the factory IIDs the shim must
// answer, straight from the console header.
static const GUID kIDStorageFactoryX2 =
    {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
static const GUID kIDStorageFactoryX1 =
    {0xc74c2a5b, 0x1e43, 0x46a5, {0xa2, 0x24, 0x91, 0x16, 0x35, 0x8e, 0x11, 0x18}};
static const GUID kIDStorageFactoryX =
    {0xfb3b54ac, 0xbf82, 0x463a, {0xb7, 0x77, 0x73, 0x19, 0x58, 0x37, 0x86, 0x4d}};
static const GUID kIDStorageFileX =
    {0x43704f9f, 0x27c6, 0x4a9f, {0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4}};
static const GUID kIDStorageQueueX =
    {0xa3f6649a, 0x8c2c, 0x4b3a, {0x8b, 0x6e, 0x10, 0x18, 0x6a, 0x04, 0xb9, 0xbc}};
static const GUID kIDStorageStatusArrayX =
    {0xcd66d752, 0x2786, 0x44f7, {0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b}};
static const GUID kIUnknown =
    {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID kBogusIID =
    {0xdeadbeef, 0x1234, 0x5678, {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}};

// ---------------------------------------------------------------------------
// A real file on disk, so "OpenFile is real" is testable by its bytes.
// ---------------------------------------------------------------------------
// Mirrors the console request layout the shim reads (gen9/dstorage_xs.h).
union DsOptions {
    struct {
        UINT64 ZlibDecompress : 1;
        UINT64 BcpackMode : 4;
        UINT64 SwizzleMode : 16;
        UINT64 DestinationIsPhysicalPages : 1;
        UINT64 SourceType : 1;
        UINT64 SourceIsPhysicalPages : 1;
        UINT64 Reserved : 40;
    };
    UINT64 AsUINT64;
};
struct DsRequest {
    DsOptions Options;
    union { void* Destination; struct { ULONG_PTR* DestinationPageArray; UINT16 DestinationPageOffset; }; };
    UINT32 DestinationSize;
    union { struct { void* File; UINT64 FileOffset; }; void* Source;
            struct { ULONG_PTR* SourcePageArray; UINT16 SourcePageOffset; }; };
    UINT32 SourceSize;
    UINT32 IntermediateSize;
    UINT64 CancellationTag;
    const char* Name;
};

typedef void (*EnqueueRequestFn)(void*, const DsRequest*);
typedef void (*EnqueueStatusFn)(void*, void*, UINT32);
typedef void (*SubmitFn)(void*);
typedef void (*CancelFn)(void*, UINT64, UINT64);
typedef void* (*ErrorEventFn)(void*);
typedef unsigned long (*ReleaseFn)(void*);
typedef bool (*StatusCompleteFn)(void*, UINT32);
typedef long (*StatusResultFn)(void*, UINT32);

static const char kBody[] = "SCARAB-G13: the bytes this gate wrote and read back.";
static wchar_t g_path[MAX_PATH];
static wchar_t g_missing[MAX_PATH];

static void make_fixture() {
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    wsprintfW(g_path, L"%sscarab-g13-%lu.bin", dir, GetCurrentProcessId());
    wsprintfW(g_missing, L"%sscarab-g13-absent-%lu.bin", dir, GetCurrentProcessId());
    DeleteFileW(g_missing);
    HANDLE h = CreateFileW(g_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        printf("FAIL cannot create the fixture file (error %lu)\n",
               (unsigned long)GetLastError());
        fails++;
        return;
    }
    DWORD wrote = 0;
    WriteFile(h, kBody, (DWORD)sizeof(kBody), &wrote, nullptr);
    CloseHandle(h);
}

int main(int argc, char** argv) {
    const char* dll = argc > 1 ? argv[1] : "xcrdapi.dll";
    HMODULE mod = LoadLibraryA(dll);
    if (!mod) {
        printf("SKIP  xcrdapi shim not loadable (%s)\n", dll);
        return 77;
    }
    GetFactoryFn get_factory =
        reinterpret_cast<GetFactoryFn>(GetProcAddress(mod, "DStorageGetFactory"));
    check(get_factory != nullptr, "DStorageGetFactory is exported by name");

    // ---- DStorageGetFactory(REFIID, void**) --------------------------------
    void* factory = nullptr;
    check(get_factory(nullptr, &factory) == E_INVALIDARG && factory == nullptr,
          "DStorageGetFactory(NULL riid) is E_INVALIDARG and nulls the out pointer");
    check(get_factory(&kIDStorageFactoryX2, nullptr) == E_POINTER,
          "DStorageGetFactory(NULL out) is E_POINTER");
    factory = nullptr;
    HRESULT hr = get_factory(&kIDStorageFactoryX2, &factory);
    check(hr == S_OK && factory != nullptr,
          "DStorageGetFactory(IDStorageFactoryX2) succeeds -- the exact IID the title asked for");
    if (!factory) {
        printf("RESULT: FAIL\n");
        return 1;
    }

    void** vt = *reinterpret_cast<void***>(factory);
    check(vt != nullptr, "the factory has a vtable");

    void* bogus = nullptr;
    check(get_factory(&kBogusIID, &bogus) == E_NOINTERFACE && bogus == nullptr,
          "an unknown factory IID is refused with E_NOINTERFACE, not answered");
    void* as_unknown = nullptr;
    check(get_factory(&kIUnknown, &as_unknown) == S_OK && as_unknown == factory,
          "IUnknown is answered and points at the same factory");
    void* q1 = nullptr;
    void* q2 = nullptr;
    void* q3 = nullptr;
    check(get_factory(&kIDStorageFactoryX, &q1) == S_OK &&
              get_factory(&kIDStorageFactoryX1, &q2) == S_OK &&
              get_factory(&kIDStorageFactoryX2, &q3) == S_OK && q1 == q2 && q2 == q3,
          "IDStorageFactoryX and X1 are answered, all aliases of one factory");

    // ---- the configuration slots the title calls ---------------------------
    auto set_staging = reinterpret_cast<SlotU32Fn>(vt[F_SET_STAGING]);
    check(set_staging(factory, 32u * 1048576u) == S_OK,
          "slot 8 (SetStagingBufferSize) accepts the 32 MB the title passes");
    auto set_affinity = reinterpret_cast<SlotU64Fn>(vt[F_SET_AFFINITY]);
    check(set_affinity(factory, 0xff) == S_OK,
          "slot 6 (SetCpuAffinity) accepts a mask");

    // ---- slot 3: a real queue, and the status array it completes against ---
    void* q = nullptr;
    auto create_queue = reinterpret_cast<Slot3Fn>(vt[F_CREATE_QUEUE]);
    check(create_queue(factory, nullptr, &kIDStorageQueueX, &q) == S_OK && q != nullptr,
          "slot 3 (CreateQueue) returns a real IDStorageQueueX");
    void* queue_x1 = nullptr;
    auto create_queue1 = reinterpret_cast<Slot3Fn>(vt[F_CREATE_QUEUE1]);
    check(create_queue1(factory, nullptr, &kIDStorageQueueX, &queue_x1) == S_OK && queue_x1 != nullptr,
          "slot 10 (CreateQueue1, X2's own) returns the same real queue");
    void* sa = nullptr;
    auto create_status = reinterpret_cast<CreateStatusFn>(vt[F_CREATE_STATUS]);
    check(create_status(factory, 64, "gate", &kIDStorageStatusArrayX, &sa) == S_OK && sa != nullptr,
          "slot 5 (CreateStatusArray) returns a real IDStorageStatusArrayX");
    auto qvt = *reinterpret_cast<void***>(q);
    auto svt = *reinterpret_cast<void***>(sa);
    auto enqueue_request = reinterpret_cast<EnqueueRequestFn>(qvt[3]);
    auto enqueue_status = reinterpret_cast<EnqueueStatusFn>(qvt[4]);
    auto submit = reinterpret_cast<SubmitFn>(qvt[6]);
    auto cancel = reinterpret_cast<CancelFn>(qvt[7]);
    auto queue_error_event = reinterpret_cast<ErrorEventFn>(qvt[9]);
    auto status_complete = reinterpret_cast<StatusCompleteFn>(svt[3]);
    auto status_result = reinterpret_cast<StatusResultFn>(svt[4]);

    make_fixture();
    auto open_file_q = reinterpret_cast<OpenFileFn>(vt[F_OPEN_FILE]);
    void* qfile = nullptr;
    check(open_file_q(factory, g_path, &kIDStorageFileX, &qfile) == S_OK && qfile != nullptr,
          "OpenFile for the queue's source file succeeds");

    // memory -> memory, then a status entry
    char dst[8] = {};
    DsRequest req{};
    req.Options.SourceType = 1;
    req.Destination = dst;
    req.DestinationSize = sizeof(dst);
    req.Source = const_cast<char*>("SCARAB!!");
    req.SourceSize = sizeof(dst);
    enqueue_request(q, &req);
    enqueue_status(q, static_cast<void*>(sa), 0);
    submit(q);
    check(status_complete(sa, 0) && status_result(sa, 0) == S_OK,
          "memory request completes and writes S_OK into the status array");
    check(memcmp(dst, "SCARAB!!", sizeof(dst)) == 0, "the bytes really arrive in the destination");

    // file -> memory at a non-zero offset
    char part[5] = {};
    DsRequest fq{};
    fq.Options.SourceType = 0;
    fq.Destination = part;
    fq.DestinationSize = sizeof(part);
    fq.File = qfile;
    fq.FileOffset = 7;
    fq.SourceSize = sizeof(part);
    enqueue_request(q, &fq);
    enqueue_status(q, static_cast<void*>(sa), 1);
    submit(q);
    check(status_result(sa, 1) == S_OK && memcmp(part, kBody + 7, sizeof(part)) == 0,
          "file request reads the file's own bytes at the offset it names");
    // the shim's file object owns the only handle; release it before the fixture
    // is reopened below, or the next create sees a sharing violation
    {
        auto file_vt = *reinterpret_cast<void***>(qfile);
        reinterpret_cast<ReleaseFn>(file_vt[2])(qfile);
    }

    // cancellation: a matching tag must skip the copy, and the status still lands
    char untouched[4] = {1, 2, 3, 4};
    DsRequest cq{};
    cq.Options.SourceType = 1;
    cq.Destination = untouched;
    cq.DestinationSize = sizeof(untouched);
    cq.Source = const_cast<char*>("XXXX");
    cq.SourceSize = sizeof(untouched);
    cq.CancellationTag = 0xAB;
    enqueue_request(q, &cq);
    cancel(q, 0xFF, 0xAB);
    enqueue_status(q, static_cast<void*>(sa), 2);
    submit(q);
    check(status_result(sa, 2) == S_OK && untouched[0] == 1,
          "a cancelled request completes without touching its destination");

    // a request this shim cannot honour: named refusal, and the error event fires
    char squeezed[4] = {};
    DsRequest zq = {};
    zq.Options.ZlibDecompress = 1;
    zq.Destination = squeezed;
    zq.DestinationSize = sizeof(squeezed);
    zq.Source = const_cast<char*>("aaaa");
    zq.SourceSize = sizeof(squeezed);
    enqueue_request(q, &zq);
    enqueue_status(q, static_cast<void*>(sa), 3);
    submit(q);
    check(status_result(sa, 3) == E_NOTIMPL,
          "a compressed request is refused by the queue, not silently copied");
    check(WaitForSingleObject(queue_error_event(q), 0) == WAIT_OBJECT_0,
          "the refused request signals the queue's error event");

    // ---- slot 4: OpenFile, against a real file ----------------------------
    make_fixture();
    auto open_file = reinterpret_cast<OpenFileFn>(vt[F_OPEN_FILE]);
    void* file = nullptr;
    hr = open_file(factory, g_path, &kIDStorageFileX, &file);
    check(hr == S_OK && file != nullptr,
          "slot 4 (OpenFile) opens a real file and returns an IDStorageFileX");

    if (file) {
        void** xvt = *reinterpret_cast<void***>(file);
        // GetHandle hands out a real read handle; the bytes prove it is the file
        // this gate wrote, not a stand-in.
        auto get_handle = reinterpret_cast<HandleFn>(xvt[X_GET_HANDLE]);
        HANDLE h = get_handle(file);
        check(h != nullptr && h != INVALID_HANDLE_VALUE,
              "IDStorageFileX::GetHandle returns a usable read handle");
        if (h && h != INVALID_HANDLE_VALUE) {
            char buf[sizeof(kBody)] = {0};
            DWORD got = 0;
            BOOL ok = ReadFile(h, buf, (DWORD)sizeof(kBody), &got, nullptr);
            check(ok && got == sizeof(kBody) && memcmp(buf, kBody, sizeof(kBody)) == 0,
                  "reading through that handle returns the fixture's own bytes");
            LARGE_INTEGER size{};
            check(GetFileSizeEx(h, &size) && size.QuadPart == (long long)sizeof(kBody),
                  "the handle reports the fixture's real size");
            CloseHandle(h);  // the caller owns the handle GetHandle returns
        }

        // Reference counting is observable, so assert it moves.
        auto add_ref = reinterpret_cast<UlFn>(xvt[X_ADDREF]);
        auto release = reinterpret_cast<UlFn>(xvt[X_RELEASE]);
        ULONG a = add_ref(file);
        ULONG b = add_ref(file);
        check(a == 2 && b == 3, "AddRef counts up from 1 (2 then 3)");
        check(release(file) == 2 && release(file) == 1,
              "Release counts back down (2 then 1)");

        auto close = reinterpret_cast<VoidFn>(xvt[X_CLOSE]);
        close(file);
        check(get_handle(file) == nullptr,
              "after Close, GetHandle returns NULL rather than a handle to nothing");

        auto qi = reinterpret_cast<HRESULT (*)(void*, const GUID*, void**)>(xvt[X_QI]);
        void* self = nullptr;
        check(qi(file, &kIDStorageFileX, &self) == S_OK && self == file,
              "IDStorageFileX::QueryInterface answers IDStorageFileX");
        check(qi(file, &kBogusIID, &self) == E_NOINTERFACE && self == nullptr,
              "IDStorageFileX::QueryInterface refuses another IID and nulls out");
        // Drop the last two references (QI and the original) and let it free.
        release(file);
        release(file);
    }

    // A path that does not open must be reported as a failure, never as a
    // fabricated success with an object behind it.
    void* missing_out = reinterpret_cast<void*>(0x1);
    hr = open_file(factory, g_missing, &kIDStorageFileX, &missing_out);
    check(hr < 0 && missing_out == nullptr,
          "OpenFile on a missing path returns a failure HRESULT and nulls the out pointer");
    void* wrong_iid = nullptr;
    hr = open_file(factory, g_path, &kBogusIID, &wrong_iid);
    check(hr == E_NOINTERFACE && wrong_iid == nullptr,
          "OpenFile for an IID other than IDStorageFileX is refused, out nulled");

    // ---- GetStats fills the caller's struct, it does not leave it ---------
    // DSTORAGE_STATS is 200 bytes (4 x DSTORAGE_PRIORITY_STATS at 48, plus two
    // UINT32). A 256-byte buffer is used so the shim cannot write past what the
    // test hands it.
    unsigned char stats[256];
    memset(stats, 0xAA, sizeof(stats));
    auto get_stats = reinterpret_cast<GetStatsFn>(vt[F_GET_STATS]);
    get_stats(factory, stats);
    bool written = false;
    for (size_t i = 0; i < sizeof(stats); ++i)
        if (stats[i] != 0xAA) written = true;
    check(written, "slot 9 (GetStats) writes the caller's DSTORAGE_STATS");

    DeleteFileW(g_path);
    printf("RESULT: %s\n", fails == 0 ? "PASS" : "FAIL");
    return fails == 0 ? 0 : 1;
}
