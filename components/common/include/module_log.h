// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  module_log.h -- one "log file beside this module", shared by every component
// ===========================================================================
// The bridge and the wrapper each want the same thing: a text log named after
// the module, written as serialised CRLF lines. They used to carry two copies of
// that, which is exactly how the same path-buffer overflow ended up in both. The
// risky part -- deriving the path from GetModuleFileNameW -- now lives here once.
//
// The trap it hides: GetModuleFileNameW truncates to the buffer size *without* a
// terminator, and returns 0 on failure. Appending a suffix to that unchecked is a
// stack overflow, so a path that will not fit the suffix is not appended to at
// all -- the caller falls back to a bare name instead.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdarg>
#include <cstdio>

namespace scarab {

// Derive "<module><suffix>" for the module containing `anchor`. Returns false
// (leaving `out` untouched) when that module's path is unavailable or too long;
// the caller must then use a fallback name, never the partial path.
inline bool log_path_beside_module(const void* anchor, const wchar_t* suffix,
                                   wchar_t* out, size_t cap) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)anchor, &self))
        return false;
    wchar_t mod[MAX_PATH];
    DWORD n = GetModuleFileNameW(self, mod, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return false;                        // failed, or truncated (unterminated)
    wchar_t* dot = wcsrchr(mod, L'.');       // drop the extension
    if (dot) *dot = 0;
    if (wcslen(mod) + wcslen(suffix) >= cap)
        return false;                        // will not fit: refuse, never truncate
    lstrcpynW(out, mod, static_cast<int>(cap));
    lstrcatW(out, suffix);
    return true;
}

// A log file beside a module. The file is opened on first write and every write
// is serialised, so this is safe to call from any thread.
class ModuleLog {
public:
    void vlog(const void* anchor, const wchar_t* suffix, const char* fmt, va_list ap) {
        if (!open_once(anchor, suffix)) return;
        char buf[1024];
        int n = vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
        // vsnprintf returns the length the message *would* need, not the length
        // actually written, so a long message would index past buf. Clamp before
        // writing the CRLF and the terminator.
        if (n < 0 || n > static_cast<int>(sizeof(buf)) - 3)
            n = static_cast<int>(sizeof(buf)) - 3;
        buf[n] = '\r'; buf[n + 1] = '\n'; buf[n + 2] = 0;
        EnterCriticalSection(&cs_);
        DWORD written = 0;
        WriteFile(h_, buf, static_cast<DWORD>(n) + 2, &written, nullptr);
        LeaveCriticalSection(&cs_);
    }

    void log(const void* anchor, const wchar_t* suffix, const char* fmt, ...) {
        va_list ap; va_start(ap, fmt);
        vlog(anchor, suffix, fmt, ap);
        va_end(ap);
    }

    bool is_open() const { return h_ != INVALID_HANDLE_VALUE; }

    void close() {
        if (h_ == INVALID_HANDLE_VALUE) return;
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }

private:
    bool open_once(const void* anchor, const wchar_t* suffix) {
        if (InterlockedCompareExchange(&init_, 1, 0) != 0)
            return h_ != INVALID_HANDLE_VALUE;   // already tried (or in progress)
        InitializeCriticalSection(&cs_);
        wchar_t path[MAX_PATH];
        if (!log_path_beside_module(anchor, suffix, path, MAX_PATH))
            lstrcpynW(path, L"scarab.log", MAX_PATH);
        h_ = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h_ != INVALID_HANDLE_VALUE;
    }

    HANDLE h_ = INVALID_HANDLE_VALUE;
    CRITICAL_SECTION cs_;
    volatile LONG init_ = 0;
};

}  // namespace scarab
