# Path to a frame

Status: **plan, not started.** Written after measuring the tree as it stands
(2026-11-30, `f024b6f`). Companion to `docs/ROADMAP.md`, whose phase order puts
shader coverage first; this document reorders work around one question: what is
the shortest honest path to pixels on a screen, and which of today's tracks do
not shorten it.

## What "a frame" means here, in three steps

| gate | what it shows | depends on |
|---|---|---|
| **F1** | a triangle drawn through `d3d12_xs.dll` and presented to a real PC swapchain | nothing new (device path is green today) |
| **F2** | the same triangle presented through the *console* present path (`DXGIXPresentArray`, queue `PresentX`, frame pacing) | present-adapter given real swapchain ops |
| **F3** | a retail title's own first frame | content pipeline (DStorage queue) + the shaders that frame binds |

F1 and F2 are milestone **v0.2.0** in `docs/MILESTONES.md`. F3 is v1.0.0. The
point of splitting them is that F3 is not one problem; it is three, and two of
them (content, shaders) are much larger than the frame itself.

## Measured state today

Everything below is this host, this tree, one run — not a recollection.

- **F1 is done, and it found the real ABI problem.** Evidence run
  (`artifacts/probes/f1-triangle-2026-11-30.cpp`, image at
  `artifacts/triangle-f1.png`): device → queue → allocator → command list →
  root signature → **DXIL graphics PSO** → committed resources → draw →
  readback, every call `S_OK`, 64,800 lit pixels of 230,400, through
  `d3d12_xs.dll` and the extension wrapper on vkd3d/lavapipe. The wrapper log
  shows `CreateCommandList -> list wrapper` and `ExecuteCommandLists(1) -> 1
  wrapper list(s) replaced by their PC list`.
  **One condition:** it is compiled against the **PC** `d3d12.h`. The same
  program compiled against the console `d3d12_xs.h` fails at
  `CreateCommandList` — see the next bullet.
- **The console header's device is not a COM object.** `ID3D12Device` in
  `xbox/include/gen9/d3d12_xs.h` carries data members
  (`m_NullConstantBufferAddress`, `m_OutOfLineFlags`, `m_pFunction`) and every
  device method is a `D3DINLINE` wrapper that calls through the **function
  table** at `m_pFunction`. Our wrapper returns an `ID3D12Device4`-derived COM
  object, so console-compiled callers read a garbage table pointer and land on
  arbitrary slots (observed: a `CreateCommandList` call arriving at
  "X-slot 73 -> E_NOTIMPL"). This, not slot ordering, is why a GDKX sample
  cannot drive the layer: the object *layout* is the contract.
  Consequence for the ladder: v0.2.0's "vendor sample runs against our
  `d3d12_xs.dll`" requires a console-shaped device object (console member
  layout + a `D3D12Device_Function_Table`), not a subclass with appended
  slots. The appended-slot table stays necessary but is not sufficient.
- **Presentation: not wired.** `DXGIXPresentArray` increments a counter and logs
  "PC swapchain Present() not yet wired". The present-adapter's translation
  tables are complete and gated (G11) against **mocked** swapchain ops; no real
  `IDXGISwapChain` has ever been called by this layer.
- **Shaders: 0 of 25,321 translated.** The warm-up pass runs, the cache works,
  and every entry is a refusal (`code 10`). The loop closes for one shader
  (`tools/phase1_close.py`), through Python tooling only — the C++ seam still
  returns nothing.
- **The title runs to its content pipeline and stops.** 587/587 imports bind
  (0 stubbed when the vendor DLLs and the scratch directory are on `--deps`).
  Then: `XCRDAPI: DStorageGetFactory [recorded]`, `SetStagingBufferSize(32 MiB)
  [recorded]`, and an `int3` at `<title>+0x2237178`, where the title traps on a
  validation call returning false. With `--skip-asserts` it survives 17 more
  traps — the pattern is `call *0x30(%rax)` then `int3`, i.e. *assert on a
  failed HRESULT* — and then faults at `c0000005` with `rcx=0101010101010101`
  (uninitialised-fill pattern), i.e. the title is reading a struct this shim
  returns success for but never fills.
- **The refused call is `IDStorageFactoryX2::CreateQueue`.** `xcrdapi` answers
  `OpenFile`/`GetHandle` for real and refuses `CreateQueue`/`CreateQueue1` with
  `E_NOTIMPL` ("no storage queue exists in this shim"). Content streaming is how
  the title loads everything, so nothing downstream of it is reachable.

## The claim this plan rests on

**A frame does not need the shader translator.** It needs the *shaders that frame
binds* to be valid DXIL. The runtime accepts DXIL; the cache is keyed by payload
hash and can be filled offline (`tools/shader_cache_build.py`); the chain that
produces DXIL from console microcode closes for one shader today. So the first
title frame needs a handful of hand-worked shaders, not 25,321 — and the count
of "a handful" is measurable: log the payloads the title actually asks for and
translate those.

The bulk translator is what turns "a frame" into "playable". It is not what
stands between here and the first frame, and sequencing it first is what burns
time without producing a screen.

## Work, in order

### F1 — triangle (done 2026-11-30, 1 day)

Window, root signature, PSO, vertex buffer, `DrawInstanced`, offscreen target,
readback, PNG. Shader source is HLSL compiled to DXIL at build time by the GDK's
own `dxc.exe`; nothing touches the console shader path.

Assert **pixels, not frames**: the gate counts lit pixels against the clear
colour and fails on a black frame. Result: 64,800 of 230,400 lit, triangle
apex up, saved as `artifacts/triangle-f1.png`.

Compiled against the **PC** `d3d12.h` and loaded `d3d12_xs.dll` by name. That is
the forward path, and it is the only one that works today — see the console
object-layout finding above. The follow-up work this exposed is *not* the
triangle; it is making the layer hand out a console-shaped device (F1b).

### F1b — the console object contract (device: **done 2026-11-30**; lists: open)

Measured from the title's own call sites, so this is evidence, not design:

- A console object has **no COM vtable**: qword 0 is the function table, and a
  console-compiled caller does `mov rax,[obj]; call [rax+N]`.
- The byte at **+0x18** is `ID3D12Device::m_OutOfLineFlags`. Zero makes the
  caller inline the console's own implementation; non-zero makes it call through
  the table.
- Our `DeviceWrapper` had `m_frameIntervalFlags` at +0x18, zeroed at
  construction — so every console caller took the inline path and read console
  fields we do not have. That was the whole failure.

The fix is the layout: `m_consoleOutOfLineFlags` at +0x18, set to 1, with a
`static_assert` on the offset. Verified with a program **compiled against the
console header**: `D3D12XboxCreateDevice`, `CreateCommandQueue`,
`CreateRootSignature`, `CreateCommittedResource`, `CreateDescriptorHeap` and the
console-slot `SetFrameIntervalX` all `S_OK`, the flag reads 1, and the wrapper
logs the pacing call as `recorded`.

Still open, and it is the large one: **command lists are not table objects**. In
the console header every list method writes IT1 packets into the object's own
putter (`m_Putter`, `m_cpuState`); the function table is only the fallback when
the buffer is full. So a title's draw calls never reach a wrapper method — they
build a command stream in memory we hand it. Closing that means giving out a
console-shaped list (putter + cpu state + table) and decoding the packet stream
into PC calls at submit. That is the work item behind "a title's own frame", and
it belongs with the existing console-DMA component, not the wrapper.

Until that lands, nothing a title draws can be replayed — every device-level
call it makes already works.

### F2 — the same frame through the console path (3–5 days)

1. Give `XtlPresentOps` a real implementation over `IDXGISwapChain1`: present,
   `GetFrameStatistics` mapped field-by-field, wait, max-frame-latency. Every
   field the PC cannot supply stays zero and is graded `recorded`, as the header
   already promises.
2. Route `DXGIXPresentArray` through `scarab_present_array`, and the queue's
   `PresentX` through the same adapter. One path, two entry points.
3. Frame pacing at the corrected slots (78/79/80, `f024b6f`): `SetFrameIntervalX`
   → sync interval, `ScheduleFrameEventX`/`WaitFrameEventX` → present + wait,
   with the divergence logged.
4. Gate: F1's triangle, presented 60 times through `DXGIXPresentArray` and
   through `PresentX`, with the pacing calls visible in the log and the
   recorded/real grade on each.

This is v0.2.0's exit criteria minus the vendor sample, and it is the last
missing piece of the *frame* itself.

### F3a — the content pipeline (1–2 weeks)

Implement `IDStorageQueueX` in `xcrdapi` for real: enqueue request, submit,
fence, status array, `Close`. The GDK header carries the vtable order and the
structs; the PC side is an overlapped `ReadFile` per request (DirectStorage on
Windows if present, the synchronous path otherwise), completions published into
the status array the title polls.

Gate: a file read end-to-end through the shim, bytes compared, status codes
checked for success *and* for a failed request. Refusals only for what has no PC
equivalent — this does.

Then re-run the title and name the next blocker. Expect more of them; each one
should be a small shim, not an architecture.

### F3b — the shader set that frame binds (days, not weeks)

1. Log the payload hash of every shader the seam is asked for during a boot.
2. Take the first N, translate them by hand with the existing chain
   (`tools/phase1_probe.py` → `hlsl_emit.py` → DXC), and ship the result as a
   populated cache via `tools/shader_cache_build.py`.
3. Gate: the runtime answers from that cache with `translated`, not `refused`,
   for exactly those payloads.

Only after F3b does the coverage treadmill in
`docs/plans/2026-12-01-shader-translation-layer.md` (4–6 weeks) become the thing
that stands between "a frame" and "a game".

## What not to do

- **Do not port the translator into the layer before F1/F2 exist.** It is the
  largest single block of work in the tree and it cannot be seen working
  without a present path and a content pipeline underneath it.
- **Do not extend the memory policy further.** The UMA work is implemented,
  gated, and has no caller in the runtime; more of it cannot move a frame.
- **Do not add another offline tool** that measures something no gate consumes.
  The census, the warm-up and the phase-1 probe already answer "how much" —
  what is missing is the path they measure.
- **Do not fake success in `xcrdapi` to get past the asserts.** The
  `01010101` fault is exactly what a recorded-but-unfilled struct produces one
  call later.

## Honest estimate

| gate | effort | risk |
|---|---|---|
| F1 | 1–2 days | low — device path is already green |
| F2 | 3–5 days | medium — console plane params vs one PC swapchain |
| F3a | 1–2 weeks | medium — queue ABI is in the header, completion semantics are not |
| F3b | days per shader batch | high — first shader will surface binding gaps |
| first title frame | **3–6 weeks** from F1 starting | the unknowns are content semantics, not graphics |

If "a frame" means *any* frame, F1 is this week. If it means *the title's*
frame, it is a month-plus, and the order above is what keeps every week
producing something visible.