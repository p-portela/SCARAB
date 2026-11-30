# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# xcrdapi: the console's DirectStorage, as the title loads it.
#
# A DLL, not a static library: the title imports XCRDAPI.dll by name, so the
# artifact must exist on the search path. It runs no console code; it is the
# layer's own shim over the real host.

add_library(xcrdapi SHARED src/xcrdapi.cpp)
target_link_libraries(xcrdapi PRIVATE kernel32 scarab_console_mount)
scarab_configure_shared(xcrdapi "${CMAKE_CURRENT_SOURCE_DIR}/xcrdapi.def")
# The title imports XCRDAPI.dll with that exact casing, and the launcher resolves
# a module by explicit path on a case-sensitive filesystem -- a lowercase
# artifact is invisible to it (error 126). AcpHal does the same thing.
set_target_properties(xcrdapi PROPERTIES OUTPUT_NAME "XCRDAPI")
scarab_strict_warnings(xcrdapi)
