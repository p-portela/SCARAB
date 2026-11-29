# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# console-mount: the console's drive letters onto host directories.
#
# A static library, not a DLL: it is not a console surface the title imports, it
# is a helper both the launcher's Win32 overrides and the shims' own file calls
# link in, so every part of the layer resolves a console path the same way.

add_library(scarab_console_mount STATIC src/console_mount.cpp)
target_include_directories(scarab_console_mount PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(scarab_console_mount PUBLIC kernel32)
scarab_strict_warnings(scarab_console_mount)
