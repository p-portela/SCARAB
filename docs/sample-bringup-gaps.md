# What the GDKX samples need from Scarab, per sample

Measured 2026-12-01 from the six samples extracted into the harness
(`/tmp/gdkx/GDKSamples/Graphics/`), by reading what each one *calls* and checking
each name against this tree. This is the grounding for sample work: it separates
what Scarab already answers, what it refuses on purpose, and what is simply
absent. It is not a plan, and nothing here is estimated from memory.

## What every sample gets today

| layer piece | state | evidence |
|---|---|---|
| Device creation (`D3D12XboxCreateDevice`) | **served** | bridge export #13 (`objdump -p build/components/runtime-bridge/d3d12_xs.dll`), documented at `docs/d3d12-xs-bridge.md:142` |
| Frame model (`SetFrameIntervalX`, `ScheduleFrameEventX`, `WaitFrameEventX`, `PresentX`) | **served** | `wrap.cpp`; the policy is `docs/d3d12-xs-wrapper.md` §9 |
| Console memory (`XMemAlloc`/`XMemFree`/…) | **served** | `components/memory-adapter/src/xmem.cpp`, gate **G8** |
| Input (`GameInput` create/register, `XInputGetState`) | **served** | `components/game-input/`; the samples use GameInput, which is why they need `-DUSING_GAMEINPUT` |
| Swizzle/Tiling (`XGSuggestSwizzleMode`, `XGComputeTileShape`) | **served, oracle-verified** | gate **G9** against the vendor `xg_xs.dll` |

## What is absent for all of them

| missing | who calls it | why it matters |
|---|---|---|
| `XSystemGetDeviceType` | every sample's `DeviceResources` | they branch on the device type (Scarlett vs XboxOne); answering "Scarlett" is the whole fix |
| `XGameRuntimeUninitialize` | every sample, at exit | trivial, but today it binds to nothing |
| `XDisplayTryEnableHdrMode`, `XDisplayHdrModePreference/Result` | the HDR-capable samples | the HDR branch cannot even be entered; this is the same surface v0.5.0 #4 gestures at |
| `GetFrameStatisticsX` | `FramePacing` | **refused on purpose** (`wrap.cpp:1645`, asserted by a gate): there is no PC frame model to report |

## The gap that is not a shim: shaders

Every sample's pipeline state carries **console FSSM shader blobs**. A sample can
create its device, allocate, pace and present today — `Simple120Hz` does — and
still draw nothing, because the blobs have to become something a PC runtime
accepts. That is v0.4.0 (the FSSM → RDNA2 → DXIL/SPIR-V chain), and it is the one
gap standing between "runs" and "renders" for all six. `Simple120Hz`'s frames are
clear-colour for exactly this reason.

## Per sample

| sample | needs beyond the common set | closest blocker |
|---|---|---|
| **Simple120Hz** | nothing new | shaders. It runs today (measured: 16,379 presents in a 90 s run) and presents grey |
| **SimpleHDR** | `XDisplayTryEnableHdrMode` + HDR mode plumbing | the HDR branch is unreachable; then shaders |
| **HistogramCS** | compute shader translation + readback | shaders (the queue and copy-back path already work) |
| **SimpleMeshlet** | mesh-shader PSO path (+ `XSystemGetDeviceType`) | shaders; mesh shaders are a distinct PSO shape our layer has never seen |
| **SimplePBR** | texture path (DDS load + swizzle ✓) + PBR shaders + `XDisplay*` | shaders; the texture/layout side is already oracle-verified |
| **FramePacing** | frame statistics (`GetFrameStatisticsX`) + `XGame` lifecycle + UITK UI | the statistics are **refused by design**, so this one cannot be finished on this host at all |

## Build-side gaps (the harness, not the layer)

Kept separate because they are not Scarab's problem and they cost most of the time:

1. The kit's shader headers are **generated** at build time; the harness has only
   the ones an earlier sample needed (`XboxGamingScarlett*.inc`). Effect sources
   that need new ones cannot compile until they are generated.
2. The kit assumes an MSVC-ish header shape in places. 63 sites of
   `defined(_MSC_VER) || !defined(_WIN32)` needed `|| defined(GDKX_CONSOLE_HEADERS)`
   so the *MSVC* branch (by-value `GetDesc`, no-arg
   `GetGPUDescriptorHandleForHeapStart`) is taken — that is the shape the console
   header actually implements.
3. Needed build flags: `-DUNICODE -D_UNICODE` (`IDC_ARROW` was coming out `char*`),
   `-DUSING_GAMEINPUT` (`GamePad::c_MergedInput` is behind it),
   `-D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00` (`CreateFile2` in the kit's BinaryReader).
4. Case hops: `GXDK.h` → `gxdk.h`, and the literal `FullScreenQuad\FullScreenQuad.h`
   include.
5. `Kits/UITK` does not compile with clang (exception specifications, `std::exception`
   conversion) — blocks `FramePacing` before any Scarab consideration.
