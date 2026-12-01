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
#include <vector>

#include "dxcapi.h"

#include "cooked_pso.h"
#include "shader_bridge.h"
#include "shader_dxc.h"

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
    // A bare FSSM payload has no interface, so the seam refuses it *by name*
    // (code 14) rather than inventing a signature. A container goes through the
    // full chain; this fixture is a payload only.
    ok = ok && tr == 14 && blob == nullptr && blob_size == 0 && diag[0] != '\0' &&
         strstr(diag, "interface") != nullptr;

    // a non-FSSM blob is rejected, not mis-parsed
    unsigned char notfssm[0x100];
    memset(notfssm, 0, sizeof(notfssm));
    memcpy(notfssm, "DXBC", 4);
    int r2 = scarab_shader_unwrap(notfssm, sizeof(notfssm), nullptr, nullptr, nullptr);
    ok = ok && r2 != 0;

    // the status line is always available and names the blocker
    // The status line must name what actually limits coverage now: the body
    // emitter, not a decoder.
    const char* status = scarab_shader_chain_status();
    ok = ok && status && strstr(status, "emit") != nullptr;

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

// ---------------------------------------------------------------------------
// D1: validate what DXC produced, when a validator is present.
//
// The compiler is driven with -Vd (no validation) on purpose: producing output
// must not require dxil.dll beside it. The cost of that choice is that "a
// container appeared" stops meaning "DXIL the runtime will accept appeared" -- a
// magic number is not a validation. So when dxil.dll is reachable this validates
// the blob and the result is part of the gate; when it is not, the run says so
// and SKIPs rather than report a pass it did not earn.
// ---------------------------------------------------------------------------
// The two IIDs this needs, spelled out: clang-mingw ignores __declspec(uuid),
// so __uuidof is unusable (see third_party/dxc/dxc_iids.h for the values and the
// reason). Defined here, file-local, because that header's `extern "C" const`
// would collide when the layer's shader_dxc.cpp also includes it.
static const GUID kIID_DxcBlob =
    {0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
static const GUID kIID_DxcValidator =
    {0xa6e82bd2, 0x1fd7, 0x4826, {0x98, 0x11, 0x28, 0x57, 0xe7, 0x97, 0xf4, 0x9a}};

struct BlobView final : IDxcBlob {
    const void* data;
    SIZE_T size;
    LONG refs;
    BlobView(const void* d, SIZE_T s) : data(d), size(s), refs(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(iid, kIID_DxcBlob) || IsEqualIID(iid, IID_IUnknown)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&refs);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return const_cast<void*>(data); }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
};

// 0 validated, 1 rejected, 2 no validator reachable. `why` says which, always.
static int validate_dxil(const char* near_dll, const void* blob, size_t size,
                         char* why, size_t why_cap) {
    char path[1024] = {0};
    const char* found = nullptr;
    if (const char* env = getenv("SCARAB_DXIL_VALIDATOR")) {
        FILE* probe = fopen(env, "rb");
        if (probe) { fclose(probe); found = env; }
    }
    // Default: dxil.dll sits beside the compiler it belongs to.
    if (!found && near_dll && near_dll[0]) {
        const char* slash = strrchr(near_dll, '/');
        const char* bslash = strrchr(near_dll, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
        if (slash) {
            const size_t dir = (size_t)(slash - near_dll) + 1;
            if (dir + 9 <= sizeof(path)) {
                memcpy(path, near_dll, dir);
                memcpy(path + dir, "dxil.dll", 9);
                FILE* probe = fopen(path, "rb");
                if (probe) { fclose(probe); found = path; }
            }
        }
    }
    if (!found) {
        snprintf(why, why_cap, "no dxil.dll found (set SCARAB_DXIL_VALIDATOR to nominate one)");
        return 2;
    }

    HMODULE mod = LoadLibraryA(found);
    if (!mod) {
        snprintf(why, why_cap, "LoadLibrary(%s) failed (error %lu)", found,
                 (unsigned long)GetLastError());
        return 2;
    }
    auto create = (HRESULT(__stdcall*)(REFCLSID, REFIID, LPVOID*))GetProcAddress(
        mod, "DxcCreateInstance");
    if (!create) {
        snprintf(why, why_cap, "%s exports no DxcCreateInstance", found);
        FreeLibrary(mod);
        return 2;
    }
    IDxcValidator* val = nullptr;
    HRESULT hr = create(CLSID_DxcValidator, kIID_DxcValidator, (LPVOID*)&val);
    if (FAILED(hr) || !val) {
        snprintf(why, why_cap, "%s offers no CLSID_DxcValidator (hr=0x%08lx)", found,
                 (unsigned long)hr);
        FreeLibrary(mod);
        return 2;
    }

    BlobView view(blob, size);
    IDxcOperationResult* res = nullptr;
    hr = val->Validate(&view, DxcValidatorFlags_Default, &res);
    int rc = 1;
    if (FAILED(hr) || !res) {
        snprintf(why, why_cap, "IDxcValidator::Validate returned 0x%08lx", (unsigned long)hr);
    } else {
        HRESULT status = E_FAIL;
        res->GetStatus(&status);
        if (SUCCEEDED(status)) {
            snprintf(why, why_cap, "%s accepted the blob", found);
            rc = 0;
        } else {
            IDxcBlobEncoding* msg = nullptr;
            if (SUCCEEDED(res->GetErrorBuffer(&msg)) && msg && msg->GetBufferSize()) {
                size_t nb = msg->GetBufferSize();
                if (nb > why_cap - 1) nb = why_cap - 1;
                memcpy(why, msg->GetBufferPointer(), nb);
                why[nb] = 0;
            } else {
                snprintf(why, why_cap, "validated as invalid (hr=0x%08lx)", (unsigned long)status);
            }
        }
        res->Release();
    }
    val->Release();
    FreeLibrary(mod);
    return rc;
}

// D3D12_ROOT_SIGNATURE_DESC, spelled out: d3d12.h is not vendored here, and the
// struct is a documented ABI, not something to guess at.
struct RootSignatureDesc {
    unsigned int num_parameters;
    const void* parameters;
    unsigned int num_static_samplers;
    const void* static_samplers;
    unsigned int flags;
};

// A real serialized root signature, from the platform's own serialiser. The
// layout of that blob is deliberately NOT inferred here: d3d12.dll exports
// D3D12SerializeRootSignature, so the host contract comes from the host -- and
// that is the reference blob B3's other half (serialising one from the FSSM
// record) has to be measured against rather than guessed at.
// 0 got one (into `out`), 2 no serialiser on this host.
static int make_root_signature(std::vector<unsigned char>& out, char* why, size_t why_cap) {
    HMODULE mod = LoadLibraryA("d3d12.dll");
    if (!mod) {
        snprintf(why, why_cap, "no d3d12.dll (error %lu)", (unsigned long)GetLastError());
        return 2;
    }
    auto serialize = (HRESULT(__stdcall*)(const RootSignatureDesc*, unsigned int, IDxcBlob**,
                                          IDxcBlob**))GetProcAddress(mod,
                                                                     "D3D12SerializeRootSignature");
    if (!serialize) {
        snprintf(why, why_cap, "d3d12.dll exports no D3D12SerializeRootSignature");
        FreeLibrary(mod);
        return 2;
    }
    RootSignatureDesc desc{};
    desc.flags = 0;
    IDxcBlob* blob = nullptr;
    IDxcBlob* err = nullptr;
    const HRESULT hr = serialize(&desc, 1 /* D3D_ROOT_SIGNATURE_VERSION_1 */, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err && err->GetBufferSize()) {
            size_t k = err->GetBufferSize();
            if (k > why_cap - 1) k = why_cap - 1;
            memcpy(why, err->GetBufferPointer(), k);
            why[k] = '\0';
        } else {
            snprintf(why, why_cap, "D3D12SerializeRootSignature failed 0x%08lx", (unsigned long)hr);
        }
        if (err) err->Release();
        if (blob) blob->Release();
        FreeLibrary(mod);
        return 2;
    }
    if (err) err->Release();
    out.assign((const unsigned char*)blob->GetBufferPointer(),
               (const unsigned char*)blob->GetBufferPointer() + blob->GetBufferSize());
    blob->Release();          // release before unloading: the vtable lives in the module
    FreeLibrary(mod);
    return 0;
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

    // The compiler path lives in the layer now
    // (components/shader-bridge/src/shader_dxc.cpp): this gate drives the same
    // code the runtime does, not a copy of it.
    void* layer_blob = nullptr;
    size_t layer_blob_size = 0;
    char why[512] = {0};
    const int compiled = scarab_shader_dxc_compile(hlsl, SCARAB_SHADER_STAGE_PS, requested,
                                                   &layer_blob, &layer_blob_size,
                                                   why, sizeof(why));
    if (compiled == 2) {
        // 77 = SKIP (CTest SKIP_RETURN_CODE): the compiler is a vendor artifact,
        // so its absence must not fail the suite on a machine without it. The
        // synthetic container self-tests above still had to pass, so a regression
        // there fails here even with no compiler present.
        printf("SKIP %s\n", why);
        return (cso_ok && seam_ok) ? 77 : 1;
    }
    if (compiled != 0) {
        printf("FAIL compile: %s\n", why);
        return 8;
    }
    printf("ok   compiler driven through the layer's own call path\n");
    const unsigned char* p = (const unsigned char*)layer_blob;
    const size_t n = layer_blob_size;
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

    // D1: the container only means something if DXIL a runtime will accept came
    // out of it. A validator that rejects the blob is a failure, not a warning.
    int validated = 2;
    char vwhy[512] = {0};
    if (!consoleContainer) {
        validated = validate_dxil(dll, p, n, vwhy, sizeof(vwhy));
        if (validated == 0)      printf("ok   %s\n", vwhy);
        else if (validated == 1) printf("FAIL dxil.dll rejected the blob: %s\n", vwhy);
        else                     printf("note %s\n", vwhy);

        // Prove the validator inspects rather than rubber-stamps: the same call
        // on a blob whose bitcode magic is broken must reject it. Without this,
        // "validated" could be a checkmark on a call that always returns success.
        if (validated == 0 && dxilPart >= 0) {
            std::vector<unsigned char> broken(p, p + n);
            broken[(size_t)dxilPart + 8 + 24] = 0x00;   // clobber 'BC' of the bitcode magic
            char bwhy[512] = {0};
            const int rejected = validate_dxil(dll, broken.data(), broken.size(), bwhy, sizeof(bwhy));
            printf("%s a corrupted blob is rejected, not accepted\n",
                   rejected == 1 ? "ok  " : "FAIL");
            if (rejected != 1) validated = 1;   // do not pass on a validator that accepts garbage
        }
    }

    // B3: bind it. The console gets its bindings from the PSO's root signature; a
    // PC shader carries them as an 'RTS0' part. Attach one and check the container
    // comes back whole: every part still there, the new one readable, and the
    // validator still accepting it. A binding that broke the shader would be worse
    // than no binding.
    bool bound_ok = true;
    if (!consoleContainer) {
        // Prefer a real root signature from the platform's serialiser. Fall back to
        // a stand-in only to exercise the container surgery, and say so.
        std::vector<unsigned char> real_rs;
        char rs_why[256] = {0};
        const bool have_real = make_root_signature(real_rs, rs_why, sizeof(rs_why)) == 0;
        if (have_real)
            printf("ok   the platform serialised an empty root signature (%zu bytes)\n",
                   real_rs.size());
        else
            printf("note no platform root signature to attach: %s\n", rs_why);

        static const unsigned char stand_in[] = {0x52, 0x54, 0x53, 0x00, 0x08, 0x00, 0x00, 0x00,
                                                 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        const void* rs = have_real ? (const void*)real_rs.data() : (const void*)stand_in;
        const size_t rs_n = have_real ? real_rs.size() : sizeof(stand_in);

        void* bound = nullptr;
        size_t bound_n = 0;
        const int br = scarab_shader_synthesise_bindings(rs, rs_n, p, n, &bound, &bound_n);
        printf("%s root signature attached (rc=%d, %zu -> %zu bytes)\n",
               br == 0 && bound ? "ok  " : "FAIL", br, n, bound_n);
        bound_ok = (br == 0 && bound != nullptr);

        if (bound_ok) {
            XtlDxbcPartInfo bp[64];
            const unsigned char* bq = (const unsigned char*)bound;
            const unsigned int bn =
                scarab_cooked_pso_enum_parts(bound, (unsigned int)bound_n, bp, 64);
            int rts = -1, dxil2 = -1;
            for (unsigned int i = 0; i < bn; ++i) {
                if (bp[i].fourcc == SCARAB_COOKED_PSO_FOURCC_RTS0) rts = (int)i;
                if (bp[i].fourcc == SCARAB_COOKED_PSO_FOURCC_DXIL) dxil2 = (int)i;
            }
            const bool same = rts >= 0 && bp[rts].size == rs_n &&
                              memcmp(bq + bp[rts].offset + 8, rs, rs_n) == 0;
            const bool kept = dxil2 >= 0 &&
                              memcmp(bq + bp[dxil2].offset + 8 + 24, "BC\xC0\xDE", 4) == 0;
            printf("%s one 'RTS0' part carries the signature\n", same ? "ok  " : "FAIL");
            printf("%s every other part survived, bitcode included\n", kept ? "ok  " : "FAIL");
            bound_ok = bound_ok && same && kept;

            char vwhy2[512] = {0};
            const int v2 = validate_dxil(dll, bound, bound_n, vwhy2, sizeof(vwhy2));
            // A signature attached *after* compilation is rejected, and by name:
            // DXIL validation compares the container's signature against the one the
            // shader was compiled for, so a post-hoc one is incompatible by
            // construction. That is the measurement this pair of checks records -- the
            // route that actually binds is the compile-time one below.
            const bool incompatible_named =
                v2 == 1 && std::strstr(vwhy2, "Root Signature") != nullptr;
            printf("%s a signature attached after compilation is rejected, by name\n",
                   incompatible_named ? "ok  " : "FAIL");
            if (!incompatible_named) bound_ok = false;

            void* o = nullptr;
            size_t on = 0;
            const int r_no = scarab_shader_synthesise_bindings(nullptr, 0, p, n, &o, &on);
            const int r_dup =
                scarab_shader_synthesise_bindings(rs, rs_n, bound, bound_n, &o, &on);
            const int r_nc = scarab_shader_synthesise_bindings(rs, rs_n, "NOPE", 4, &o, &on);
            const bool refused = r_no == 11 && r_dup == 16 && r_nc == 15;
            printf("%s no signature, a second signature and a non-container are refused\n",
                   refused ? "ok  " : "FAIL");
            bound_ok = bound_ok && refused;

            // The route that binds: declare it in the source, so DXC embeds the
            // signature the shader was compiled for and the container validates.
            static const char* with_rs =
                "[RootSignature(\"RootFlags(0)\")]\n"
                "float4 main(float4 pos : SV_Position) : SV_Target { return pos * 0.5f; }\n";
            void* rb = nullptr;
            size_t rn = 0;
            char rw[512] = {0};
            const int rc2 = scarab_shader_dxc_compile(with_rs, SCARAB_SHADER_STAGE_PS, requested,
                                                      &rb, &rn, rw, sizeof(rw));
            if (rc2 == 0 && rb) {
                XtlDxbcPartInfo rp[64];
                const unsigned int rpn =
                    scarab_cooked_pso_enum_parts(rb, (unsigned int)rn, rp, 64);
                bool has_rts = false;
                for (unsigned int i = 0; i < rpn; ++i)
                    if (rp[i].fourcc == SCARAB_COOKED_PSO_FOURCC_RTS0) has_rts = true;
                char rv[512] = {0};
                const int vr = validate_dxil(dll, rb, rn, rv, sizeof(rv));
                void* o2 = nullptr;
                size_t on2 = 0;
                const int dup2 = scarab_shader_synthesise_bindings(rs, rs_n, rb, rn, &o2, &on2);
                printf("%s a shader that declares its root signature carries one\n",
                       has_rts ? "ok  " : "FAIL");
                printf("%s and the validator accepts it (%s)\n", vr == 0 ? "ok  " : "FAIL", rv);
                printf("%s and a second signature is refused, not stacked\n",
                       dup2 == 16 ? "ok  " : "FAIL");
                bound_ok = bound_ok && has_rts && vr == 0 && dup2 == 16;
                free(rb);
            } else {
                printf("FAIL the root-signature variant did not compile: %s\n", rw);
                bound_ok = false;
            }

            free(bound);
        }
    }

    free(layer_blob);
    // Pass if we got a real DXIL container, or if the console compiler produced a
    // cooked one on purpose. The synthetic container self-test must always pass,
    // and a validator that ran must have accepted the blob.
    const bool pass = cso_ok && seam_ok && okFourcc &&
                      (consoleContainer || (nested && bitcode)) && (validated != 1) && bound_ok;
    printf(pass ? "== RESULT: PASS (real DXIL produced locally) ==\n"
               : "== RESULT: FAIL ==\n");
    if (pass && validated == 2 && !consoleContainer) {
        // The blob was not validated because no validator was reachable: SKIP so
        // the gate never reports a pass for a check that did not run.
        printf("SKIP no validator, so the blob was not validated\n");
        return 77;
    }
    return pass ? 0 : 1;
}
