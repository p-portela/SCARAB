// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// dxc_emit_test.cpp -- can SCARAB produce DXIL locally?
//
// The shader bridge needs an emitter. Writing a DXIL backend means generating
// LLVM 3.7 bitcode with dx.* intrinsics, which is a serious undertaking. The far
// cheaper route is to emit *HLSL* from our IR and let DXC do it -- and DXC is
// already sitting in the vendor stack (dxcompiler.dll).
//
// This program proves that half of the pipeline works, here, today: it loads
// dxcompiler.dll, compiles a trivial shader, and inspects the result for a real
// DXIL container. If this passes, the remaining shader work is only
// RDNA2 -> HLSL, and nothing else.
//
// It also carries two checks that need no vendor binary at all:
//
//   * a synthetic self-test of the *cooked* console pipeline-state container
//     (include/cooked_pso.h) -- pure byte parsing, so it runs anywhere;
//   * a part-by-part walk of whatever container the compiler produced, which
//     also recognises a cooked PSO ('ACCC'/'ACGS') if one is handed back.
//
// The console compiler is reached through the *same* declared interface as the
// PC one (DxcCreateInstance / IDxcCompiler3 / IDxcResult). Nothing is
// re-derived here: the console build is API drop-in, so the only difference is
// which library is loaded. Pass its path (optionally with --console) to drive
// it; absent the artifact the check SKIPs exactly as before.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>   // dxcapi.h needs IUnknown; WIN32_LEAN_AND_MEAN does not pull it in
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "dxcapi.h"
#include "dxc_iids.h"  // clang-mingw ignores __declspec(uuid), so __uuidof is unusable

#include "cooked_pso.h"
#include "shader_bridge.h"

typedef HRESULT(WINAPI* PFN_DxcCreateInstance)(REFCLSID, REFIID, LPVOID*);

static bool contains(const unsigned char* p, size_t n, const char* needle, size_t nl) {
    if (n < nl) return false;
    for (size_t i = 0; i + nl <= n; i++)
        if (memcmp(p + i, needle, nl) == 0) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Synthetic self-test for the cooked-PSO container parser. Builds a DXBC
// container whose 'ACCC' part is an XPSF directory with a packet and a compute
// ISA span, then checks the parser recovers exactly those spans -- plus a few
// malformed shapes that must be refused. No vendor binary, no GPU.
// ---------------------------------------------------------------------------
static void put_u32(unsigned char* p, size_t off, unsigned v) {
    p[off] = (unsigned char)(v & 0xff);       p[off + 1] = (unsigned char)((v >> 8) & 0xff);
    p[off + 2] = (unsigned char)((v >> 16) & 0xff); p[off + 3] = (unsigned char)((v >> 24) & 0xff);
}

static bool cooked_pso_selftest() {
    // XPSF: header(16) + 2 entries(16 each) + payload. packet 8 bytes, isa 4 bytes.
    unsigned char xpsf[16 + 2 * 16 + 8 + 4];
    memset(xpsf, 0, sizeof(xpsf));
    put_u32(xpsf, 0, SCARAB_COOKED_PSO_XPSF_MAGIC);
    put_u32(xpsf, 8, 2);                       // entry count
    put_u32(xpsf, 12, (unsigned)sizeof(xpsf)); // total
    const unsigned payload_base = 16 + 2 * 16;
    // entry 0: packet @ payload_base, 8 bytes
    put_u32(xpsf, 16 + 0, SCARAB_XPSF_PACKET);
    put_u32(xpsf, 16 + 4, payload_base);
    put_u32(xpsf, 16 + 8, 8);
    // entry 1: compute ISA @ payload_base+8, 4 bytes
    put_u32(xpsf, 32 + 0, SCARAB_XPSF_CS_ISA);
    put_u32(xpsf, 32 + 4, payload_base + 8);
    put_u32(xpsf, 32 + 8, 4);
    memcpy(xpsf + payload_base, "PACKET!!", 8);
    memcpy(xpsf + payload_base + 8, "ISA!", 4);

    XtlCookedPsoView v;
    XtlCookedPsoResult r = scarab_cooked_pso_view_from_container(xpsf, sizeof(xpsf), &v);
    bool ok = (r == XTL_CSO_OK) && v.packet.size == 8 && v.cs_isa.size == 4 &&
              memcmp(v.packet.data, "PACKET!!", 8) == 0 &&
              memcmp(v.cs_isa.data, "ISA!", 4) == 0;

    // Wrap the same XPSF in a 'DXBC' container as the 'ACCC' part, and make
    // sure the parser finds it through the container path too.
    // Layout: 32-byte header, one 4-byte offset entry, an 8-byte part header,
    // then the payload -- so the payload starts at 48.
    unsigned char container[48 + sizeof(xpsf)];
    memset(container, 0, sizeof(container));
    put_u32(container, 0, SCARAB_COOKED_PSO_FOURCC_DXBC);
    put_u32(container, 24, (unsigned)sizeof(container));  // total size
    put_u32(container, 28, 1);                            // one part
    put_u32(container, 32, 40);                           // part offset
    put_u32(container, 40, SCARAB_COOKED_PSO_FOURCC_ACCC);
    put_u32(container, 44, (unsigned)sizeof(xpsf));       // part size
    memcpy(container + 48, xpsf, sizeof(xpsf));
    XtlCookedPsoView v2;
    XtlCookedPsoResult r2 =
        scarab_cooked_pso_view_from_container(container, sizeof(container), &v2);
    ok = ok && r2 == XTL_CSO_OK && v2.cs_isa.size == 4;

    // A DXBC container with no ACCC part must be refused, not mis-read.
    unsigned char noaccc[48];
    memset(noaccc, 0, sizeof(noaccc));
    put_u32(noaccc, 0, SCARAB_COOKED_PSO_FOURCC_DXBC);
    put_u32(noaccc, 24, sizeof(noaccc));
    put_u32(noaccc, 28, 1);
    put_u32(noaccc, 32, 40);
    put_u32(noaccc, 40, SCARAB_COOKED_PSO_FOURCC_DXIL);
    put_u32(noaccc, 44, 0);
    XtlCookedPsoView v3;
    XtlCookedPsoResult r3 =
        scarab_cooked_pso_view_from_container(noaccc, sizeof(noaccc), &v3);
    ok = ok && r3 == XTL_CSO_E_NO_ACCC;

    // An XPSF whose directory claims an entry past the blob must be refused.
    unsigned char bad[16 + 16 + 4];
    memset(bad, 0, sizeof(bad));
    put_u32(bad, 0, SCARAB_COOKED_PSO_XPSF_MAGIC);
    put_u32(bad, 8, 1);
    put_u32(bad, 12, sizeof(bad));
    put_u32(bad, 16, SCARAB_XPSF_PACKET);
    put_u32(bad, 20, 0xffff);   // offset past the end
    put_u32(bad, 24, 4);
    XtlCookedPsoView v4;
    XtlCookedPsoResult r4 = scarab_cooked_pso_view_from_container(bad, sizeof(bad), &v4);
    ok = ok && r4 != XTL_CSO_OK;

    printf("%s cooked-PSO container self-test (synthetic)\n", ok ? "ok  " : "FAIL");
    return ok;
}

// ---------------------------------------------------------------------------
// Synthetic self-test for the shader seam (include/shader_bridge.h). Builds a
// minimal FSSM container by hand -- header, section table, 16-byte code
// sub-header, one s_endpgm and s_code_end padding -- and checks the unwrap
// recovers the code span, that translate refuses (named), and that a non-FSSM
// blob is rejected. No vendor binary, no GPU: the seam touches bytes only.
// ---------------------------------------------------------------------------
static void put_u64(unsigned char* p, size_t off, unsigned long long v) {
    put_u32(p, off, (unsigned)(v & 0xffffffffu));
    put_u32(p, off + 4, (unsigned)(v >> 32));
}

static bool shader_seam_selftest() {
    unsigned char fssm[0x180];            // header table (fields up to 0xf8) + code + tail
    memset(fssm, 0, sizeof(fssm));
    memcpy(fssm, "FSSM", 4);
    put_u32(fssm, 4, 0x101);              // version
    const unsigned code_off = 0x100;
    const unsigned code_size = 16 + 8;    // sub-header (16) + 2 code words
    put_u64(fssm, 0xc0, code_off);
    put_u64(fssm, 0xc8, code_size);
    put_u64(fssm, 0xe8, code_off + code_size);
    // code region: s_endpgm then s_code_end padding
    put_u32(fssm, code_off + 0x10, 0xBF810000);
    put_u32(fssm, code_off + 0x14, 0xBF9F0000);
    // tail after code_end: pad word, an 8-byte binding region, then the name record
    const unsigned code_end = code_off + code_size;
    const char* nm = "PS_SeamTest_abcdef00_Wrapped";
    unsigned off = code_end;
    put_u32(fssm, off, 0xBF9F0000); off += 4;     // trailing s_code_end padding
    put_u32(fssm, off, 1);          off += 4;     // binding region (2 dwords, undecoded)
    put_u32(fssm, off, 0);          off += 4;
    put_u32(fssm, off, 0xFFFFFFFFu); off += 4;    // name marker
    put_u32(fssm, off, 0);          off += 4;     // u32 0
    off += 2;                                     // u16 0
    fssm[off] = (unsigned char)(strlen(nm) & 0xff);
    fssm[off + 1] = (unsigned char)((strlen(nm) >> 8) & 0xff);
    off += 2;
    memcpy(fssm + off, nm, strlen(nm));

    const void* span = nullptr;
    size_t span_size = 0;
    XtlShaderTranslateStats st;
    int r = scarab_shader_unwrap(fssm, sizeof(fssm), &span, &span_size, &st);
    bool ok = (r == 0) && span == (const void*)(fssm + code_off + 0x10) &&
              span_size == 8 && st.fssm_version == 0x101 &&
              st.instruction_count == 2 && st.decoded == 0 &&
              st.undecoded == st.instruction_count;

    // binding manifest: name + binding byte length + derived stage
    char man[256] = {0};
    int mr = scarab_shader_binding_manifest(fssm, sizeof(fssm), man, sizeof(man));
    ok = ok && mr == 0 && strstr(man, "PS_SeamTest_abcdef00_Wrapped") != nullptr &&
         strstr(man, "binding_bytes=8") != nullptr && strstr(man, "stage=ps") != nullptr;

    // stage derivation from the name prefix (the FSSM -> ShaderBinary front end
    // sets `stage` this way)
    ok = ok && scarab_shader_stage_of(fssm, sizeof(fssm)) == SCARAB_SHADER_STAGE_PS;
    ok = ok && strcmp(scarab_shader_stage_name(SCARAB_SHADER_STAGE_MS), "ms") == 0;

    // translate must refuse with a non-empty, named diagnostic
    char diag[256] = {0};
    void* blob = (void*)0x1;
    size_t blob_size = 99;
    int tr = scarab_shader_translate(fssm, sizeof(fssm), SCARAB_SHADER_STAGE_PS, nullptr, 0,
                                     &blob, &blob_size, diag, sizeof(diag));
    ok = ok && tr != 0 && blob == nullptr && blob_size == 0 && diag[0] != '\0' &&
         strstr(diag, "RDNA2") != nullptr;

    // a non-FSSM blob is rejected, not mis-parsed
    unsigned char notfssm[0x100];
    memset(notfssm, 0, sizeof(notfssm));
    memcpy(notfssm, "DXBC", 4);
    int r2 = scarab_shader_unwrap(notfssm, sizeof(notfssm), nullptr, nullptr, nullptr);
    ok = ok && r2 != 0;

    // the status line is always available and names the blocker
    const char* status = scarab_shader_chain_status();
    ok = ok && status && strstr(status, "gfx1013") != nullptr;

    // code_end unset (the 0xDEADBEEFDEADBEEF sentinel, as on the 17 corpus
    // payloads) must be derived from code_off + code_size, not refused
    unsigned char dead[sizeof(fssm)];
    memcpy(dead, fssm, sizeof(fssm));
    put_u64(dead, 0xe8, 0xDEADBEEFDEADBEEFull);
    const void* dspan = nullptr;
    size_t dsize = 0;
    XtlShaderTranslateStats dst{};
    int dr = scarab_shader_unwrap(dead, sizeof(dead), &dspan, &dsize, &dst);
    char dman[256] = {0};
    int dmr = scarab_shader_binding_manifest(dead, sizeof(dead), dman, sizeof(dman));
    ok = ok && dr == 0 && dsize == span_size && dst.instruction_count == 2 &&
         dmr == 0 && strstr(dman, "PS_SeamTest_abcdef00_Wrapped") != nullptr;

    printf("%s shader seam self-test (unwrap + manifest done, translate refused)\n",
           ok ? "ok  " : "FAIL");
    if (!ok) printf("      unwrap r=%d size=%zu instr=%u manifest r=%d: %s tr=%d "
                    "dead r=%d size=%zu man r=%d\n",
                    r, span_size, st.instruction_count, mr, man, tr, dr, dsize, dmr);
    return ok;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char* dll = "dxcompiler.dll";
    const char* out = "test.dxil";
    const char* srcpath = nullptr;
    bool console = false;
    int positional = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--console") == 0) { console = true; continue; }
        if (strcmp(argv[i], "--src") == 0 && i + 1 < argc) { srcpath = argv[++i]; continue; }
        if (argv[i][0] == '-') continue;
        // first positional = compiler, second = output
        if (positional++ == 0) dll = argv[i];
        else                   out = argv[i];
    }

    // Default source is a trivial passthrough. --src overrides it, which is how
    // the console compiler gets the embedded root signature it insists on (see
    // docs/shader-pso-aco.md: the console takes bindings from the pipeline's
    // root signature, not from a per-shader header).
    static char g_src[4096];
    if (srcpath) {
        FILE* sf = fopen(srcpath, "rb");
        if (sf) {
            size_t got = fread(g_src, 1, sizeof(g_src) - 1, sf);
            g_src[got] = 0;
            fclose(sf);
        }
    }
    const char* hlsl = g_src[0] ? g_src :
        "float4 main(float4 pos : SV_Position) : SV_Target { return pos * 0.5f; }\n";

    printf("== DXC DXIL emitter test ==\n");

    // Runs before any vendor artifact is touched: it needs nothing.
    const bool cso_ok = cooked_pso_selftest();
    const bool seam_ok = shader_seam_selftest();

    // Prefer a host-native DXC when one is nominated by SCARAB_DXC_ROOT, and fall
    // back to the passed Windows DLL otherwise. This is the shape the roadmap
    // asks for: the shader path should stop reaching for the PE-under-a-Windows-
    // loader once a native compiler is present (ROADMAP section 6, item 4), and it
    // must NOT stop working where it still has to -- a nominated library that
    // cannot be loaded (wrong arch, or a host where the test binary is itself a PE
    // and the loader refuses an ELF/shared object) has to fall back to the passed
    // DLL, not turn the gate into a SKIP.
    char nativebuf[1024];
    const char* requested = dll;      // what the caller passed (may be the PE)
    const char* native_cand = nullptr;
    if (const char* root = getenv("SCARAB_DXC_ROOT")) {
        static const char* kCands[] = {
            "libdxcompiler.so", "dxcompiler.so",
            "bin/dxcompiler.dll", "dxcompiler.dll",
        };
        for (size_t i = 0; i < _countof(kCands); i++) {
            snprintf(nativebuf, sizeof(nativebuf), "%s/%s", root, kCands[i]);
            FILE* probe = fopen(nativebuf, "rb");
            if (probe) { fclose(probe); native_cand = nativebuf; break; }
        }
        if (!native_cand)
            printf("note SCARAB_DXC_ROOT=%s has no dxcompiler (looked for "
                   "libdxcompiler.so | dxcompiler.so | bin/dxcompiler.dll)\n", root);
    }

    HMODULE h = native_cand ? LoadLibraryA(native_cand) : nullptr;
    const char* loaded = native_cand;
    if (h) {
        printf("ok   native DXC (Wine-free path): %s\n", native_cand);
    } else {
        if (native_cand) {
            printf("note native DXC %s did not load (err=%lu) - falling back to %s\n",
                   native_cand, GetLastError(), requested);
        }
        loaded = requested;
        h = LoadLibraryA(requested);
    }
    if (!h) {
        // 77 = SKIP (CTest SKIP_RETURN_CODE): the compiler is a vendor artifact,
        // so its absence must not fail the suite on a machine without it. The
        // synthetic self-test above still had to pass, so a container regression
        // fails here even with no compiler present.
        printf("SKIP cannot load %s (err=%lu) - vendor artifact not linked\n",
               loaded, GetLastError());
        return (cso_ok && seam_ok) ? 77 : 1;
    }
    printf("ok   loaded %s%s\n", loaded, console ? " (console mode)" : "");

    auto create = (PFN_DxcCreateInstance)GetProcAddress(h, "DxcCreateInstance");
    if (!create) { printf("FAIL no DxcCreateInstance\n"); return 3; }
    printf("ok   DxcCreateInstance resolved\n");

    // --- utils: wrap the source text in a DxcBuffer -------------------------
    IDxcUtils* utils = nullptr;
    HRESULT hr = create(CLSID_DxcUtils, IID_IDxcUtils, (LPVOID*)&utils);
    if (FAILED(hr) || !utils) { printf("FAIL DxcCreateInstance(Utils) 0x%08lx\n", (unsigned long)hr); return 4; }
    IDxcBlobEncoding* src = nullptr;
    hr = utils->CreateBlobFromPinned(hlsl, (UINT32)strlen(hlsl), DXC_CP_UTF8, &src);
    if (FAILED(hr) || !src) { printf("FAIL CreateBlobFromPinned 0x%08lx\n", (unsigned long)hr); return 5; }
    printf("ok   source blob created\n");

    // --- compiler ----------------------------------------------------------
    IDxcCompiler3* compiler = nullptr;
    hr = create(CLSID_DxcCompiler, IID_IDxcCompiler3, (LPVOID*)&compiler);
    if (FAILED(hr) || !compiler) { printf("FAIL DxcCreateInstance(Compiler) 0x%08lx\n", (unsigned long)hr); return 6; }
    printf("ok   IDxcCompiler3 obtained\n");

    const wchar_t* args[] = {
        L"-T", L"ps_6_0",
        L"-E", L"main",
        L"-Vd",            // skip validation: avoids needing dxil.dll
        L"-Zi",            // debug info: prove we get real DXIL, not a stub
    };
    DxcBuffer buf = {};
    buf.Ptr = src->GetBufferPointer();
    buf.Size = src->GetBufferSize();
    buf.Encoding = DXC_CP_UTF8;

    IDxcResult* result = nullptr;
    hr = compiler->Compile(&buf, args, _countof(args), nullptr,
                           IID_IDxcResult, (void**)&result);
    if (FAILED(hr) || !result) { printf("FAIL Compile 0x%08lx\n", (unsigned long)hr); return 7; }

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    printf("%s compile status 0x%08lx\n", SUCCEEDED(status) ? "ok  " : "FAIL", (unsigned long)status);
    if (FAILED(status)) {
        IDxcBlobEncoding* err = nullptr;
        if (SUCCEEDED(result->GetErrorBuffer(&err)) && err) {
            const char* msg = (const char*)err->GetBufferPointer();
            printf("      dxc says: %.*s\n", (int)err->GetBufferSize(), msg ? msg : "(null)");
        }
        return 8;
    }

    IDxcBlob* blob = nullptr;
    hr = result->GetResult(&blob);
    if (FAILED(hr) || !blob) { printf("FAIL GetResult 0x%08lx\n", (unsigned long)hr); return 9; }

    const unsigned char* p = (const unsigned char*)blob->GetBufferPointer();
    size_t n = blob->GetBufferSize();
    printf("ok   DXIL blob: %zu bytes\n", n);

    // Verify the CONTAINER, not just a magic anywhere in the blob. This matters:
    // the outer fourcc is "DXBC", which itself ends in "BC", so a naive search for
    // "BC\xC0\xDE" matches the fourcc plus the first two bytes of the hash. That
    // false positive is exactly how an earlier check wrongly concluded the game's
    // corpus contained bitcode. Parse the parts instead.
    auto u32 = [&](size_t o) { return (unsigned)p[o] | ((unsigned)p[o+1] << 8)
                                    | ((unsigned)p[o+2] << 16) | ((unsigned)p[o+3] << 24); };
    bool okFourcc = (n > 32 && memcmp(p, "DXBC", 4) == 0);
    unsigned nparts = okFourcc ? u32(28) : 0;
    printf("%s outer container fourcc 'DXBC' (%u parts)\n", okFourcc ? "ok  " : "FAIL", nparts);

    // Walk every part with the cooked-PSO helper (same container skeleton).
    XtlDxbcPartInfo parts[64];
    uint32_t nfound = scarab_cooked_pso_enum_parts(p, (uint32_t)n, parts, 64);
    int dxilPart = -1, acccPart = -1, acgsPart = -1;
    for (uint32_t i = 0; i < nfound; i++) {
        unsigned char f[5] = { (unsigned char)(parts[i].fourcc & 0xff),
                               (unsigned char)((parts[i].fourcc >> 8) & 0xff),
                               (unsigned char)((parts[i].fourcc >> 16) & 0xff),
                               (unsigned char)((parts[i].fourcc >> 24) & 0xff), 0 };
        printf("     part %-4s size=%u\n", (const char*)f, parts[i].size);
        if (parts[i].fourcc == SCARAB_COOKED_PSO_FOURCC_DXIL) dxilPart = (int)parts[i].offset;
        if (parts[i].fourcc == SCARAB_COOKED_PSO_FOURCC_ACCC) acccPart = (int)parts[i].offset;
        if (parts[i].fourcc == SCARAB_COOKED_PSO_FOURCC_ACGS) acgsPart = (int)parts[i].offset;
    }

    bool nested = false, bitcode = false;
    if (dxilPart >= 0) {
        const unsigned char* q = p + dxilPart + 8;   // part payload
        nested  = (memcmp(q + 8, "DXIL", 4) == 0);   // nested container tag
        // The bitcode payload begins at +24 in the nested container. This offset
        // is also where the CONSOLE container puts its XDAT microcode blob -- same
        // part, same offset, different payload. That equivalence is the whole
        // basis of the shader bridge's container strategy.
        bitcode = (memcmp(q + 24, "BC\xC0\xDE", 4) == 0);
    }
    if (dxilPart >= 0) {
        printf("%s nested 'DXIL' tag in the DXIL part\n", nested ? "ok  " : "FAIL");
        printf("%s LLVM bitcode magic 'BC C0 DE' at payload+24\n", bitcode ? "ok  " : "FAIL");
    }

    // If the compiler handed back a *cooked* console PSO instead, that is not a
    // failure -- it is the console path working. Parse what we can and say so.
    bool consoleContainer = false;
    if (acccPart >= 0 || acgsPart >= 0) {
        consoleContainer = true;
        printf("ok   cooked console part present (%s%s)\n",
               acccPart >= 0 ? "'ACCC'" : "", acgsPart >= 0 ? "'ACGS'" : "");
        if (acccPart >= 0) {
            XtlCookedPsoView cv;
            XtlCookedPsoResult cr =
                scarab_cooked_pso_view_from_container(p, (uint32_t)n, &cv);
            printf("%s cooked compute PSO view: %s (packet=%u isa=%u)\n",
                   cr == XTL_CSO_OK ? "ok  " : "note",
                   scarab_cooked_pso_result_str(cr), cv.packet.size, cv.cs_isa.size);
        }
    }

    FILE* f = fopen(out, "wb");
    if (f) { fwrite(p, 1, n, f); fclose(f); printf("ok   wrote %s\n", out); }

    blob->Release(); result->Release(); compiler->Release();
    src->Release(); utils->Release();
    // Pass if we got a real DXIL container, or if the console compiler produced a
    // cooked one on purpose. The synthetic container self-test must always pass.
    const bool pass = cso_ok && seam_ok && okFourcc &&
                      (consoleContainer || (nested && bitcode));
    printf(pass ? "== RESULT: PASS (real DXIL produced locally) ==\n"
               : "== RESULT: FAIL ==\n");
    return pass ? 0 : 1;
}
