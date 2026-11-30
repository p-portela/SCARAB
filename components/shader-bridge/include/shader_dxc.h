// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  shader_dxc.h -- HLSL -> DXIL container, in the layer
// ===========================================================================
// The one call the shader chain is missing at run time. Gate G6 has driven
// dxcompiler.dll from a test binary since the shader work started; this is the
// same calls, factored out so the layer uses the identical path instead of a
// second copy of it.
//
// Which library gets loaded is the caller's decision, in this order:
//   SCARAB_DXC_ROOT   a directory holding libdxcompiler.so / dxcompiler.so /
//                     bin/dxcompiler.dll   (the Wine-free Linux path)
//   `dll`             an explicit path, normally the game's own dxcompiler.dll
//   "dxcompiler.dll"  the normal search order
//
// -Vd is passed (no validation). That avoids requiring dxil.dll beside the
// compiler; the trade is that the container is not signed -- documented in
// docs/shader-warmup.md and unchanged from G6.

#pragma once
#include <stddef.h>

#include "shader_bridge.h"   // XtlShaderStage

#ifdef __cplusplus
extern "C" {
#endif

// 0 = compiled (`out_blob`/`out_blob_size` point at a malloc'd copy the caller
// frees), 1 = refused (why set), 2 = the compiler is not available on this host.
int scarab_shader_dxc_compile(const char* hlsl, XtlShaderStage stage, const char* dll_path,
                              void** out_blob, size_t* out_blob_size,
                              char* why, size_t why_capacity);

#ifdef __cplusplus
}
#endif
