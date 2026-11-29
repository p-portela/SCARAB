// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// console_mount.cpp -- see the header for why this exists at all.

#include "console_mount.h"

#include <cwchar>

namespace scarab {
namespace {

std::wstring upper_letter(const wchar_t* p) {
    wchar_t a = p[0];
    if (a >= L'a' && a <= L'z') a = static_cast<wchar_t>(a - L'a' + L'A');
    return std::wstring{a, L':'};
}

// A console path is "<letter>:" optionally followed by "\" or "/". Anything
// else -- a host path, a UNC name, a device path -- is left to the caller.
bool drive_prefix(const wchar_t* in, std::wstring* letter, const wchar_t** rest) {
    if (!in) return false;
    if (!((in[0] >= L'A' && in[0] <= L'Z') || (in[0] >= L'a' && in[0] <= L'z'))) return false;
    if (in[1] != L':') return false;
    *letter = upper_letter(in);
    const wchar_t* p = in + 2;
    while (*p == L'\\' || *p == L'/') ++p;
    *rest = p;
    return true;
}

std::vector<std::wstring> split(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (c == sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

}  // namespace

std::vector<Mount> parse_mounts(const wchar_t* spec) {
    std::vector<Mount> mounts;
    if (!spec || !*spec) return mounts;
    for (const std::wstring& item : split(spec, L';')) {
        size_t eq = item.find(L'=');
        if (eq == std::wstring::npos || eq < 2) continue;  // malformed: dropped, and
                                                          // format_mounts never wrote it
        Mount m;
        m.letter = upper_letter(item.c_str());
        m.root = item.substr(eq + 1);
        while (!m.root.empty() && (m.root.back() == L'\\' || m.root.back() == L'/'))
            m.root.pop_back();
        if (!m.root.empty()) mounts.push_back(m);
    }
    return mounts;
}

std::wstring format_mounts(const std::vector<Mount>& mounts) {
    std::wstring out;
    for (const Mount& m : mounts) {
        if (!out.empty()) out.push_back(L';');
        out += m.letter;
        out.push_back(L'=');
        out += m.root;
    }
    return out;
}

std::vector<Mount> current_mounts() {
    wchar_t buf[32768] = {};
    DWORD n = GetEnvironmentVariableW(kMountEnv, buf, 32768);
    if (!n || n >= 32768) return {};
    return parse_mounts(buf);
}

bool translate_path(const wchar_t* in, wchar_t* out, size_t cap) {
    std::wstring letter;
    const wchar_t* rest = nullptr;
    if (!drive_prefix(in, &letter, &rest)) return false;
    for (const Mount& m : current_mounts()) {
        if (_wcsicmp(m.letter.c_str(), letter.c_str()) != 0) continue;
        std::wstring joined = m.root;
        if (*rest) {
            joined.push_back(L'\\');
            joined += rest;
        }
        if (joined.size() + 1 > cap) return false;
        wcscpy(out, joined.c_str());
        return true;
    }
    return false;
}

bool is_unmounted_drive_path(const wchar_t* in) {
    std::wstring letter;
    const wchar_t* rest = nullptr;
    if (!drive_prefix(in, &letter, &rest)) return false;
    for (const Mount& m : current_mounts())
        if (_wcsicmp(m.letter.c_str(), letter.c_str()) == 0) return false;
    // A letter the host already has (C:, Z: on an ordinary PC) is not a console
    // path this run is failing to serve, and must not be reported as one.
    wchar_t probe[512] = {};
    if (QueryDosDeviceW(letter.c_str(), probe, 512)) return false;
    return true;
}

}  // namespace scarab
