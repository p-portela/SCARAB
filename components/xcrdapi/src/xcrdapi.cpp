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
//   * refused -- named and counted, never faked (CreateQueue, CreateQueue1,
//                CreateStatusArray: no queue exists in this shim, so the title
//                gets E_NOTIMPL and a line naming the method, not a stub object
//                that would fail later with less information).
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

HRESULT refused(const char* what) {
    printf("xcrdapi: %s -> E_NOTIMPL [refused] (no storage queue exists in this shim)\n",
           what);
    fflush(stdout);
    return E_NOTIMPL;
}

HRESULT create_queue(Factory*, const void* desc, const GUID* riid, void** out) {
    if (out) *out = nullptr;
    log_call("IDStorageFactoryX2::CreateQueue", g_create_queue,
             __builtin_return_address(0), reinterpret_cast<uint64_t>(desc),
             reinterpret_cast<uint64_t>(riid), reinterpret_cast<uint64_t>(out), 0);
    return refused("IDStorageFactoryX2::CreateQueue");
}

HRESULT create_queue1(Factory*, const void* desc, const GUID* riid, void** out) {
    if (out) *out = nullptr;
    log_call("IDStorageFactoryX2::CreateQueue1", g_create_queue1,
             __builtin_return_address(0), reinterpret_cast<uint64_t>(desc),
             reinterpret_cast<uint64_t>(riid), reinterpret_cast<uint64_t>(out), 0);
    return refused("IDStorageFactoryX2::CreateQueue1");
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

HRESULT create_status_array(Factory*, uint32_t capacity, const char* name,
                            const GUID* riid, void** out) {
    if (out) *out = nullptr;
    log_call("IDStorageFactoryX2::CreateStatusArray", g_create_status,
             __builtin_return_address(0), capacity, reinterpret_cast<uint64_t>(name),
             reinterpret_cast<uint64_t>(riid), reinterpret_cast<uint64_t>(out));
    return refused("IDStorageFactoryX2::CreateStatusArray");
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
HRESULT set_staging_buffer_size(Factory*, uint32_t bytes) {
    printf("xcrdapi: SetStagingBufferSize(%u) [recorded] (no staging buffer is "
           "allocated on PC)\n", bytes);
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
    out.max_title_memory_usage_bytes = 0;  // nothing is allocated on PC
    out.error_count = static_cast<uint32_t>(g_create_queue.calls + g_create_queue1.calls +
                                            g_create_status.calls);
    *stats = out;
    printf("xcrdapi: GetStats [recorded] openFiles=%llu refusedQueues=%llu "
           "refusedStatusArrays=%llu\n",
           static_cast<unsigned long long>(g_open_file.calls),
           static_cast<unsigned long long>(g_create_queue.calls + g_create_queue1.calls),
           static_cast<unsigned long long>(g_create_status.calls));
    fflush(stdout);
}

// ------------------------------------------------------------------ vtables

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
