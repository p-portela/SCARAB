# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# shader-bridge: the FSSM -> RDNA2 -> DXIL pipeline.
#
# See docs/ROADMAP.md section 0 for why the target is DXIL (LLVM bitcode, shader
# model 6.x) inside a DXBC container.
#
# The extractor side is Python (fssm_*.py, run from the CLI); this builds the
# C++ side, which is what has to talk to DXC and to the upstream shader recompiler.

# DXC's own headers. Vendored because the header is the ABI contract and pinning
# it is safer than tracking upstream; it carries no binaries.
set(_dxc_inc "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dxc")
# The component's own public seam and container helpers.
set(_own_inc "${CMAKE_CURRENT_SOURCE_DIR}/include")

# Proves we can produce real DXIL locally: HLSL -> dxcompiler.dll -> a DXBC
# container whose DXIL part holds LLVM bitcode. This is the emitter half of the
# pipeline, and it is the cheapest way to de-risk the whole shader workstream.
#
# The same binary also self-tests the *cooked* console pipeline-state container
# (include/cooked_pso.h) with synthetic bytes, so a container regression fails
# here even on a host with no vendor compiler at all.
add_executable(dxc_emit_test src/dxc_emit_test.cpp src/shader_bridge.cpp src/shader_cache.cpp)
target_include_directories(dxc_emit_test PRIVATE "${_dxc_inc}" "${_own_inc}")
scarab_configure_exe(dxc_emit_test)
if(NOT SCARAB_MSVC_LIKE)
  # dxcapi.h annotates interfaces with __declspec(uuid(...)), which clang ignores.
  # Harmless (dxc_iids.h supplies the IIDs) but noisy.
  target_compile_options(dxc_emit_test PRIVATE -Wno-unknown-attributes)
endif()

# --- zlib, vendored (third_party/zlib) ---------------------------------------
# Only the warm-up path reads compressed game data. The bridge DLL does not link
# this: at runtime the cache is what speaks.
add_library(scarab_zlib STATIC
  third_party/zlib/adler32.c
  third_party/zlib/compress.c
  third_party/zlib/crc32.c
  third_party/zlib/deflate.c
  third_party/zlib/inffast.c
  third_party/zlib/inflate.c
  third_party/zlib/inftrees.c
  third_party/zlib/trees.c
  third_party/zlib/uncompr.c
  third_party/zlib/zutil.c)
target_include_directories(scarab_zlib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
# Upstream code: this project's warning policy does not apply to it, and it
# cannot be "fixed" here without becoming a fork.
if(SCARAB_MSVC_LIKE)
  target_compile_options(scarab_zlib PRIVATE /W0)
else()
  target_compile_options(scarab_zlib PRIVATE -w)
endif()

# --- the warm-up pass, for the launcher --------------------------------------
# shader_bridge.cpp is here as well as in the DLL and the emitter test: the pass
# needs the very function whose result it caches, and compiling it once per
# binary is what this tree already does for the seam.
add_library(scarab_shader_warmup STATIC
  src/shader_cache.cpp
  src/shader_library.cpp
  src/shader_warmup.cpp
  src/shader_bridge.cpp)
target_include_directories(scarab_shader_warmup PUBLIC "${_own_inc}")
scarab_strict_warnings(scarab_shader_warmup)
target_link_libraries(scarab_shader_warmup PUBLIC scarab_zlib)
