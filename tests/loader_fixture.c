// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// The launcher's gate fixture: a PE with one app-local import and one TLS
// callback, so `scarab_launch` can prove, from a clean clone, that it maps,
// binds, runs the callbacks and reaches the entry point. The prints are the
// assertions test_loader.py reads.
#include <windows.h>
#include <stdio.h>

__declspec(dllimport) int fixture_dep_value(void);

static void NTAPI on_attach(PVOID module, DWORD reason, PVOID reserved) {
    (void)module;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) printf("FIXTURE_TLS\n");
}

#ifdef _MSC_VER
#pragma comment(linker, "/INCLUDE:_tls_used")
__declspec(allocate(".CRT$XLB")) PIMAGE_TLS_CALLBACK fixture_tls = on_attach;
#else
// GNU only emits the TLS directory when the CRT's _tls_used record is
// referenced; without this the .CRT$XLB pointer is never collected.
extern IMAGE_TLS_DIRECTORY _tls_used;
__attribute__((used)) static void* fixture_keep_tls = (void*)&_tls_used;
PIMAGE_TLS_CALLBACK fixture_tls __attribute__((section(".CRT$XLB"))) = on_attach;
#endif

// The console title's code reads its TLS block as `mov r, gs:[0x58]`, assuming
// slot 0 -- true for an exe, false for the DLL copy the launcher maps. The
// launcher repoints slot 0 at the title's block in the entry thread and in
// every thread started through CreateThread. This compares the slot array
// pointer seen by the main thread with the one a created thread sees: if the
// interception works they are the same array.
static unsigned long long tls_slot_array(void) {
#ifdef _MSC_VER
    return __readgsqword(0x58);
#else
    // clang/gcc have no __readgsqword on mingw; read it directly.
    unsigned long long v;
    __asm__ volatile("movq %%gs:0x58, %0" : "=r"(v));
    return v;
#endif
}

// The invariant is NOT that two threads see the same slot-0 value: TLS data is
// per-thread, so those legitimately differ. It is that in EACH thread slot 0
// points at that thread's own copy of the title's block, i.e. arr[0]==arr[idx].
// The title's code only ever reads through slot 0, so this is what has to hold.
extern DWORD _tls_index;   // filled in by the loader from AddressOfIndex

static int tls0_points_at_own_block(void) {
    unsigned long long a = tls_slot_array();
    if (!a) return 0;
    void** arr = (void**)a;
    DWORD idx = _tls_index;
    if (idx == 0 || idx >= 4096) return 0;
    return arr[0] != NULL && arr[0] == arr[idx];
}

static volatile LONG g_thread_ok;

static DWORD WINAPI fixture_thread(LPVOID arg) {
    (void)arg;
    g_thread_ok = tls0_points_at_own_block();
    return 0;
}

int main(void) {
    // Reaching this proves the loader bound the fixture's own import before
    // running it; reaching it through a stub would print 0.
    printf("FIXTURE_DEP=%d\n", fixture_dep_value());
    // The title asks for large pages without a fallback; the host may refuse
    // them. The launcher must still hand back memory.
    void* p = VirtualAlloc(NULL, 1 << 20, MEM_LARGE_PAGES | MEM_COMMIT | MEM_RESERVE,
                           PAGE_READWRITE);
    printf("FIXTURE_LARGE_PAGES=%d\n", p != NULL);
    if (p) VirtualFree(p, 0, MEM_RELEASE);

    // In the entry thread, and again in a thread started through CreateThread,
    // slot 0 must point at that thread's own title block.
    printf("FIXTURE_TLS_MAIN=%d\n", tls0_points_at_own_block());
    HANDLE t = CreateThread(NULL, 0, fixture_thread, NULL, 0, NULL);
    if (t) {
        WaitForSingleObject(t, 5000);
        CloseHandle(t);
    }
    printf("FIXTURE_TLS_THREAD=%ld\n", (long)g_thread_ok);

    printf("FIXTURE_ENTRY\n");
    fflush(stdout);
    return 0;
}
