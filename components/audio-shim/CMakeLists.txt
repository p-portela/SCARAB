# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# audio-shim: chad.dll, xapu.dll and AcpHal.dll, as the title loads them.
#
# Three modules, one source: the exports are what distinguish them, and each
# .def carries only its own names. chad (XDSP) is implemented -- session, streams,
# commands, status and the header's buffer rules, with the transform recorded as
# silence; xapu and AcpHal still refuse every export by name. See
# src/audio_shim.cpp and docs/notimpl-census.md.

add_library(chad SHARED src/audio_shim.cpp)
target_link_libraries(chad PRIVATE kernel32)
scarab_configure_shared(chad "${CMAKE_CURRENT_SOURCE_DIR}/chad.def")
scarab_strict_warnings(chad)

add_library(xapu SHARED src/audio_shim.cpp)
target_link_libraries(xapu PRIVATE kernel32)
scarab_configure_shared(xapu "${CMAKE_CURRENT_SOURCE_DIR}/xapu.def")
scarab_strict_warnings(xapu)

add_library(acphal SHARED src/audio_shim.cpp)
target_link_libraries(acphal PRIVATE kernel32)
scarab_configure_shared(acphal "${CMAKE_CURRENT_SOURCE_DIR}/acphal.def")
set_target_properties(acphal PROPERTIES OUTPUT_NAME "AcpHal")
scarab_strict_warnings(acphal)
