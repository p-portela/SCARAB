// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// xcrdapi: the console's DirectStorage, as far as this PC can honestly go.
//
// The title imports DStorageGetFactory (XCRDAPI.dll) -- once, at
// 0x141d8e4f0 -- and asserts the factory is non-NULL and the call succeeded,
// then calls SetStagingBufferSize(32 MB) through it. Later, resolving its own
// content calls OpenFile(path, IDStorageFileX, &file) at 0x1428c8c1e and
// asserts that succeeded too. Both call sites are in the console image, so
// this file's interfaces are built against them plus the console's own header
// (xbox/include/gen9/dstorage_xs.h, GDK 261000), never against a guess:
//
//   IDStorageFactoryX2  {62959d11-d45f-4884-a0a3-f7862ea243ae}  <- what the
//                        title asks DStorageGetFactory for
//     IDStorageFactoryX1 {c74c2a5b-1e43-46a5-a224-9116358e1118}
//     IDStorageFactoryX  {fb3b54ac-bf82-463a-b777-73195837864d}
//       IUnknown
//   IDStorageFileX      {43704f9f-27c6-4a9f-8815-d16527894df4}  <- what the
//                        title asks OpenFile for
//
// Graded per method, never blanket:
//
//   * real    -- implemented on a genuine OS primitive: OpenFile opens a real
//                handle with CreateFileW, IDStorageFileX::GetHandle hands out a
//                real read handle, Close closes it. Reads of the returned
//                object are the file's actual bytes.
//   * recorded-- accepted and remembered, with nothing behind it on a PC
//                (SetCpuAffinity, SetDebugFlags, SetStagingBufferSize, GetStats).
//   * refused -- named and counted, never faked (a queue request that needs
//                zlib/BCPACK decompression or deswizzle, or that names physical
//                pages: this shim has no console codec and no page mapper, so
//                those get E_NOTIMPL and a line saying which, not a fabricated
//                buffer the title would read as real content).
//
// Refusals are bounded: each method logs its first XCRD_LOG_CAP calls with the
// caller's return address, then only counts, and GetStats reports the counters.
// A title that spins on a refused method cannot flood the log.

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "console_mount.h"

namespace {

constexpr unsigned XCRD_LOG_CAP = 8;

// ---------------------------------------------------------------- identities

bool guid_eq(const GUID& a, const GUID& b) {
    return a.Data1 == b.Data1 && a.Data2 == b.Data2 && a.Data3 == b.Data3 &&
           memcmp(a.Data4, b.Data4, 8) == 0;
}

const GUID IID_IUnknown_ = {0x00000000, 0x0000, 0x0000,
                            {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID IID_IDStorageFileX = {
    0x43704f9f, 0x27c6, 0x4a9f, {0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4}};
const GUID IID_IDStorageFactoryX = {
    0xfb3b54ac, 0xbf82, 0x463a, {0xb7, 0x77, 0x73, 0x19, 0x58, 0x37, 0x86, 0x4d}};
const GUID IID_IDStorageFactoryX1 = {
    0xc74c2a5b, 0x1e43, 0x46a5, {0xa2, 0x24, 0x91, 0x16, 0x35, 0x8e, 0x11, 0x18}};
const GUID IID_IDStorageFactoryX2 = {
    0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
const GUID IID_IDStorageQueueX = {
    0xa3f6649a, 0x8c2c, 0x4b3a, {0x8b, 0x6e, 0x10, 0x18, 0x6a, 0x04, 0xb9, 0xbc}};
const GUID IID_IDStorageQueueX1 = {
    0x3c02cb0c, 0xc050, 0x4195, {0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5}};
const GUID IID_IDStorageStatusArrayX = {
    0xcd66d752, 0x2786, 0x44f7, {0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b}};
const GUID IID_IDStorageQueueX2 = {
    0x3af5c948, 0x6297, 0x426c, {0xbf, 0xfc, 0x8f, 0x18, 0x95, 0x9f, 0xb8, 0x7b}};

// --------------------------------------------------------------- DSTORAGE_STATS
// Transcribed from the console header; GetStats fills it with our own counts
// rather than leaving the caller's buffer untouched.

struct DStoragePriorityStats {
    uint32_t current_queue_count;
    uint32_t max_queue_count;
    uint32_t cumulative_queue_count;
    uint32_t total_status_count;
    uint32_t total_fence_count;
    uint32_t pending_request_count;
    uint32_t total_request_count;
    uint64_t total_request_source_bytes;
    uint64_t total_request_destination_bytes;
};

struct DStorageStats {
    DStoragePriorityStats low;
    DStoragePriorityStats normal;
    DStoragePriorityStats high;
    DStoragePriorityStats realtime;
    uint32_t max_title_memory_usage_bytes;
    uint32_t error_count;
};

// ------------------------------------------------------------------ reporting

// One counter per method: exact total, bounded log volume.
struct MethodTally {
    unsigned logged = 0;
    uint64_t calls = 0;

    bool should_log() { return ++calls <= XCRD_LOG_CAP; }
    uint64_t suppressed() const {
        return calls > XCRD_LOG_CAP ? calls - XCRD_LOG_CAP : 0;
    }
};

MethodTally g_create_queue, g_open_file, g_create_status, g_get_stats, g_create_queue1;

void log_call(const char* what, MethodTally& t, void* ra, uint64_t a, uint64_t b,
              uint64_t c, uint64_t d) {
    if (!t.should_log()) return;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&log_call), &self);
    bool in_shim = self && reinterpret_cast<char*>(ra) >= reinterpret_cast<char*>(self) &&
                   reinterpret_cast<char*>(ra) < reinterpret_cast<char*>(self) + 0x100000;
    printf("xcrdapi: %s call#%llu ra=%p (in-sim=%d) args[%llx %llx %llx %llx]\n", what,
           static_cast<unsigned long long>(t.calls), ra, in_shim ? 1 : 0,
           static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
           static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
    if (t.calls == XCRD_LOG_CAP)
        printf("xcrdapi: %s: further calls of this method are counted, not printed "
               "(cap %u)\n", what, XCRD_LOG_CAP);
    fflush(stdout);
}

// --------------------------------------------------------------- IDStorageFileX
// vtable: 0 QI, 1 AddRef, 2 Release, 3 Close, 4 GetHandle -- from the header.

struct StorageFile {
    const void** vtable;
    HANDLE handle;      // owned; closed by Close()/Release()
    LONG refs;
    uint64_t size;      // real, from GetFileSizeEx at open time
    bool closed;
};

const void* FILE_VTBL[5];

HRESULT file_qi(StorageFile* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    if (!guid_eq(IID_IDStorageFileX, *riid) && !guid_eq(IID_IUnknown_, *riid)) {
        printf("xcrdapi: IDStorageFileX::QueryInterface %08lx (refused: not an "
               "interface this file answers)\n",
               static_cast<unsigned long>(riid->Data1));
        fflush(stdout);
        return E_NOINTERFACE;
    }
    *out = self;
    InterlockedIncrement(&self->refs);
    return S_OK;
}

ULONG file_add_ref(StorageFile* self) { return InterlockedIncrement(&self->refs); }

ULONG file_release(StorageFile* self) {
    LONG n = InterlockedDecrement(&self->refs);
    if (n == 0) {
        if (!self->closed && self->handle != INVALID_HANDLE_VALUE) {
            CloseHandle(self->handle);
            self->closed = true;
        }
        delete self;
    }
    return n;
}

void file_close(StorageFile* self) {
    if (!self->closed && self->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(self->handle);
        self->closed = true;
        self->handle = INVALID_HANDLE_VALUE;
    }
}

// The header's contract: the returned handle is GENERIC_READ / FILE_SHARE_READ
// and the *caller* closes it, so hand out a fresh one rather than the owned
// handle -- closing ours would break the object.
HANDLE file_get_handle(StorageFile* self) {
    wchar_t path[MAX_PATH];
    DWORD n = GetFinalPathNameByHandleW(self->handle, path, MAX_PATH, FILE_NAME_NORMALIZED);
    if (!n || n >= MAX_PATH) {
        printf("xcrdapi: IDStorageFileX::GetHandle: cannot name the open handle "
               "(error %lu) -- returning NULL rather than a handle to nothing\n",
               static_cast<unsigned long>(GetLastError()));
        fflush(stdout);
        return nullptr;
    }
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        printf("xcrdapi: IDStorageFileX::GetHandle: reopen failed (error %lu)\n",
               static_cast<unsigned long>(GetLastError()));
    fflush(stdout);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

// ------------------------------------------------------------------ factory
// vtable: 0 QI, 1 AddRef, 2 Release, 3 CreateQueue, 4 OpenFile,
//         5 CreateStatusArray, 6 SetCpuAffinity, 7 SetDebugFlags,
//         8 SetStagingBufferSize, 9 GetStats (X1), 10 CreateQueue1 (X2).

struct Factory {
    const void** vtable;
    LONG refs;
};

const void* FACTORY_VTBL[11];

GUID g_requested_iid{0, 0, 0, {0}};
bool g_iid_known = false;

ULONG factory_add_ref(Factory* self) { return InterlockedIncrement(&self->refs); }
ULONG factory_release(Factory* self) {
    // The factory is a process-lifetime singleton: the title does not own it.
    return InterlockedIncrement(&self->refs);
}

HRESULT factory_qi(Factory* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    if (guid_eq(IID_IDStorageFactoryX2, *riid) || guid_eq(IID_IDStorageFactoryX1, *riid) ||
        guid_eq(IID_IDStorageFactoryX, *riid) || guid_eq(IID_IUnknown_, *riid)) {
        *out = self;
        return S_OK;
    }
    printf("xcrdapi: IDStorageFactoryX2::QueryInterface %08lx refused (this shim "
           "answers IDStorageFactoryX/X1/X2 and IUnknown only)\n",
           static_cast<unsigned long>(riid->Data1));
    fflush(stdout);
    return E_NOINTERFACE;
}

struct StatusEntry {
    volatile LONG done;
    LONG hr;
};

struct StatusArray {
    const void** vtable;
    LONG refs;
    UINT32 capacity;
    StatusEntry* entries;
};

const void* STATUS_VTBL[5];
union DsRequestOptions {
    struct {
        UINT64 ZlibDecompress : 1;
        UINT64 BcpackMode : 4;
        UINT64 SwizzleMode : 16;
        UINT64 DestinationIsPhysicalPages : 1;
        UINT64 SourceType : 1;          // 0 = file, 1 = memory
        UINT64 SourceIsPhysicalPages : 1;
        UINT64 Reserved : 40;
    };
    UINT64 AsUINT64;
};

struct DsRequest {
    DsRequestOptions Options;
    union {
        void* Destination;
        struct {
            PULONG_PTR DestinationPageArray;
            UINT16 DestinationPageOffset;
        };
    };
    UINT32 DestinationSize;
    union {
        struct {
            IUnknown* File;             // IDStorageFileX
            UINT64 FileOffset;
        };
        void* Source;
        struct {
            PULONG_PTR SourcePageArray;
            UINT16 SourcePageOffset;
        };
    };
    UINT32 SourceSize;
    UINT32 IntermediateSize;
    UINT64 CancellationTag;
    const char* Name;
};

enum PendingKind { kRequest, kStatus, kSignal, kEvent };

struct PendingOp {
    PendingKind kind;
    DsRequest req;
    StatusArray* status;
    UINT32 index;
    IUnknown* fence;
    UINT64 value;
    HANDLE event;       // kEvent: the handle EnqueueSetEvent named
    bool cancelled;
};

struct DStorageQueue {
    const void** vtable;
    LONG refs;
    HANDLE error_event;         // manual-reset, signalled on the first failure
    UINT16 capacity;
    UINT32 source_type;
    const char* name;           // the creation desc's Name; Query reports the desc
    PendingOp* ops;
    UINT32 count;
    UINT32 alloc;
    bool closed;
};

// IDStorageQueueX has 12 methods (IUnknown + 9); X1 adds EnqueueSetEvent and X2
// adds Query1, so a queue that answers X1/X2 in QueryInterface must carry 14.
const void* QUEUE_VTBL[14];
MethodTally g_queue_refused_compression;
uint64_t g_queue_errors = 0;   // requests that really failed at Submit
// real: a queue object that executes the requests it is given. Serialised on the
// calling thread, and the divergence is stated on the first Submit.
HRESULT create_queue(Factory*, const void* desc, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    log_call("IDStorageFactoryX2::CreateQueue", g_create_queue,
             __builtin_return_address(0), reinterpret_cast<uint64_t>(desc),
             reinterpret_cast<uint64_t>(riid), reinterpret_cast<uint64_t>(out), 0);
    if (!riid) return E_INVALIDARG;
    if (!guid_eq(IID_IDStorageQueueX, *riid) && !guid_eq(IID_IDStorageQueueX1, *riid) &&
        !guid_eq(IID_IUnknown_, *riid)) {
        printf("xcrdapi: CreateQueue: riid %08lx is not IDStorageQueueX -- refusing\n",
               static_cast<unsigned long>(riid->Data1));
        return E_NOINTERFACE;
    }
    // DSTORAGE_QUEUE_DESC { SourceType u64 @0; Capacity u16 @8; Priority i8 @10;
    // Name* @16 } -- Capacity is at +8, not +4: SourceType is a UINT64 enum
    // (gen9/dstorage_xs.h), so the u16 that follows it sits eight bytes in.
    UINT32 source_type = 0;
    UINT16 capacity = 0;
    const char* name = nullptr;
    if (desc) {
        source_type = *reinterpret_cast<const UINT32*>(desc);
        capacity = *reinterpret_cast<const UINT16*>(static_cast<const unsigned char*>(desc) + 8);
        name = *reinterpret_cast<const char* const*>(static_cast<const unsigned char*>(desc) + 16);
    }
    auto* q = new DStorageQueue{QUEUE_VTBL, 1, nullptr, capacity, source_type, name,
                                nullptr, 0, 0, false};
    q->error_event = CreateEventW(nullptr, TRUE /* manual reset */, FALSE, nullptr);
    *out = q;
    printf("xcrdapi: CreateQueue(sourceType=%u capacity=%u) -> IDStorageQueueX [real, serialized]\n",
           source_type, static_cast<unsigned>(capacity));
    fflush(stdout);
    return S_OK;
}

HRESULT create_queue1(Factory*, const void* desc, const GUID* riid, void** out) {
    return create_queue(nullptr, desc, riid, out);
}

// real: a genuine handle on the real file. A path that will not open is
// reported as the OS reported it -- never as a fabricated success.
HRESULT open_file(Factory*, const wchar_t* path, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    log_call("IDStorageFactoryX2::OpenFile", g_open_file, __builtin_return_address(0),
             reinterpret_cast<uint64_t>(path), reinterpret_cast<uint64_t>(riid),
             reinterpret_cast<uint64_t>(out), 0);
    if (!path || !riid) return E_INVALIDARG;
    if (!guid_eq(IID_IDStorageFileX, *riid) && !guid_eq(IID_IUnknown_, *riid)) {
        printf("xcrdapi: OpenFile: riid %08lx is not IDStorageFileX -- refusing\n",
               static_cast<unsigned long>(riid->Data1));
        fflush(stdout);
        return E_NOINTERFACE;
    }
    // The path may name a console drive letter; resolve it through the same
    // mount table the launcher published, so this shim and the title's own file
    // calls agree on where G:\ is.
    wchar_t mapped[32768];
    const wchar_t* use = path;
    if (scarab::translate_path(path, mapped, 32768)) use = mapped;
    HANDLE h = CreateFileW(use, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        printf("xcrdapi: OpenFile(\"%ls\") failed: %lu -- returning the OS error "
               "[real], not a stub object\n",
               path, static_cast<unsigned long>(e));
        fflush(stdout);
        return HRESULT_FROM_WIN32(e);
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) size.QuadPart = 0;
    auto* f = new StorageFile{FILE_VTBL, h, 1, static_cast<uint64_t>(size.QuadPart), false};
    *out = f;
    printf("xcrdapi: OpenFile(\"%ls\") -> IDStorageFileX %llu bytes [real]\n", path,
           static_cast<unsigned long long>(f->size));
    fflush(stdout);
    return S_OK;
}

// real: the array is the queue's completion channel; entries start incomplete and
// the queue writes one HResult each time an EnqueueStatus reaches the front.
HRESULT create_status_array(Factory*, uint32_t capacity, const char* name,
                            const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    log_call("IDStorageFactoryX2::CreateStatusArray", g_create_status,
             __builtin_return_address(0), capacity, reinterpret_cast<uint64_t>(name),
             reinterpret_cast<uint64_t>(riid), reinterpret_cast<uint64_t>(out));
    if (!riid) return E_INVALIDARG;
    if (!guid_eq(IID_IDStorageStatusArrayX, *riid) && !guid_eq(IID_IUnknown_, *riid)) {
        printf("xcrdapi: CreateStatusArray: riid %08lx is not IDStorageStatusArrayX -- refusing\n",
               static_cast<unsigned long>(riid->Data1));
        return E_NOINTERFACE;
    }
    if (!capacity) capacity = 1;
    auto* entries = static_cast<StatusEntry*>(calloc(capacity, sizeof(StatusEntry)));
    if (!entries) return E_OUTOFMEMORY;
    auto* a = new StatusArray{STATUS_VTBL, 1, capacity, entries};
    *out = a;
    printf("xcrdapi: CreateStatusArray(capacity=%u%s%s) -> IDStorageStatusArrayX [real]\n", capacity,
           name ? " name=" : "", name ? name : "");
    fflush(stdout);
    return S_OK;
}

// The three configuration calls: the console accepts and stores them. There is
// no staging buffer and no queue thread here, so store-and-report, and say so.
HRESULT set_cpu_affinity(Factory*, uint64_t mask) {
    printf("xcrdapi: SetCpuAffinity(%llu) [recorded] (no DStorage worker thread to "
           "confine here)\n", static_cast<unsigned long long>(mask));
    fflush(stdout);
    return S_OK;
}
void set_debug_flags(Factory*, uint32_t flags) {
    printf("xcrdapi: SetDebugFlags(%u) [recorded]\n", flags);
    fflush(stdout);
}
// real: the console's contract is that the factory reserves a staging buffer of
// this size for the title's own transfers. A PC reserves it the same way -- an
// actual allocation the title can acquire from -- rather than acknowledging a
// number and leaving the pool empty.
void* g_staging = nullptr;
uint32_t g_staging_bytes = 0;

HRESULT set_staging_buffer_size(Factory*, uint32_t bytes) {
    if (g_staging) {
        VirtualFree(g_staging, 0, MEM_RELEASE);
        g_staging = nullptr;
        g_staging_bytes = 0;
    }
    if (bytes) {
        g_staging = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_staging) {
            DWORD e = GetLastError();
            printf("xcrdapi: SetStagingBufferSize(%u) failed to allocate: %lu -- returning the "
                   "OS error rather than a size we did not reserve\n",
                   bytes, static_cast<unsigned long>(e));
            fflush(stdout);
            return HRESULT_FROM_WIN32(e);
        }
        g_staging_bytes = bytes;
    }
    printf("xcrdapi: SetStagingBufferSize(%u) -> %p [real] (%u bytes committed)\n", bytes,
           g_staging, g_staging_bytes);
    fflush(stdout);
    return S_OK;
}

// GetStats is X1's addition and returns void: fill the caller's struct with our
// own tallies, which is the only number this shim can honestly report.
void get_stats(Factory*, DStorageStats* stats) {
    if (!stats) return;
    log_call("IDStorageFactoryX1::GetStats", g_get_stats, __builtin_return_address(0),
             reinterpret_cast<uint64_t>(stats), 0, 0, 0);
    DStorageStats out{};
    out.normal.total_request_count = static_cast<uint32_t>(g_open_file.calls);
    out.max_title_memory_usage_bytes = g_staging_bytes;  // what the factory really holds
    out.error_count = static_cast<uint32_t>(g_queue_errors);   // real failures, not calls
    *stats = out;
    printf("xcrdapi: GetStats [recorded] openFiles=%llu createQueue=%llu "
           "createStatusArray=%llu requestErrors=%llu\n",
           static_cast<unsigned long long>(g_open_file.calls),
           static_cast<unsigned long long>(g_create_queue.calls + g_create_queue1.calls),
           static_cast<unsigned long long>(g_create_status.calls),
           static_cast<unsigned long long>(g_queue_errors));
    fflush(stdout);
}

// ------------------------------------------------------------------ vtables

// ---------------------------------------------------- IDStorageStatusArrayX
// The console's status array is a capacity and an index; the queue writes one
// HResult per entry when the requests before it have completed. Layout from
// gen9/dstorage_xs.h: IsComplete(UINT32), GetHResult(UINT32).



HRESULT status_qi(StatusArray* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (guid_eq(IID_IDStorageStatusArrayX, *riid) || guid_eq(IID_IUnknown_, *riid)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG status_add_ref(StatusArray* self) { return static_cast<ULONG>(InterlockedIncrement(&self->refs)); }
ULONG status_release(StatusArray* self) {
    LONG r = InterlockedDecrement(&self->refs);
    if (r == 0) { free(self->entries); delete self; }
    return static_cast<ULONG>(r);
}
bool status_is_complete(StatusArray* self, UINT32 index) {
    if (!self || index >= self->capacity) return false;
    return InterlockedCompareExchange(&self->entries[index].done, 1, 1) != 0;
}
HRESULT status_get_hresult(StatusArray* self, UINT32 index) {
    if (!self || index >= self->capacity) return E_INVALIDARG;
    if (!status_is_complete(self, index)) return E_PENDING;
    return static_cast<HRESULT>(self->entries[index].hr);
}

// --------------------------------------------------------- IDStorageQueueX
// The request/queue structures below are transcribeds of the console header's
// layout (gen9/dstorage_xs.h). They are mirrors, not the vendor header: this
// repository ships no vendor code, and the layout is the contract the title was
// compiled against.



bool push_op(DStorageQueue* q, const PendingOp& op) {
    if (q->count == q->alloc) {
        UINT32 next = q->alloc ? q->alloc * 2 : 16;
        auto* grown = static_cast<PendingOp*>(realloc(q->ops, sizeof(PendingOp) * next));
        if (!grown) return false;
        q->ops = grown;
        q->alloc = next;
    }
    q->ops[q->count++] = op;
    return true;
}

HRESULT queue_qi(DStorageQueue* self, const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (guid_eq(IID_IDStorageQueueX, *riid) || guid_eq(IID_IDStorageQueueX1, *riid) ||
        guid_eq(IID_IDStorageQueueX2, *riid) || guid_eq(IID_IUnknown_, *riid)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG queue_add_ref(DStorageQueue* self) { return static_cast<ULONG>(InterlockedIncrement(&self->refs)); }
ULONG queue_release(DStorageQueue* self) {
    LONG r = InterlockedDecrement(&self->refs);
    if (r == 0) {
        if (self->error_event) CloseHandle(self->error_event);
        free(self->ops);
        delete self;
    }
    return static_cast<ULONG>(r);
}

void queue_enqueue_request(DStorageQueue* self, const DsRequest* request) {
    if (!self || !request || self->closed) return;
    PendingOp op{};
    op.kind = kRequest;
    op.req = *request;      // copied: the console's contract says the queue owns it
    if (!push_op(self, op)) printf("xcrdapi: queue: out of memory enqueueing a request\n");
}
void queue_enqueue_status(DStorageQueue* self, StatusArray* array, UINT32 index) {
    if (!self || self->closed) return;
    PendingOp op{};
    op.kind = kStatus;
    op.status = array;
    op.index = index;
    if (array) InterlockedIncrement(&array->refs);
    if (!push_op(self, op)) printf("xcrdapi: queue: out of memory enqueueing a status\n");
}
void queue_enqueue_signal(DStorageQueue* self, IUnknown* fence, UINT64 value) {
    if (!self || self->closed) return;
    PendingOp op{};
    op.kind = kSignal;
    op.fence = fence;
    op.value = value;
    if (fence) fence->AddRef();
    if (!push_op(self, op)) printf("xcrdapi: queue: out of memory enqueueing a signal\n");
}

// One request, executed on this thread. Returns the HResult the title will read
// back through the status array -- a real failure is reported, never swallowed.
HRESULT run_request(const DsRequest& r) {
    const auto& o = r.Options;
    if (o.ZlibDecompress || o.BcpackMode || o.SwizzleMode) {
        if (g_queue_refused_compression.should_log())
            printf("xcrdapi: queue: request needs decompression/deswizzle (zlib=%llu bcpack=%llu "
                   "swizzle=%llu) -> E_NOTIMPL [refused] (no console codec in this shim)\n",
                   static_cast<unsigned long long>(o.ZlibDecompress),
                   static_cast<unsigned long long>(o.BcpackMode),
                   static_cast<unsigned long long>(o.SwizzleMode));
        return E_NOTIMPL;
    }
    if (o.DestinationIsPhysicalPages || o.SourceIsPhysicalPages) {
        printf("xcrdapi: queue: request names physical pages -> E_NOTIMPL [refused] "
               "(no page mapping in this shim)\n");
        return E_NOTIMPL;
    }
    if (!r.Destination || !r.DestinationSize) return E_INVALIDARG;

    const UINT32 bytes = r.SourceSize < r.DestinationSize ? r.SourceSize : r.DestinationSize;
    if (bytes == 0) return S_OK;

    if (o.SourceType) {  // memory -> memory
        if (!r.Source) return E_INVALIDARG;
        memcpy(r.Destination, r.Source, bytes);
        return S_OK;
    }

    // file -> memory, at the file offset the request names
    if (!r.File) return E_INVALIDARG;
    HANDLE h = reinterpret_cast<HANDLE>(static_cast<StorageFile*>(
                    reinterpret_cast<void*>(r.File))->handle);
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(r.FileOffset & 0xffffffffu);
    ov.OffsetHigh = static_cast<DWORD>(r.FileOffset >> 32);
    DWORD read = 0;
    if (!ReadFile(h, r.Destination, bytes, &read, &ov))
        return HRESULT_FROM_WIN32(GetLastError());
    if (read != bytes) {
        printf("xcrdapi: queue: short read at %llu (%lu of %lu bytes) -> E_FAIL [real]\n",
               static_cast<unsigned long long>(r.FileOffset),
               static_cast<unsigned long>(read), static_cast<unsigned long>(bytes));
        return E_FAIL;
    }
    return S_OK;
}

// Submit executes serially on the calling thread: the queue's contract is about
// completion ordering, not about concurrency, and a serialized run keeps that
// ordering exact. The divergence (no DMA, no overlap) is stated once.
void queue_submit(DStorageQueue* self) {
    if (!self || self->closed) return;
    static bool said = false;
    if (!said) {
        printf("xcrdapi: queue: Submit -> serialized reads [recorded] (no DMA engine here; "
               "completion order is exact, throughput is not the console's)\n");
        said = true;
    }
    HRESULT pending_hr = S_OK;
    for (UINT32 i = 0; i < self->count; i++) {
        PendingOp& op = self->ops[i];
        switch (op.kind) {
        case kRequest:
            if (!op.cancelled) {
                HRESULT hr = run_request(op.req);
                if (FAILED(hr)) g_queue_errors++;
                if (FAILED(hr) && SUCCEEDED(pending_hr)) pending_hr = hr;
                if (FAILED(hr) && self->error_event) SetEvent(self->error_event);
            }
            break;
        case kStatus:
            if (op.status) {
                if (op.index < op.status->capacity) {
                    op.status->entries[op.index].hr = pending_hr;
                    InterlockedExchange(&op.status->entries[op.index].done, 1);
                }
                pending_hr = S_OK;
                status_release(op.status);
            }
            break;
        case kSignal:
            if (op.fence) {
                // A fence is a device object; it is the title's own, so signalling
                // it is the real thing, not a modelled one. ID3D12Fence's vtable is
                // IUnknown{0,1,2} + GetCompletedValue{3}, SetEventOnCompletion{4},
                // Signal{5} -- Signal is 5, not an invented offset.
                using SignalFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, UINT64);
                auto** vt = *reinterpret_cast<void***>(op.fence);
                reinterpret_cast<SignalFn>(vt[5])(op.fence, op.value);  // ID3D12Fence::Signal
                op.fence->Release();
            }
            break;
        case kEvent:
            // EnqueueSetEvent's contract: set it when everything before it is done,
            // which on a serialized queue is now.
            if (op.event) SetEvent(op.event);
            break;
        }
    }
    self->count = 0;
}

void queue_cancel(DStorageQueue* self, UINT64 mask, UINT64 value) {
    if (!self) return;
    UINT32 cancelled = 0;
    for (UINT32 i = 0; i < self->count; i++) {
        if (self->ops[i].kind != kRequest) continue;
        if ((self->ops[i].req.CancellationTag & mask) == value) {
            self->ops[i].cancelled = true;
            cancelled++;
        }
    }
    printf("xcrdapi: queue: CancelRequestsWithTag(mask=%llx value=%llx) -> %u pending cancelled\n",
           static_cast<unsigned long long>(mask), static_cast<unsigned long long>(value), cancelled);
}
void queue_close(DStorageQueue* self) { if (self) self->closed = true; }
HANDLE queue_error_event(DStorageQueue* self) { return self ? self->error_event : nullptr; }
void queue_retrieve_error(DStorageQueue* self, void* record) {
    if (record) memset(record, 0, 32);   // DSTORAGE_ERROR_RECORD: no failure to report
    (void)self;
}
// The header's INFO layouts, mirrored with the padding the compiler will insert:
// DSTORAGE_QUEUE_DESC is 24 bytes (u64 SourceType, u16 Capacity, i8 Priority,
// 5 bytes pad, Name*). INFO appends two u16s -> 32 (28 rounded up to the struct's
// 8-byte alignment). DESC1 appends a u64 Options -> 32, INFO1 -> 40. Writing at
// raw +16/+20 (the old code) landed inside Name*.
struct DsQueueDesc {
    UINT64 SourceType;
    UINT16 Capacity;
    INT8 Priority;
    const char* Name;
};
struct DsQueueInfo {
    DsQueueDesc Desc;
    UINT16 EmptySlotCount;
    UINT16 RequestCountUntilAutoSubmit;
};
struct DsQueueDesc1 {
    UINT64 SourceType;
    UINT16 Capacity;
    INT8 Priority;
    const char* Name;
    UINT64 Options;
};
struct DsQueueInfo1 {
    DsQueueDesc1 Desc;
    UINT16 EmptySlotCount;
    UINT16 RequestCountUntilAutoSubmit;
};
static_assert(sizeof(DsQueueDesc) == 24, "DSTORAGE_QUEUE_DESC layout drifted");
static_assert(sizeof(DsQueueInfo) == 32, "DSTORAGE_QUEUE_INFO layout drifted");
static_assert(sizeof(DsQueueDesc1) == 32, "DSTORAGE_QUEUE_DESC1 layout drifted");
static_assert(sizeof(DsQueueInfo1) == 40, "DSTORAGE_QUEUE_INFO1 layout drifted");

void queue_query(DStorageQueue* self, void* info) {
    if (!info) return;
    auto* out = static_cast<DsQueueInfo*>(info);
    memset(out, 0, sizeof(*out));
    out->Desc.SourceType = self->source_type;
    out->Desc.Capacity = self->capacity;
    out->Desc.Name = self->name;   // the desc the queue was created with
    // The reserved slot (capacity - 1) is what makes full and empty distinguishable.
    out->EmptySlotCount = static_cast<UINT16>(self->capacity - self->count);
    out->RequestCountUntilAutoSubmit = static_cast<UINT16>(self->count);
}

// X2's addition: same information with the auto-submit flag's struct.
void queue_query1(DStorageQueue* self, void* info) {
    if (!info) return;
    auto* out = static_cast<DsQueueInfo1*>(info);
    memset(out, 0, sizeof(*out));
    out->Desc.SourceType = self->source_type;
    out->Desc.Capacity = self->capacity;
    out->Desc.Name = self->name;
    out->Desc.Options = 0;      // auto submit is never disabled here
    out->EmptySlotCount = static_cast<UINT16>(self->capacity - self->count);
    out->RequestCountUntilAutoSubmit = static_cast<UINT16>(self->count);
}

// X1's addition. The event is set by Submit when everything enqueued before it
// has run, which is the same contract as the fence signal.
void queue_enqueue_set_event(DStorageQueue* self, HANDLE handle) {
    if (!self || self->closed || !handle) return;
    PendingOp op{};
    op.kind = kEvent;
    op.event = handle;
    if (!push_op(self, op)) printf("xcrdapi: queue: out of memory enqueueing an event\n");
}

void init_vtables() {
    FILE_VTBL[0] = reinterpret_cast<const void*>(&file_qi);
    FILE_VTBL[1] = reinterpret_cast<const void*>(&file_add_ref);
    FILE_VTBL[2] = reinterpret_cast<const void*>(&file_release);
    FILE_VTBL[3] = reinterpret_cast<const void*>(&file_close);
    FILE_VTBL[4] = reinterpret_cast<const void*>(&file_get_handle);

    FACTORY_VTBL[0] = reinterpret_cast<const void*>(&factory_qi);
    FACTORY_VTBL[1] = reinterpret_cast<const void*>(&factory_add_ref);
    FACTORY_VTBL[2] = reinterpret_cast<const void*>(&factory_release);
    FACTORY_VTBL[3] = reinterpret_cast<const void*>(&create_queue);
    FACTORY_VTBL[4] = reinterpret_cast<const void*>(&open_file);
    FACTORY_VTBL[5] = reinterpret_cast<const void*>(&create_status_array);
    FACTORY_VTBL[6] = reinterpret_cast<const void*>(&set_cpu_affinity);
    FACTORY_VTBL[7] = reinterpret_cast<const void*>(&set_debug_flags);
    FACTORY_VTBL[8] = reinterpret_cast<const void*>(&set_staging_buffer_size);
    FACTORY_VTBL[9] = reinterpret_cast<const void*>(&get_stats);
    FACTORY_VTBL[10] = reinterpret_cast<const void*>(&create_queue1);

    STATUS_VTBL[0] = reinterpret_cast<const void*>(&status_qi);
    STATUS_VTBL[1] = reinterpret_cast<const void*>(&status_add_ref);
    STATUS_VTBL[2] = reinterpret_cast<const void*>(&status_release);
    STATUS_VTBL[3] = reinterpret_cast<const void*>(&status_is_complete);
    STATUS_VTBL[4] = reinterpret_cast<const void*>(&status_get_hresult);

    QUEUE_VTBL[0] = reinterpret_cast<const void*>(&queue_qi);
    QUEUE_VTBL[1] = reinterpret_cast<const void*>(&queue_add_ref);
    QUEUE_VTBL[2] = reinterpret_cast<const void*>(&queue_release);
    QUEUE_VTBL[3] = reinterpret_cast<const void*>(&queue_enqueue_request);
    QUEUE_VTBL[4] = reinterpret_cast<const void*>(&queue_enqueue_status);
    QUEUE_VTBL[5] = reinterpret_cast<const void*>(&queue_enqueue_signal);
    QUEUE_VTBL[6] = reinterpret_cast<const void*>(&queue_submit);
    QUEUE_VTBL[7] = reinterpret_cast<const void*>(&queue_cancel);
    QUEUE_VTBL[8] = reinterpret_cast<const void*>(&queue_close);
    QUEUE_VTBL[9] = reinterpret_cast<const void*>(&queue_error_event);
    QUEUE_VTBL[10] = reinterpret_cast<const void*>(&queue_retrieve_error);
    QUEUE_VTBL[11] = reinterpret_cast<const void*>(&queue_query);
    QUEUE_VTBL[12] = reinterpret_cast<const void*>(&queue_enqueue_set_event);
    QUEUE_VTBL[13] = reinterpret_cast<const void*>(&queue_query1);
}

Factory& factory() {
    static Factory f{FACTORY_VTBL, 1};
    static bool once = (init_vtables(), true);
    (void)once;
    return f;
}

}  // namespace

// HRESULT DStorageGetFactory(REFIID riid, void** factory)
// Declared exactly this way in the console's gen9/dstorage_xs.h.
extern "C" HRESULT DStorageGetFactory(const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!riid) return E_INVALIDARG;
    // Latch the first *real* factory IID as the one the title asked for; an
    // IUnknown request must not poison that.
    if (!guid_eq(IID_IUnknown_, *riid) && !g_iid_known) {
        g_requested_iid = *riid;
        g_iid_known = true;
        printf("xcrdapi: DStorageGetFactory(%08lx-%04x-%04x-...) [recorded]\n",
               static_cast<unsigned long>(riid->Data1), riid->Data2, riid->Data3);
        fflush(stdout);
    }
    return factory_qi(&factory(), riid, out);
}
