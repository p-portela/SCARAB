# Milestones

Versions are **milestones, not checkpoints**. A version tag is placed only when every
exit criterion of that milestone is met and evidenced; work between milestones carries no
tag. (Earlier in the project the tag moved on each notable commit — v0.1.0 "initial
repository", v0.2.0 "rename", v0.3.0 "bytecode pinned". Those three are pre-milestone
development tags and do not map to the ladder below; see the note at the end.)

Rules for a version tag:

1. Every exit criterion is met, and each is backed by a run that can be repeated from a
   clean clone (`docs/BUILDING.md`), not by a claim.
2. The gates that cover the milestone's area are green on **both** hosts where they apply
   — Windows natively (primary) and Linux (secondary).
3. The tag is annotated, and the tag message names the criteria it closes.
4. Nothing in a milestone is skipped to reach the next one. A milestone that regresses an
   earlier one is not released.

Status vocabulary: **met** (evidenced), **partial**, **not met**.

---

## v0.1.0 — Structural

What it means: the project exists as a real, buildable, contract-checked layer, with the
architecture settled and the ABI proven. No title runs yet.

Exit criteria

| # | criterion | status |
|---|---|---|
| 1 | `ctest` green on Linux (secondary host) | **partial** — 15 of 18 gates green on 2026-11-30; `G4_integration` and `G7_backend_identity` fail on the fence after `ExecuteCommandLists`, and one `G5_tools` test fails (`hlsl_emit`, `m0` handling). The earlier 6/6 was the original six-gate suite, before the gates added since |
| 2 | `ctest` green on Windows natively, MSVC path compiled | **partial** — compiled *and executed* natively on Windows 11 (RTX 3060), 2026-11-29: `wrapper_selftest` (19 checks, 0 failures), `integration_test`, `present_adapter_selftest`, `game_runtime_selftest` and `xcrdapi_selftest` all PASS, and `scarab_launch` maps the fixture and binds 40/40 imports. **Not** green: `memory_adapter_selftest` crashes with `0xC0000005` right after the physical-page mapping checks, and `console_mount_selftest` fails one check (`a console letter with no mount and no host drive is reported`). Caveat: that run predates the fill test (2026-11-30) and this week's shims, so it does not cover the fence/fill path |
| 3 | export contract byte-exact against the supplied runtime | **met** — G1: 116/116 names + ordinals, 93/93 GUIDs |
| 4 | wrapper vtable layout proven by the compiler, not asserted | **met** — G2 (53 + 76 signatures via `override`) |
| 5 | backend identity correct on both hosts (the Linux path really is the D3D12 → Vulkan bridge) | **partial** — G7's identity checks themselves pass (the bridge resolves `vkd3d-proton / wine builtin`, is not mislabelled as Microsoft's, declares no mismatch, and a real device is handed to the wrapper), but the gate fails as a whole on the same fence as G4 |
| 6 | the repo builds from a fresh clone with only the documented artifact dir | **met** — clean-clone run, 6/6 |
| 7 | no third-party binaries, no game content, no vendor export table committed | **met** — no vendor blob is tracked; the `.def` is generated |

Blocked only by #2, which needs a Windows machine.

## v0.2.0 — A title's device bring-up runs

What it means: the smallest real bring-up path — create device, create queue, create
swapchain, present — works *through our layer*, unmodified caller code, no unimplemented
slot reached.

Exit criteria

1. The minimal bring-up path from the vendor's public sample set runs against our
   `d3d12_xs.dll` and presents ≥ 60 frames.
2. The bridge log shows the full forward path and **zero** `E_NOTIMPL` from a slot the
   path actually calls.
3. Frame-pacing calls the bring-up path makes (`SetFrameIntervalX`, `ScheduleFrameEventX`,
   `WaitFrameEventX`, `PresentX`) are recorded rather than refused, with their real
   arguments visible in the log.
4. G4 extended: the console DMA command list is created *and* used to execute a no-op
   workload.
5. Same run on Linux through Wine/vkd3d-proton, classified correctly by G7.

## v0.3.0 — Extension surface pinned

What it means: the appended console block is no longer a guess.

Exit criteria

1. Appended-method **order** confirmed from a live title's QI audit (`scarab_wrapper_set_qi_audit(1)`),
   not assumed. This is the project's single most dangerous assumption.
2. All recovered methods placed on the right class, with signatures moved from
   *inferred* to *confirmed* against the vendor's own interface headers.
3. QI for every console IID either served from a proven GUID or explicitly refused, with
   the unknown-slot log used to close the remaining gaps.
4. Class-placement table (see `docs/d3d12-xs-wrapper.md`) complete for every method the
   bring-up path calls.

Status (2026-11-30): **partial** — three of the four criteria are met, and the
fourth is narrowed to a named list.

| # | criterion | status |
|---|---|---|
| 1 | Appended-method order confirmed from a live title's QI audit, not assumed | **met, by a stronger instrument.** The order comes from the console header's own function table (`tools/dump_console_interfaces.py` → `docs/*.tsv`), is *generated* into the wrapper tables, and G5's slot-layout test fails if they disagree — cross-checked against a retail title's measured call sites (78-80 on the device, 16/32 on the queue). The QI audit runs by default and is the runtime instrument for unknown IIDs; its measured result so far is that callers barely QI (only `IUnknown`, from the sample — the retail title does not reach D3D12 yet), which is why the header record, not the audit, is the source of the order. |
| 2 | All recovered methods placed on the right class, signatures confirmed against the vendor's headers | **partial** — the device, queue and command-list signatures are the header's declarations, and the compiler checks every forwarded one (`override`). What is left inferred is the methods the header does *not* declare: `FillRawBuffer`, `FillMemoryWithPattern` and the "-" rows of `docs/console-extension-slots.md`, attested only by the UMD's validation strings. They either implement against that inference or refuse by name. |
| 3 | QI for every console IID either served from a proven GUID or explicitly refused, with the unknown-slot log closing the gaps | **met** — the console IIDs in `iid_console.inc` come from the runtime's own exports; a QI that matches one is served, one that does not is refused with `E_NOINTERFACE`, and an IID we have not classified is forwarded to the PC object **and logged loudly** (`QI <who> { … }` in the wrapper log), which is the gap-closing queue. |
| 4 | Class-placement table complete for every method the bring-up path calls | **met for the sample's bring-up path** — the three committed TSVs plus the measured-slots test in G5 cover the device, queue and list positions the path reaches. The retail title has not exercised this layer's objects yet (it fails before device creation), so its own path is untested for placement. |

## v0.4.0 — Shader path end to end

What it means: console shader blobs become something a PC runtime accepts.

Exit criteria

1. The vendor disassembler is callable and used as an **oracle**: its output is ground
   truth for instruction boundaries.
2. Decode sweep over the full supplied corpus: 100% of streams decode with no alignment
   failure. Measured 2026-12-01: boundary-identical to the reference decoder on
   25,321 of 25,321 streams (gate G17); 24,928 of them (98.4%) also walk clean by
   our own rules. The "0 clean / 80 dirty" once here was an obsolete metric
   (`count_match`, retired in `docs/isa/shader-isa-notes.md` §7), not alignment.
3. FSSM → RDNA2 → **DXIL** end to end: a real blob in, a valid `DXBC`/`DXIL` container
   out, verified part-by-part (extend G6 from "emitter works" to "our IR round-trips").
4. `D3D12UploadCustomMicrocodeX` wired to that chain, with the console microcode path
   exercised by a test.

Status (2026-12-01): **partial, 1.5 of 4** — measured, not estimated.

| # | criterion | status |
|---|---|---|
| 1 | Vendor disassembler callable + used as the boundary oracle | **half.** Callable is proven by execution: `tools/xbsc_probe.c` → `xbsc_corpus.sh` disassembles all 25,321 streams with no fault, and its names are what our tables use. But its output **cannot decide boundaries**: the text carries no offsets, and probe 6 shows the result object holds no per-instruction records either (`tools/xbsc_probe_notes.md`). Boundaries are decided by `tools/decode_reference.py` instead — a second implementation for the same silicon — and that *is* gated (G17). The untested route is `XBSC_DisassembleHwPipelineWithCallback`. |
| 2 | 100% of the corpus decodes with no alignment failure | **met for alignment.** G17: boundary-identical to the reference on 25,321 of 25,321. 24,928 (98.4%) also walk clean by our own rules; that residue is an unmapped opcode, not a bad boundary. |
| 3 | FSSM → RDNA2 → DXIL, verified part by part | **half.** The C++ seam recompiles a raw RDNA2 span to SPIR-V (`rdna2_recompile.cpp --spv`, the upstream recompiler) and the DXIL emitter runs against the vendor `dxcompiler.dll` (`G6_dxil_emitter` → `test.dxil`). Missing: a *round trip on a real console blob*, asserted part by part, which is what extends G6. |
| 4 | `D3D12UploadCustomMicrocodeX` wired + tested | **not met.** It is a loud `E_NOTIMPL` (`docs/d3d12-xs-bridge.md`). Its home is `components/shader-bridge/src/shader_bridge.cpp` — the file the parallel agent has in flight, so untouchable from here. |

## v0.5.0 — Presentation and memory

What it means: a title can allocate, present, and schedule frames on PC hardware.

Exit criteria

1. Presentation equivalents (`PresentX` / plane parameters / frame notification)
   implemented against PC swapchain behaviour, with the delta documented.
2. Memory-adapter seam handles the console memory model: swizzle modes, compression
   flags, and virtual-memory configuration either honoured or explicitly refused.
3. A frame-scheduling policy exists (what our layer does with the console's frame model
   when the PC path has none) and is documented as a deliberate decision.
4. HDR/refresh-rate paths: at least one presentation variant other than 60 Hz default.

Status (2026-12-01, re-checked against the code and the bring-up logs, not the
2026-11-24 text this section used to carry):

| # | criterion | status |
|---|---|---|
| 1 | Present equivalents + delta documented | **met in code, unexercised on the PC side.** `PresentX` is real (`components/extension-wrapper/src/wrap.cpp`: plane handling, window lookup, readback + GDI blit, frame dump); `SetFrameIntervalX` / `ScheduleFrameEventX` / `WaitFrameEventX` are implemented. The delta is recorded, not silent: `present_adapter.cpp` grades every call into `divergence`/`loss`, and the wrapper logs "recorded (PC presentation timing is DXGI's)". Open: no real `IDXGISwapChain` has ever been driven (Wine will not hand a vkd3d device one), and the frames produced were clear-colour only. |
| 2 | Memory-adapter seam honoured or refused | **met.** Swizzle policy implemented and oracle-verified against the vendor `xg_xs.dll` (gate G9); compression flags are report-only by design; 17 console entries refuse by name in `xg_xs_shim.cpp`. |
| 3 | Frame-scheduling policy documented as a decision | **met** — written down in `docs/d3d12-xs-wrapper.md` §9, call by call: the interval is recorded and never imposed, `PresentX` is a readback plus a GDI blit, frame events complete immediately, and nothing is dropped silently. The code's own log line is its evidence. |
| 4 | A presentation variant other than 60 Hz | **has evidence; the old text here said it had none.** `d3d12_xs_wrap.wrap.log` from a live sample run shows `SetFrameIntervalX(..., lengthUs=8333, ...)` — 8333 us is 120 Hz — next to a 16667 us (60 Hz) call. Caveat: recorded, not enforced, and unproven visually. |

**All four criteria are met**, so v0.5.0 is eligible for a tag; the ladder releases
v0.1.0 first (its #2 is the Windows re-run), so the tag is withheld.

## v0.5.1 — The texture layout surface is oracle-verified

What it means: every internal shape decision the title makes for textures is
verified against the console library, not just read off the decompiler.

Exit criteria

1. `XGComputeTileShape` ported for the fast paths (linear, 3-D-fast, and the
   refusals) and each decision compared against the vendor in the oracle
   (gate G9).
2. `XGSuggestSwizzleMode` and `XGComputeOptimalSwizzleMode` oracle-verified
   (already done, kept as the regression gate).
3. The table-dependent paths (`param_2 != 0`) documented as explicitly refused,
   not silently passed through.

Status: **met** — `XGComputeTileShape` is ported and oracle-verified against
the vendor (gate G9, all fast paths + the refusal kinds); the descriptor-
dependent path is documented as refused, not passed through.

## v0.6.0 — XGCreateTextureComputer

What it means: the texture factory and its layout object.

Exit criteria

1. The factory skeleton (heap-allocated object, `+0xc` usage marker, `+0x32dc`
   descriptor marker) layouted per the decompiled constructor
   (`FUN_1800080a0`).
2. The full `XG_RESOURCE_LAYOUT` struct (0x1B40) ported and oracle-verified —
   **blocked** on the descriptor/table semantics (see
   `docs/xg_xs-decompiled.md`): the 2D constructor's internal layout math
   depends on tables that cannot be recovered from the artifacts. No part of
   this milestone may be faked.
3. `XGComputeTileShape` table-dependent paths (`param_2 != 0`) ported and
   oracle-verified — **blocked** on the same tables.

Status (2026-12-01): **0.5 of 3** — still blocked on data, but one half of #2 is
now done and checkable:

| # | criterion | status |
|---|---|---|
| 1 | Factory skeleton (`+0xc` usage marker, `+0x32dc` descriptor marker) per `FUN_1800080a0` | **not started, and its provenance is missing from this tree.** The only place those offsets appear is this criterion's own text; `FUN_1800080a0`'s decompilation is not in `docs/`. The next step is Ghidra on the vendor `xg_xs.dll` at `0x1800080a0` (both the DLL and the tooling are here) — not writing a skeleton around a number I cannot cite. |
| 2 | `XG_RESOURCE_LAYOUT` (0x1B40) ported and oracle-verified | **half: ported, and the size is proven by the compiler.** `components/memory-adapter/include/xg_layout.h` ports the struct and its parts from the vendor's own declaration (`xbox/include/gen9/xg_xs.h`), and its `static_assert`s pin `XG_MIPLEVEL_LAYOUT` = 0x70, `XG_PLANE_LAYOUT` = 0x6c8, `XG_RESOURCE_LAYOUT` = 0x1B40, `Plane` at 24 and `Dimension` at 6968 — the declarations add up to exactly the ABI size, so a wrong member or array length breaks the build. The four layout computers now refuse *with the header's declared types* (`xg_xs_shim.cpp`). What is left is what those fields should be filled with, which is #3's blocker. |
| 3 | `XGComputeTileShape` table-dependent paths (`param_2 != 0`) | **blocked** on the same descriptor tables; refused by name, not faked. |

## v0.7.0 — The title's entry point runs through the layer

What it means: the layer owns the title's process from its entry point into its own
System Init, so every remaining blocker is a named missing shim rather than a mystery.

Exit criteria

| # | criterion | status |
|---|---|---|
| 1 | The loader maps the title's own PE (rebased copy, imports zeroed, TLS callbacks cleared) and runs its entry point | **met** — G10: 68 modules, 587 imports, 493 bound, 94 stubbed (named); the CRT init, System Init and graphics DLL loads happen |
| 2 | The title's static TLS and thread creation see its own block | **met** — the loader points TLS index 0 at the title's block in the entry thread and in every thread it starts through `CreateThread` (an EXE loaded as a DLL would otherwise read the launcher's block) |
| 3 | The title's GDK bootstrap runs against our `xgameruntime` shim | **met** — `InitializeApiImplEx2(gdk=633600002712, os=65f400001edd, flags=2)` is called; families the shim does not implement are refused by GUID (XASYNC, XSYSTEM, XUSER, XGAME, XNETWORKING) |
| 4 | A fault is attributable to a named API | **met** — the loader prints a fault report before the host handles it (code, module+RVA, registers, stack scan); the first fatal one is `GameInput.dll` ordinal 1 → before the shim: Wine's stub `GameInputCreate` returned `E_NOTIMPL` and the title `js`ed into an `int3`. After the phantom-pad shim, the title runs past that trap and the next fatal is `XCRDAPI.dll!DStorageGetFactory` (see #6) |
| 5 | Windows-native gate | **partial** — the same 2026-11-29 native run: the launcher works (fixture mapped, 40/40 bound), but the gate is not green (memory-adapter crash, console-mount check) |
| 6 | Known-unimplemented surface enumerated with its failure mode | **partial** — GameInput shipped (one always-connected phantom pad; readings and raw devices refused loudly); `XCRDAPI`'s storage surface and `chad`/`xapu`/`AcpHal` are shipped and answer (2026-11-30), so the next fatal is no longer storage but the content pipeline itself (`gameos.xvd`, the title's own world-object growth); GDK families refused in boot (the title's own runtime layer reports the missing dependencies); `gameos.xvd` still unshipped |

Status: **partial** — Linux-host path evidenced; the Windows-native gate has been
run and is red in two places (above); the GDK surfaces are partly answered now
(587/587 imports bind, the user family and the storage factory respond). No tag is
placed: the ladder's rule is that a tag marks a milestone whose criteria are all
met, and this one is not.

The evidence run: `scarab_launch --deps <memory-adapter> --deps <game-runtime> `
`--deps <audio-shim> --deps <xcrdapi> --deps <game-input> --deps <artifacts> <title>`
-- without the audio shim on the dep path, chad.dll/xapu.dll/AcpHal.dll are not
loadable and their 19 imports become stubs instead of loading and answering for
themselves. `xcrdapi` and `game-input` have to be named for the same reason and one
more: the title imports `XCRDAPI.dll` and `GameInput.dll` with that casing, and the
launcher resolves a module by explicit path, so a lowercase artifact on a
case-sensitive filesystem is invisible to it (error 126) -- and the name then falls
through to Wine's builtin GameInput stub, which answers ordinal 1 with S_OK and a
NULL pointer that the title dereferences. Built as `XCRDAPI.dll` / `GameInput.dll`
(OUTPUT_NAME) and on the dep list, 587 of 587 imports bind.
under Wine, with `T:` mapped to a scratch directory so the title's own `.crash.log`
and minidump are readable. The loader is an honest runner: what it binds, it prints;
what it refuses, it names.

## v1.0.0 — A retail title boots and renders

What it means: the layer's reason to exist, demonstrated.

Exit criteria

1. One retail console title reaches gameplay frames on **Windows** (primary target).
2. The same title reaches the same point on **Linux** via Wine/vkd3d-proton (secondary),
   with the differences documented.
3. Per-title bring-up notes exist for at least one title, enough that a second title is a
   repeatable process rather than a new investigation.
4. Every gate green on both hosts, from a clean clone.
5. Known-unimplemented surface enumerated with its failure mode documented, so nothing
   fails silently.

---

## Tag scheme (applied 2026-11-30)

- **A milestone is a MINOR.** The ladder's numbers are minors: `v0.1.0` … `v0.7.0`,
  `v1.0.0`. A sub-milestone is a patch of the minor it belongs to (`v0.5.1`).
- **Annotated, always**, and the message names the exit criteria it closes.
- **Only a fully met milestone is tagged.** A partial one is not "nearly" tagged:
  the tag is the claim, and there is no claim to make.
- **Pre-ladder history lives under `pre-ladder/`** so it cannot be read as a
  milestone: `pre-ladder/v0.1.0`, `pre-ladder/v0.2.0`, `pre-ladder/v0.3.0` (the
  original 2026-11-21 tags, same commits, re-pointed under the namespace and
  retired from the top level, locally and on the remote).

Tags that exist today: `pre-ladder/*` (history) and **`v0.5.1`** — placed at
`c2508fc`, the commit that ported `XGComputeTileShape` for the fast paths and
compared every decision against the vendor in gate G9, with the table-dependent
paths documented as refused. It is the only milestone in the ladder whose exit
criteria are all met. The next tag is `v0.1.0`, released by a Windows-native `ctest`
run (see below), and after that the ladder proceeds in order.

## Measured status (2026-11-30)

Measured as *criteria counted*, not effort estimated: each exit criterion above is
graded on the doc's own vocabulary — **met** 1, **partial** 0.5, **not met** 0 — from
the evidence named in the row. Where a criterion rests on a gate, the gate is the
one in `ctest`; where it rests on a run, the run is a log in this repository's
bring-up directory, not a recollection.

| milestone | criteria | met | % | what is missing |
|---|---:|---:|---:|---|
| v0.1.0 Structural | 7 | 6.5 | 93% | one criterion: `ctest` green on Windows natively. Linux is 19/19 now; the two Windows reds found on 2026-11-29 are both fixed in the tree (the `SEC_RESERVE` view is committed before the first write; the console-mount gate no longer picks its probe letter with a weaker test than the shim uses) — what is missing is the re-run on that host |
| v0.2.0 A title's bring-up runs | 5 | 5 | 100% | **criteria met, tag withheld**: the ladder releases v0.1.0 first, and its #2 is the Windows re-run |
| v0.3.0 Extension surface pinned | 4 | 3.5 | 88% | #2 is partial: the methods the console header does not declare (`FillRawBuffer`, `FillMemoryWithPattern`, the "-" rows of `docs/console-extension-slots.md`) still carry inferred signatures. #1/#3/#4 are met and gated (order from the header record + measured call sites; IIDs served/refused/logged; the bring-up path covered by the committed TSVs) |
| v0.4.0 Shader path end to end | 4 | 1.5 | 38% | #2 met for alignment (G17: 25,321/25,321 boundary-identical to the reference); #1 and #3 are half — the vendor DLL names instructions but cannot decide boundaries (probe 6), so a second implementation does and *is* gated; the seam and the DXIL emitter both run, the real-blob round trip is not asserted; #4 is a loud `E_NOTIMPL` in the parallel agent's in-flight file |
| v0.5.0 Presentation and memory | 4 | 4 | 100% | **criteria met, tag withheld**: the ladder releases v0.1.0 first, and its #2 is the Windows re-run. PresentX/#3/#4 carry the caveat that no real `IDXGISwapChain` has ever been driven on this host |
| v0.5.1 Texture layout oracle-verified | 3 | 3 | 100% | **met — tagged** |
| v0.6.0 XGCreateTextureComputer | 3 | 0.5 | 17% | #2 half-done: `XG_RESOURCE_LAYOUT` (0x1B40) ported from the vendor header, size pinned by `static_assert`, and the layout computers now refuse with the header's declared types. #1's provenance — the decompiled constructor — is not in the tree, so the next step is Ghidra on `xg_xs.dll@0x1800080a0`, not inventing a skeleton. #3 blocked on the descriptor tables |
| v0.7.0 Entry point runs through the layer | 6 | 5 | 83% | the native gate has been run but is not green (the two reds above); the known-unimplemented surface is enumerated but still changing week to week |
| v1.0.0 A retail title boots and renders | 5 | 1.5 | 30% | no gameplay frames on either host; the title reaches its content pipeline and then a NULL write inside its own world-object growth (see the bring-up notes); gates not green on two hosts |
| **ladder** | **41** | **30.5** | **74%** | measured 2026-12-01 |

What the row counts rest on, in one line each: `ctest --test-dir build` (19 gates,
**19 green** at the time of measurement, 2026-11-30); the bring-up logs (16,379 presents and
**zero** `E_NOTIMPL` on the sample's called path); the title run (587 of 587 imports
bound, RPF contents opened through this layer's DStorage, then the fault);
`tools/notimpl_census.py` (170 refusals, 0 named).

## Where the current tree sits (2026-11-30)

Between `v0.5.1` (tagged) and the rest of the ladder (untagged, partial). Three
things are measured and all three are in the rows above:

- **The Windows native gate has been run** (natively, Windows 11, RTX 3060,
  2026-11-29; the report is kept outside this tree). Five of the eight executables
  pass — `wrapper_selftest` with 19 checks and 0 failures, `integration_test`,
  `present_adapter_selftest`, `game_runtime_selftest`, `xcrdapi_selftest` — and
  `scarab_launch` maps the fixture and binds 40/40 imports. Two are red and are
  real work items: `memory_adapter_selftest` **crashes** with `0xC0000005` right
  after the physical-page mapping checks, and `console_mount_selftest` fails
  `a console letter with no mount and no host drive is reported`. That run predates
  the fill test and this week's shims, so it does not yet cover the fence/fill path.
- **The retail title now binds every import and opens real content** through this
  layer's own DStorage shim (587/587 bound, `appdata0.rpf` and `common.rpf` read as
  real files), and the audio surfaces stopped refusing (`chad`, `xapu`, the APU heap,
  and the `AcpHalCreate` command channel).
- **Two gates are red on Linux** and both belong to the queue/list submission path:
  `G4_integration` and `G7_backend_identity` fail with `the GPU never finished
  (fence)` after `ExecuteCommandLists`, and one `G5_tools` test (`hlsl_emit`) fails
  on `m0` handling. Until those are green the v0.1.0 criterion "`ctest` green on
  Linux" is not met, and no further tag is placed.

