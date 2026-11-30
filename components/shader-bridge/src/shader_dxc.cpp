// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ============================================================================
//  shader_dxc.cpp -- see include/shader_dxc.h
// ============================================================================
// The calls are the ones gate G6 has been making since the shader work started:
// DxcCreateInstance(Utils) -> CreateBlobFromPinned -> DxcCreateInstance(Compiler)
// -> IDxcCompiler3::Compile -> IDxcResult::GetStatus/GetResult. Nothing here is
// new API surface; what is new is that the layer can reach it.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>      // dxcapi.h needs IUnknown; WIN32_LEAN_AND_MEAN does not pull it in

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "dxcapi.h"
#include "dxc_iids.h"    // clang-mingw ignores __declspec(uuid), so __uuidof is unusable

#include "shader_dxc.h"

namespace {

typedef HRESULT(WINAPI* PFN_DxcCreateInstance)(REFCLSID, REFIID, LPVOID*);

// The compiler is loaded once per process. Loading it per shader would dominate
// a warm-up pass, and DXC is safe to keep.
std::mutex g_mutex;
HMODULE g_module = nullptr;
PFN_DxcCreateInstance g_create = nullptr;
std::string g_loaded;          // which library the handle came from
bool g_tried = false;
char g_load_error[256] = {0};

void set_why(char* why, size_t cap, const char* fmt, ...) {
    if (!why || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

bool file_exists(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

// Resolution order documented in the header. Returns false and fills the reason
// when the compiler cannot be loaded on this host at all.
bool open_compiler(const char* dll_path, char* why, size_t cap) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_tried) {
        if (!g_module) set_why(why, cap, "%s", g_load_error);
        return g_module != nullptr;
    }
    g_tried = true;

    char candidate[1024] = {0};
    const char* chosen = nullptr;
    if (const char* root = std::getenv("SCARAB_DXC_ROOT")) {
        static const char* kNames[] = {"libdxcompiler.so", "dxcompiler.so",
                                       "bin/dxcompiler.dll", "dxcompiler.dll"};
        for (const char* name : kNames) {
            std::snprintf(candidate, sizeof(candidate), "%s/%s", root, name);
            if (file_exists(candidate)) { chosen = candidate; break; }
        }
    }

    HMODULE h = nullptr;
    if (chosen) {
        h = LoadLibraryA(chosen);
        if (h) g_loaded = chosen;
        else set_why(g_load_error, sizeof(g_load_error),
                     "cannot load %s (error %lu)", chosen, (unsigned long)GetLastError());
    }
    if (!h) {
        // An explicit path wins, then SCARAB_DXC_DLL (the convention the other
        // tools use), then the normal search order.
        const char* explicit_path = (dll_path && dll_path[0]) ? dll_path
                                   : (std::getenv("SCARAB_DXC_DLL")
                                          ? std::getenv("SCARAB_DXC_DLL")
                                          : "dxcompiler.dll");
        h = LoadLibraryA(explicit_path);
        if (h) g_loaded = explicit_path;
        else set_why(g_load_error, sizeof(g_load_error),
                     "cannot load %s (error %lu)", explicit_path, (unsigned long)GetLastError());
    }
    if (!h) { set_why(why, cap, "%s", g_load_error); return false; }

    auto create = (PFN_DxcCreateInstance)GetProcAddress(h, "DxcCreateInstance");
    if (!create) {
        set_why(g_load_error, sizeof(g_load_error), "%s exports no DxcCreateInstance",
                g_loaded.c_str());
        FreeLibrary(h);
        set_why(why, cap, "%s", g_load_error);
        return false;
    }
    g_module = h;
    g_create = create;
    return true;
}

const wchar_t* profile_for(XtlShaderStage stage) {
    switch (stage) {
    case SCARAB_SHADER_STAGE_VS: return L"vs_6_0";
    case SCARAB_SHADER_STAGE_PS: return L"ps_6_0";
    case SCARAB_SHADER_STAGE_GS: return L"gs_6_0";
    case SCARAB_SHADER_STAGE_HS: return L"hs_6_0";
    case SCARAB_SHADER_STAGE_DS: return L"ds_6_0";
    case SCARAB_SHADER_STAGE_CS: return L"cs_6_0";
    case SCARAB_SHADER_STAGE_MS: return L"ms_6_5";
    case SCARAB_SHADER_STAGE_AS: return L"as_6_5";
    default: return L"ps_6_0";   // the emitter writes a pixel shader today
    }
}

}  // namespace

extern "C" int scarab_shader_dxc_compile(const char* hlsl, XtlShaderStage stage,
                                         const char* dll_path, void** out_blob,
                                         size_t* out_blob_size, char* why, size_t why_capacity) {
    if (out_blob) *out_blob = nullptr;
    if (out_blob_size) *out_blob_size = 0;
    if (!hlsl || !hlsl[0]) {
        set_why(why, why_capacity, "no HLSL to compile");
        return 1;
    }
    if (!open_compiler(dll_path, why, why_capacity)) return 2;

    IDxcUtils* utils = nullptr;
    IDxcCompiler3* compiler = nullptr;
    IDxcBlobEncoding* src = nullptr;
    IDxcResult* result = nullptr;
    IDxcBlob* blob = nullptr;
    int rc = 1;

    auto release = [&]() {
        if (blob) blob->Release();
        if (result) result->Release();
        if (src) src->Release();
        if (compiler) compiler->Release();
        if (utils) utils->Release();
    };

    HRESULT hr = g_create(CLSID_DxcUtils, IID_IDxcUtils, (LPVOID*)&utils);
    if (FAILED(hr) || !utils) {
        set_why(why, why_capacity, "DxcCreateInstance(Utils) failed: 0x%08lx", (unsigned long)hr);
        release();
        return 1;
    }
    hr = utils->CreateBlobFromPinned(hlsl, (UINT32)std::strlen(hlsl), DXC_CP_UTF8, &src);
    if (FAILED(hr) || !src) {
        set_why(why, why_capacity, "CreateBlobFromPinned failed: 0x%08lx", (unsigned long)hr);
        release();
        return 1;
    }
    hr = g_create(CLSID_DxcCompiler, IID_IDxcCompiler3, (LPVOID*)&compiler);
    if (FAILED(hr) || !compiler) {
        set_why(why, why_capacity, "DxcCreateInstance(Compiler) failed: 0x%08lx", (unsigned long)hr);
        release();
        return 1;
    }

    const wchar_t* args[] = {
        L"-T", profile_for(stage),
        L"-E", L"main",
        L"-Vd",     // no validation: avoids requiring dxil.dll beside the compiler
    };
    DxcBuffer buf = {};
    buf.Ptr = src->GetBufferPointer();
    buf.Size = src->GetBufferSize();
    buf.Encoding = DXC_CP_UTF8;

    hr = compiler->Compile(&buf, args, _countof(args), nullptr, IID_IDxcResult, (void**)&result);
    if (FAILED(hr) || !result) {
        set_why(why, why_capacity, "Compile failed: 0x%08lx", (unsigned long)hr);
        release();
        return 1;
    }

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        IDxcBlobEncoding* err = nullptr;
        std::string message = "the compiler rejected the emitted HLSL";
        if (SUCCEEDED(result->GetErrorBuffer(&err)) && err) {
            const char* text = (const char*)err->GetBufferPointer();
            if (text && err->GetBufferSize()) {
                message += ": ";
                message.append(text, err->GetBufferSize() < 400 ? err->GetBufferSize() : 400);
            }
            err->Release();
        }
        set_why(why, why_capacity, "%s", message.c_str());
        release();
        return 1;
    }

    hr = result->GetResult(&blob);
    if (FAILED(hr) || !blob) {
        set_why(why, why_capacity, "GetResult failed: 0x%08lx", (unsigned long)hr);
        release();
        return 1;
    }

    const size_t size = blob->GetBufferSize();
    void* copy = std::malloc(size ? size : 1);
    if (!copy) {
        set_why(why, why_capacity, "out of memory for a %zu-byte container", size);
        release();
        return 1;
    }
    std::memcpy(copy, blob->GetBufferPointer(), size);
    if (out_blob) *out_blob = copy;
    if (out_blob_size) *out_blob_size = size;
    rc = 0;
    release();
    return rc;
}
