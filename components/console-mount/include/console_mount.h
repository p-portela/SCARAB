// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// console_mount.h -- the console's drive letters, onto host directories.
//
// A console title reads its content from the game partition (G:\), a letter a
// PC does not have and cannot be given mid-process: under Wine a drive letter
// is resolved from the prefix's dosdevices *at process start*, so neither
// DefineDosDevice (which registers a device name, not a drive) nor a symlink
// written by the running process makes "G:\x" resolve for that process. The
// project's answer is therefore the honest one: translate the letter at the
// point the path is used.
//
// The table travels in the environment (SCARAB_MOUNT, format
// "G:=Z:\dir;H:=Z:\other") rather than through a private interface, so one
// setting is seen by every part of the layer in the process -- the launcher's
// Win32 overrides and each shim's own CreateFileW -- and a run is reproducible
// from the command line alone.
//
//   * real    -- the rewritten path is handed to the real Win32 API; the file
//                that opens is the file on the host.
//   * refused -- a path naming an unmounted console letter is passed through
//                untouched AND named, so the failure is attributable rather
//                than looking like a missing file.

#ifndef SCARAB_CONSOLE_MOUNT_H
#define SCARAB_CONSOLE_MOUNT_H

#include <windows.h>

#include <cstddef>
#include <string>
#include <vector>

namespace scarab {

inline constexpr const wchar_t* kMountEnv = L"SCARAB_MOUNT";

struct Mount {
    std::wstring letter;  // "G:"  (uppercase, always two characters)
    std::wstring root;    // host directory, e.g. "Z:\\...\\artifacts\\incoming"
};

// "G:=Z:\dir;H:=Z:\other" <-> the table.
std::vector<Mount> parse_mounts(const wchar_t* spec);
std::wstring format_mounts(const std::vector<Mount>& mounts);

// The mounts this process was started with.
std::vector<Mount> current_mounts();

// Rewrite `in` onto its mount root when it begins with a mounted letter
// followed by ':' or ':\'. Returns false and leaves `out` alone otherwise, so a
// caller can pass that through to the real API unchanged.
bool translate_path(const wchar_t* in, wchar_t* out, size_t cap);

// True when the path names a drive letter that is NOT mounted, i.e. a console
// path this run cannot serve. Used to make that fact loud.
bool is_unmounted_drive_path(const wchar_t* in);

}  // namespace scarab

#endif  // SCARAB_CONSOLE_MOUNT_H
