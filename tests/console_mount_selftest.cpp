// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// console_mount_selftest.cpp -- the console-letter translation the launcher's
// file overrides and the shims both rely on.
//
// The point of the table is that a path is rewritten only when it names a
// mounted console letter, and everything else is handed on untouched -- a host
// path silently rewritten would open the wrong file, and a console path
// silently passed through is what made the title's own assert unattributable.
// Both halves are asserted here, plus the round trip through the environment
// the launcher actually uses.

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "console_mount.h"

static int fails = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

static bool translated(const wchar_t* in, const std::wstring& want) {
    wchar_t out[32768] = {};
    if (!scarab::translate_path(in, out, 32768)) return false;
    return want == out;
}

static bool passed_through(const wchar_t* in) {
    wchar_t out[32768];
    wchar_t copy[32768];
    wcscpy(copy, in);
    // translate_path must not touch `out` when it declines.
    if (scarab::translate_path(in, out, 32768)) return false;
    return wcscmp(copy, in) == 0;
}

// A drive letter the host does not own and the table above does not mount.
// The assertion that uses it is about a console letter the host LACKS, so the
// letter has to be chosen at run time. It used to be hardcoded as "D:", which
// is absent on a bare CI image but present on an ordinary desktop -- so gate G14
// failed on the first machine that had a D: drive and nowhere else.
static wchar_t unused_console_letter() {
    DWORD mask = GetLogicalDrives();
    for (wchar_t c = L'D'; c <= L'Z'; c++) {
        if (c == L'G' || c == L'H') continue;  // mounted by the table above
        if (!(mask & (1u << (c - L'A')))) return c;
    }
    return 0;
}

int main() {
    // ---- the table itself --------------------------------------------------
    std::vector<scarab::Mount> mounts = {scarab::Mount{L"G:", L"Z:\\data"},
                                         scarab::Mount{L"H:", L"Z:\\other"}};
    std::wstring table = scarab::format_mounts(mounts);
    check(table == L"G:=Z:\\data;H:=Z:\\other", "format_mounts writes letter=root pairs");

    std::vector<scarab::Mount> back = scarab::parse_mounts(table.c_str());
    check(back.size() == 2 && back[0].letter == L"G:" && back[0].root == L"Z:\\data" &&
              back[1].letter == L"H:" && back[1].root == L"Z:\\other",
          "parse_mounts reads back what format_mounts wrote");

    back = scarab::parse_mounts(L"G:=Z:\\data;;H:=Z:\\other\\;junk;Z:=Z:\\z");
    check(back.size() == 3, "parse_mounts drops malformed and empty items");
    check(back[1].root == L"Z:\\other", "parse_mounts strips a trailing separator off a root");
    check(back.empty() || scarab::parse_mounts(nullptr).empty(),
          "parse_mounts of nothing is an empty table");
    check(scarab::parse_mounts(L"abc").empty(), "parse_mounts drops an item with no '='");
    check(scarab::parse_mounts(L"G:=\\").empty(), "parse_mounts drops a mount with an empty root");

    // ---- through the environment, the way the launcher publishes it --------
    SetEnvironmentVariableW(scarab::kMountEnv, table.c_str());
    std::vector<scarab::Mount> live = scarab::current_mounts();
    check(live.size() == 2 && live[0].letter == L"G:",
          "current_mounts reads the table out of SCARAB_MOUNT");

    // ---- a mounted letter is rewritten ------------------------------------
    check(translated(L"G:\\appdata0.rpf", L"Z:\\data\\appdata0.rpf"),
          "a mounted letter is rewritten onto its root");
    check(translated(L"g:\\appdata0.rpf", L"Z:\\data\\appdata0.rpf"),
          "the letter matches case-insensitively");
    check(translated(L"G:/appdata0.rpf", L"Z:\\data\\appdata0.rpf"),
          "a forward slash is accepted and normalised");
    check(translated(L"H:\\x\\y", L"Z:\\other\\x\\y"), "the second mount is used for its letter");
    check(translated(L"G:\\", L"Z:\\data"), "a bare root translates to the root itself");
    check(translated(L"G:", L"Z:\\data"), "a bare letter translates to the root itself");

    // ---- everything else is handed on untouched ---------------------------
    check(passed_through(L"Z:\\host\\path"), "a host path is not rewritten");
    check(passed_through(L"C:\\windows\\system32"),
          "a letter the host owns is not rewritten by the table");
    check(passed_through(L"\\\\server\\share\\f.rpf"), "a UNC path is not rewritten");
    check(passed_through(L"\\\\.\\G:"), "a device path is not rewritten");
    check(passed_through(L"appdata0.rpf"), "a relative path is not rewritten");
    check(passed_through(L""), "an empty path is not rewritten");
    check(passed_through(L"GG:\\x"), "a two-letter name is not a drive letter");

    // A mount that is not in the table but that the host also lacks is the one
    // case worth naming out loud.
    wchar_t letter = unused_console_letter();
    if (letter) {
        std::wstring unmounted;
        unmounted.push_back(letter);
        unmounted += L":\\levels.rpf";
        check(scarab::is_unmounted_drive_path(unmounted.c_str()),
              "a console letter with no mount and no host drive is reported");
    } else {
        printf("skip a console letter with no mount and no host drive is reported "
               "(every candidate letter is in use on this machine)\n");
    }
    check(!scarab::is_unmounted_drive_path(L"G:\\appdata0.rpf"),
          "a mounted letter is not reported");
    check(!scarab::is_unmounted_drive_path(L"C:\\windows"),
          "a letter the host owns is not reported");
    check(!scarab::is_unmounted_drive_path(L"relative\\path"), "a relative path is not reported");

    // ---- an empty table refuses every console letter ----------------------
    SetEnvironmentVariableW(scarab::kMountEnv, L"");
    check(passed_through(L"G:\\appdata0.rpf"),
          "with no table published, a console path is left alone (and is then reportable)");
    check(scarab::is_unmounted_drive_path(L"G:\\appdata0.rpf"),
          "with no table, the console letter is reported as unmounted");

    printf("RESULT: %s\n", fails == 0 ? "PASS" : "FAIL");
    return fails == 0 ? 0 : 1;
}
