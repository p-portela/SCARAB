# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# memory-adapter: console memory semantics.
#
# Static library, not a DLL: the bridge and the wrapper load it as the
# layer's memory-semantic provider. Nothing here runs a console library;
# this is the layer's own honest shim over the real Windows APIs.

add_library(scarab_memory_adapter STATIC
  src/memory_adapter.cpp
  src/xmem.cpp
  src/uma_tiering.cpp
  src/uma_ring.cpp
  src/uma_access.cpp
)

target_include_directories(scarab_memory_adapter PUBLIC include)
scarab_strict_warnings(scarab_memory_adapter)

# windows.h / CRT; no D3D12 headers needed.
target_link_libraries(scarab_memory_adapter PRIVATE kernel32 user32 psapi)

# The same shim as the DLL the title's import table names. Same source, so the
# self-test and the loaded shim cannot drift.
add_library(xmem SHARED src/xmem.cpp src/uma_tiering.cpp src/uma_ring.cpp src/uma_access.cpp)
target_include_directories(xmem PRIVATE include)
target_link_libraries(xmem PRIVATE kernel32 psapi)
scarab_configure_shared(xmem "${CMAKE_CURRENT_SOURCE_DIR}/xmem.def")
scarab_strict_warnings(xmem)

# xg_xs.dll: the console's GPU resource/tiling library. The title's import table
# names this module, so the layer ships it rather than letting the import fall
# through to the vendor console DLL that may be lying beside the title -- or to a
# stub, which is what gate G10 was failing on. It compiles memory_adapter.cpp
# directly, because that is where the ports gate G9 pins against the vendor live;
# the shim can then never drift from what the oracle verified.
add_library(xg_xs SHARED
  src/xg_xs_shim.cpp
  src/memory_adapter.cpp
  src/uma_tiering.cpp
  src/uma_ring.cpp
  src/uma_access.cpp
)
target_include_directories(xg_xs PRIVATE include)
target_link_libraries(xg_xs PRIVATE kernel32 user32 psapi)
scarab_configure_shared(xg_xs "${CMAKE_CURRENT_SOURCE_DIR}/xg_xs.def")
scarab_strict_warnings(xg_xs)
