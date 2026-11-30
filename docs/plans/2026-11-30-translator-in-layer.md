# Putting the translator inside the layer — sizing (option A)

Status: **first slice landed** (2026-11-30): the decoder/emitter port and the DXC
call are in the layer, gated, and a boot pass translates 306 of 25,321 programs.
What remains is coverage, not plumbing — see "What landed" at the bottom.
Companion to `docs/shader-warmup.md`, which describes the cache this fills. Written because the cache now exists and can
only ever hold what the C++ seam can produce, and the seam still produces nothing.

## What exists today, and where the boundary is

| stage | where it lives | state |
|---|---|---|
| FSSM → RDNA2 span | `components/shader-bridge/src/shader_bridge.cpp` | done, 25,321/25,321 |
| RDNA2 → IR (decode) | `tools/rdna2_classify.py` + `tools/gfx10_vop3.py` + `components/shader-bridge/gfx10_vop3.py` | **Python only**; the native VOP3 modifier encoding is modelled (docs/isa/vop3-modifiers.md) |
| boundary model | same, gate in `docs/shader-phase1.md` | done |
| IR → HLSL | `tools/hlsl_emit.py` | **Python only**; interface complete, body covers 4 opcode families |
| HLSL → DXIL | `dxcompiler.dll`, driven by `src/dxc_emit_test.cpp` (gate G6) | works, but only from a test binary |
| bindings | `scarab_shader_synthesise_bindings` | refused (docs/shader-abi-notes.md) |

So option A is not "write a recompiler": it is **port four measured Python modules
into the layer and give the layer a compiler**. The measurements those modules
encode (operand field positions, the modifier policy, the constant table) are the
expensive part and they are already made.

## The four pieces, sized from the code that exists

1. **IR + decoder** (`rdna2_classify.py` 308 lines, `gfx10_vop3.py` 235 lines).
   Decode each word to a typed instruction: family, opcode, dst/src operands, and
   the native modifier fields that gfx10.3 sets. Port of two files that are
   already gated against the whole corpus, so the C++ version gets a 25,321-stream
   parity test for free. **Est: 1.5–2 weeks.**
2. **HLSL emitter** (`hlsl_emit.py` 326 lines). Interface declarations plus the
   body. The cheapest possible gate: compile the C++ emitter and the Python one
   for the same container and require identical text for the subset that emits —
   no GPU, no oracle needed. **Est: 1–2 weeks**, and the coverage treadmill is
   open-ended: today four opcode families emit, everything else refuses by name.
3. **DXC in-process.** Delay-load `dxcompiler.dll`, `DxcCreateInstance`, compile
   the emitted HLSL to a DXIL container, hand the blob to the cache. The interface
   is already exercised by G6; the only new part is loading it from the layer.
   **Est: 3–5 days**, *plus a decision* (below).
4. **Wire and write through**: the seam calls 1–3, stores successes in the cache so
   the second boot skips them. **Est: 3 days.**

Total: **4–6 weeks** at the depth the rest of this tree is built to, and the
coverage number moves continuously rather than at the end.

## The decision A cannot avoid: who ships a shader compiler

A needs a DXIL compiler *inside the process on the player's machine*.

- **Ship `dxcompiler.dll` + `dxil.dll` with the layer.** The DirectXShaderCompiler
  NuGet package (`Microsoft.D3D12.DXC`) exists for redistribution; the licence must
  be read, not assumed, and the build would need to fetch a pinned version.
- **Use the title's own copy if present.** Some GDK titles ship `dxcompiler.dll`
  beside the exe; the launcher already searches the title's directory for imports.
  Free when it is there, absent otherwise.
- **Never compile at runtime** — then the cache must be built offline (option B),
  which is what is being done now, and A's pieces 1–3 are only needed if shipped
  caches must be extended on a machine we do not control.

That last line is the real argument for sequencing: B produces a shipped cache
today; A is what lets a *new* title, or a new shader, be translated on the user's
box. A is also a hard prerequisite for the milestone's wording —
`D3D12UploadCustomMicrocodeX` "wired to that chain" (docs/MILESTONES.md v0.4.0
criterion 4) means a runtime translator exists.

## Order, if it starts

1. IR + decoder port, gated by parity with `tools/decoder_baseline.py` over the
   corpus (expect 25,321/25,321 or the port is wrong).
2. HLSL emitter port, gated by text parity with `tools/hlsl_emit.py`.
3. DXC loading, gated by G6 extended to the layer's own call path.
4. Cache write-through + the warm-up pass reporting real translations.
5. Bindings (`scarab_shader_synthesise_bindings`) — separate, unchanged, still the
   biggest single unknown on the shader path.

## Risks

- **Coverage, not correctness, is the long pole.** Four opcode families emit today;
  each unmodelled instruction is a named refusal and a work item. The gate structure
  makes that honest but does not make it fast.
- **Mesh/amplification (8,894 shaders)** may need forms the PC emitter has never
  produced; that is a class-by-class climb after the base works.
- **Ray tracing (1,017 payloads)** is unresolved at the ISA level (ROADMAP §3, high
  severity) and is not in A's first cut.
- Porting measured code has one classic failure: the port "improves" a field offset.
  The parity gates in 1 and 2 are what stop it.

## What landed (2026-11-30)

| piece | where | gate |
|---|---|---|
| IR + decode + HLSL emit | `components/shader-bridge/src/shader_emit.cpp` | G16: byte-identical to `tools/hlsl_emit.py` over 25,889 containers, 0 mismatches |
| ISA name tables | `components/shader-bridge/generated/isa_names.inc`, from `tools/gen_isa_names.py` | generated, `--check` in G16 |
| HLSL -> DXIL in-process | `components/shader-bridge/src/shader_dxc.cpp` | G6 drives the same call the layer uses |
| seam | `scarab_shader_translate`: container in, DXIL container out | G15 (cache), G6 (contract) |
| boot pass fills it | launcher: 306 translated, 25,015 refused (named), 7.1 s | measured on the real archive |

The port matched the Python on the first parity run, which is the point of porting
measured code under a byte-equality gate rather than rewriting it.

**Still open:** body coverage (four opcode families today; every refusal names the
next instruction to implement), bindings synthesis, and the licence question for
shipping `dxcompiler.dll` to a player's machine. `-Vd` is passed, so containers
are unsigned — fine for vkd3d-proton and for Microsoft's runtime with validation
relaxed, not fine if signed DXIL is ever required.
