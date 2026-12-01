# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# launcher: map a console title's PE, bind its imports to this layer, run it.
#
# One executable plus the shader warm-up library: nothing else links the loader
# yet. The reference loader (VIctory's) is a crate because it is embedded in a
# Rust runtime; here the Windows loader does the mapping and the job is main().

add_executable(scarab_launch src/main.cpp)
scarab_strict_warnings(scarab_launch)
# The shader warm-up pass (archive reader + cache + translate seam) runs here,
# before the title's entry point. It brings vendored zlib with it; nothing else
# in the layer links that.
target_link_libraries(scarab_launch PRIVATE kernel32 user32 shell32 scarab_console_mount
                      scarab_shader_warmup)
target_include_directories(scarab_launch PRIVATE
  "${CMAKE_SOURCE_DIR}/components/common/include"
  "${CMAKE_SOURCE_DIR}/components/shader-bridge/include")
# The launcher prints the commit it was built from at startup, so a report from
# a title run names its own build (tools/gen_build_info.py).
scarab_use_build_info(scarab_launch)
scarab_configure_exe(scarab_launch)
