# DLL surface spec — translation-layer target list

Scope: the 16 DLLs in chunk 1002. This is the complete set the layout declares, and all 16 are present.
Purpose: define exactly what a translation layer must satisfy, and what can be replaced outright.

Method: PE import/export table parse (local tooling), plus REA/Ghidra decompilation where noted.
Image base for all package DLLs: `0x180000000`.

## 1. console-specific surface — what must be translated

Only four items in the package are console-specific. The whole runtime shim surface was
**7 functions and 1 unresolved ordinal**; the ordinal is now resolved (§6), so it is
**7 functions**:

| module | imports required | count | translation |
|---|---|---|---|
| `xmem.dll` | `XMemAlloc`, `XMemFree`, `XMemGetWorkingSetStatistics`, `XMemVirtualQuery` | 4 | shim over `VirtualAlloc`/`HeapAlloc` + `GetProcessMemoryInfo` |
| `d3d12_xs.dll` | `D3D12CreateRootSignatureDeserializer`, `D3D12SerializeVersionedRootSignature` | 2 | alias/forward to PC `d3d12.dll` (same export names) |
| `XAudio2_9.dll` | `ord#1` (unnamed ordinal, from `Bink2Scarlett.dll`) | 1 | **resolved: `XAudio2Create`** — no shim needed, the host's stock `XAudio2_9.dll` satisfies it (§6) |
| `consoleBvhBuilder.dll` | — (this *is* an console component) | — | **drop on PC**; use native D3D12 DXR on `ID3D12GraphicsCommandList4` |

Consumers of the console-only modules:
- `xmem.dll` ← `consoleBvhBuilder.dll`, `Bink2Scarlett.dll`, `amd_fidelityfx_upscaler_console.dll`
- `d3d12_xs.dll` ← `consoleBvhBuilder.dll`, `amd_fidelityfx_upscaler_console.dll`
- `KERNEL32.dll` ← exactly one file in the set (not all of them)

## 2. Everything else is standard Windows or replaceable

| module | what it is | action |
|---|---|---|
| `msvcp140*`, `vcruntime140*`, `concrt140`, `vccorlib140`, `vcomp140` | VC++ redistributables | none — identical on PC |
| `libHttpClient.console SDK.dll` | MS libHttpClient (console SDK flavour) | replace with libHttpClient's Windows build |
| `XCurl.dll` | Microsoft's curl fork | replace with libcurl (exports are `curl_*`) |
| `Bink2Scarlett.dll` | RAD Bink 2 video for Scarlett | replace with Bink 2 Windows build (licensed) |
| `amd_fidelityfx_loader/upscaler_console.dll` | FidelityFX loader + FSR4-int8 | replace with desktop FidelityFX SDK (see §4) |
| `amd_fidelityfx_*` (framegen) | referenced by the loader, **not shipped in this build** | optional; absence is handled |

## 3. consoleBvhBuilder.dll — XDXR (decompiled, REA)

- Exports the C++ class `consoleBvhBuilder` (12 exports), including
  `BuildRaytracingAccelerationStructure`, `...Batched2X`, `RehydrateRaytracingAccelerationStructure*`,
  `CopyRaytracingAccelerationStructure`, `Set64BitMortonCodes`, `GetRaytracingAccelerationStructurePrebuildInfo`.
- Depends on XDXR-only types: `D3D12CONS_XDXR_STREAM_DESC`,
  `D3D12CONS_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2`.
- Written against standard PC interface revisions: `ID3D12Device11`, `ID3D12GraphicsCommandList4/6/8`.
- Pass/shader inventory recovered from strings: MortonCodesCalculator, RadixSort* (PrefixSum64→4096),
  BitonicSort, BuildKDOP, BuildApexPointMap, BVH4Builder, Construct/Refit, TreeletReorder, WritePartitions,
  Load{Instances,Primitives,Triangles,ProceduralGeometry}, and the rehydration/decompression set.
- Limit string: "This version of XDXR limits the maximum BVH size to 2GB."
- `Set64BitMortonCodes(bool)` decompiles to a single store (`DAT_1800d7b4c = param_2`); that global is
  read by the prebuild-info sizing routine — the setter is live, not vestigial.
- Error path is a C++ `_CxxThrowException` with HRESULT `0x80070057`, preceded by `OutputDebugStringW`
  ("D3D12 XDXR Error: …"). Not a raw `int3` trap.

## 4. FidelityFX loader — runtime binding (decompiled, REA)

`ffxCreateContext` dispatches on effect-type bits 16–23 of the first dword of the create params
(`*param_2 & 0xff0000`): `0x10000` → upscaler, `0x20000` → framegeneration. `FUN_180001000` resolves
the provider: `GetModuleHandleA(name)` → `LoadLibraryA(name)` → `GetProcAddress` for
`ffxCreateContext`, `ffxDestroyContext`, `ffxConfigure`, `ffxQuery`, `ffxDispatch`. Provider module
names are the DLL filenames themselves.

⇒ **There is no static link to the FFX modules; substitution by filename is a working seam.**
The upscaler is FSR4-int8 with AMD-cooked PSOs (`ACO ('ACCC')`, `ffxProvider_FSR4_Int8`,
`Fsr4Int8UpscalerModel`) built from `amdinternal` — so the seam is proven but whether a public PC FSR4
build exposes an equivalent int8 model is **unverified**.

## 5. PC-side reference artifacts acquired (for comparison)

- `vendor/d3d12/x64/D3D12Core.dll` — D3D12 Agility SDK **1.620.2**, 4,874,024 bytes,
  sha256 `70a6d47d335b4a15180544c01a35b84474522a369dc582d85fe057313a3aeaa0`.
- `vendor/d3d12/x64/D3D12Core.pdb` — 8,163,328 bytes (**symbolicated PC side**).
- `vendor/d3d12/include/` — `d3d12.h`, `d3d12.idl`, `d3d12shader.h`, `d3dcommon.h`, `d3dx12_core.h`.

Note: `D3D12Core.dll` exports only **2** names — `D3D12GetInterface` (rva `0x14fa0`) and `D3D12SDKVersion`.
The familiar entry points (`D3D12CreateDevice`, `D3D12SerializeVersionedRootSignature`, …) live in the OS
`d3d12.dll`, which the NuGet redist does **not** ship. console has no such split: `d3d12_xs.dll` is both
loader and core. ⇒ The correct PC counterpart for `d3d12_xs.dll` is the **pair** (`d3d12.dll` + `D3D12Core.dll`),
and comparison must be interface/vtable-oriented, not export-oriented.

## 6. Open items

Items 1 and 2 were open only because the corresponding Microsoft binaries were not in this tree. Both
are now resolved from the GDK installation rather than from a leak.

- ~~`XAudio2_9.dll` `ord#1` unresolved~~ — **resolved: `XAudio2Create`.** `Bink2Scarlett.dll` imports
  it by ordinal with no name. The GDK ships `XAudio2_9.dll` (589,824 bytes) with 10 exports at ordinal
  base 1, and ordinal 1 is `XAudio2Create` (2 `CreateAudioReverb`, 3 `CreateAudioVolumeMeter`,
  4 `CreateFX`, 5 `X3DAudioCalculate`, 6 `X3DAudioInitialize`, 7 `CreateAudioReverbV2_8`,
  8 `XAudio2CreateV2_9`, 9 `XAudio2CreateWithVersionInfo`, 10 `XAudio2CreateWithSharedContexts`),
  read straight out of the export directory (`AddressOfNames` +32, `AddressOfNameOrdinals` +36).
  **No shim is needed for this one:** `XAudio2_9.dll` is a stock Windows component, so the host's own
  copy satisfies the ordinal import — the shim surface is one item smaller than it looked.
- ~~console-side `d3d12_xs.dll` not obtainable~~ — **resolved.** The GDK 261000 console runtime is present
  (`xbox/bin/gen9/d3d12_xs.dll`, 51,656 bytes, 116 exports) with its import library
  (`xbox/lib/gen9/d3d12_xs.lib`) and a matching `d3d12_xs.pdb`. The export-contract gate now verifies
  against it: 116/116 names + ordinals and 93/93 GUID bytes identical — and the same result against the
  rip's copy, so both builds agree on the contract.
- **Console headers are available directly, so no `.cab` extraction is needed.** The installed GDK (with
  console extensions, 261000) carries the console headers (`xbox/include/gen9/`: `d3d12_xs.h`,
  `d3d12shader_xs.h`, `d3dx12_xs.h`, `dxcapi_xs.h`, `xg_xs.h`, `aco_xbox.h`, `aco_compute_pso.h`,
  `dstorage_xs.h`) and the console system DLLs **with their PDBs** (`GXDK/gameKit/symbols/`: `d3d12_xs`,
  `XAudio2_9`, `ntdll`, `kernelbase`, `combase`, `audioses`, `mfh264dec`, `mfhevcdec`, `mfreadwrite`,
  `xdxr`, `hix_xs`, `gamecoreclient`; and `GXDK/toolKit/symbols/Scarlett/`: `xbsc_xs.pdb`,
  `dxcompiler_xs.pdb`, `dxc.pdb`, `xdxrofflinebvh.pdb`). Whether the installer bundle's hashed `.cab`
  files contained the console payload is therefore moot for this tree.
- ~~the true signatures of the unknown-arity exports~~ — **resolved from the console headers.**
  Every console-only free function exported by `d3d12_xs.dll` was checked against Microsoft's own
  headers: 13 are declared (with exact prototypes) and 2 are not. Three of the declared ones were
  being stubbed with the *wrong* ABI, not merely an untyped one — `D3D12ZeroMemoryX` (declared
  4-arg range/flags form, bridge is `void(void*, SIZE_T)`), `D3D12XboxGetProcessDebugFlags`
  (declared to **return by value**, bridge writes through a `UINT*`) and
  `D3D12XboxEnableMemoryProfiling` (declared `(UINT64*, UINT64, UINT64*)`, bridge is `(WINBOOL)`).
  The two with **no declaration anywhere** — `InternalDriverCallX` (116) and `PixGetPixieEntryPoints`
  (2) — keep their safe stub, explicitly. Full table in `docs/d3d12-xs-bridge.md` §4; the source
  fix is owned by the runtime-bridge workstream.
- **L1 (OS translation layer) seam inventoried.** The console system DLLs the kit ships with PDBs
  are classified by role, PC-equivalence and shim need: forward-by-name (`ntdll`, `kernelbase`,
  `kernel32legacy`, `combase`, `audioses`, `mfreadwrite`, `mfh264dec`, `mfhevcdec`), API-forward
  (`GameInput` → PC GameInput; `d3d12_xs`/`d3d12_x` → the D3D12 pair), genuine translation
  (`xdxr` → DXR), and no-PC-counterpart stubs (`hix_xs` GPU-hang investigator,
  `XFrontPanelDisplay`, `GCXAudioExt` XMA codec, `xbtp` developer transport). Scoped, not
  implemented — see `artifacts/handoff/t07-notes.md` §3.
- **`GameOS.Xvd` (kit copy) is encrypted — verdict unchanged.** 372,441,088 bytes, `msft-xvd`
  header at `0x200`, payload at 7.68–8.00 bits/byte from 64 KiB on, no module/filename string
  anywhere, and 0 valid PE images among 5,742 `MZ` byte-pairs. Same verdict as the package copy's
  system image: not a source of system DLLs. The L1 DLLs come from `GXDK/gameKit/symbols/`, not
  from this image. Evidence: `artifacts/handoff/t07-notes.md` §4.
