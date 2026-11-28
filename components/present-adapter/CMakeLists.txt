# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# present-adapter: the console DXGI presentation surface onto PC DXGI.
#
# Static library, not a DLL: the bridge and the wrapper load it as the layer's
# presentation provider. Nothing here runs a console library; this is the
# layer's own honest translation over the real Windows DXGI surface, and the
# frame-statistics mirror is proved byte-exact against <dxgi.h> at compile time.

if(NOT TARGET scarab_present_adapter)
  add_library(scarab_present_adapter STATIC
    src/present_adapter.cpp
  )
  target_include_directories(scarab_present_adapter PUBLIC include)
  scarab_strict_warnings(scarab_present_adapter)

  # Header-only use of windows.h / dxgi.h; no COM entry point is linked.
  target_link_libraries(scarab_present_adapter PRIVATE kernel32)
endif()
