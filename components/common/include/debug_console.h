// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  debug_console.h -- make sure progress output has somewhere to go
// ===========================================================================
// The layer prints its own progress (shader warm-up, mount table, backend) to
// stdout. Started from a shell that works; started from Explorer, a desktop
// shortcut or a launcher that does not inherit a console, stdout is not a valid
// handle and every line is silently lost -- the one case where a user most needs
// to see why nothing happened.
//
// Attach to the parent's console when there is one, otherwise create one, then
// re-point the CRT streams at it. A redirected stdout is left alone: it is a
// valid handle and the caller meant it.

#pragma once

#ifdef _WIN32
#include <windows.h>
#include <cstdio>

namespace scarab {

inline void ensure_debug_console() {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) return;   // console or redirection

    if (!AttachConsole(ATTACH_PARENT_PROCESS) && !AllocConsole())
        return;                                       // nothing to report to
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
    SetConsoleOutputCP(CP_UTF8);
}

}  // namespace scarab
#endif
