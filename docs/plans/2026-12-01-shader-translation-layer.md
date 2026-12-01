# SCARAB shader translation layer — investigation and plan

> **Supersedes** `2026-11-30-translator-in-layer.md` (deleted 2026-12-01; its
> "what landed" table is folded into §1 and §2 below). Companion to
> `2026-11-30-path-to-a-frame.md`, which orders *frames*, not the shader layer.

> **For Hermes:** this is a PLAN with one phase already landed (§2). Nothing else
> here has been implemented. Use subagent-driven-development only after the
> decision points in §6 are answered.

**Goal:** decide what SCARAB's shader translation layer is, and lay out the work
that gets a console RDNA2 program translated to a PC shader the host D3D12
runtime accepts — in the C++ layer, not in Python tooling — with the output
choice (HLSL→DXC vs hand-written DXIL bitcode) justified rather than inherited.

**Architecture today:** FSSM → RDNA2 stream → IR → **HLSL** → DXC → DXIL.
**Architecture in the leading layer (VIctory):** FSSM → RDNA2 → SSA IR →
EXEC structurisation → resource tracing → **hand-written DXIL bitcode** (no DXC
at runtime; DXC only as a test-time validator).

**Tech stack:** C++17 (LLVM-mingw cross-build), Python 3 tooling, CMake/CTest,
Wine for the Windows gates.

**Method:** read-only inspection of this tree at commit `26e48a4` and of
`~/Documents/gta6/VIctory` (GPL-3.0) at its `main`. Every number below is
measured from a named file or a run, not recalled.

---

## 1. Where SCARAB is today (measured)

| stage | where | state |
|---|---|---|
| FSSM → RDNA2 span | `components/shader-bridge/src/shader_bridge.cpp`, `fssm_to_rdna2.py` | done, 25,321/25,321 |
| RDNA2 → IR (decode) | Python `rdna2_classify.py` (580 L) + `gfx10_vop3.py` (235 L); C++ port in `src/shader_emit.cpp` (897 L) | done; 100% corpus decode (`docs/isa/decoder-gap.md`) |
| IR → HLSL | `tools/hlsl_emit.py` (645 L), `emit_ops.py` (185 L), `generated/isa_names.inc` | **4 opcode families**; everything else refuses by name |
| HLSL → DXIL | `src/shader_dxc.cpp` (225 L) via `dxcompiler.dll` in-process | works; gate G6 |
| bindings | `scarab_shader_synthesise_bindings` (`include/shader_bridge.h:79`) | **refused** — "the biggest single unknown" |
| interface oracle | ISG1/OSG1/PSV0/SFI0 parse (25,889 rows, 0 failures) | done, GPU-free |
| boot pass + cache | `src/shader_warmup.cpp`, `src/shader_cache.cpp`; `docs/shader-warmup.md` | works; caches 25,321 entries |
| seam | `scarab_shader_translate` (`shader_bridge.h:72`) | container in, DXIL out; returns refusal for all but 306 |

**Coverage today: 306 of 25,321 programs translate.** The warm-up's class split
is `vs 1652 / ps 10619 / gs 195 / cs 2541 / ms 8244` — so the dominant class is
**mesh**, and the emitter currently covers none of it.

**What the refusals say** (from a real title run, build `e39d35b`):
`code 12 ×25,311` — "the IR → HLSL emitter does not model an instruction in this
shader yet"; `code 13 ×10` — "the compiler produced no container from the emitted
HLSL". So the layer currently dies at the emitter, not at DXC.

**The pipeline is missing a middle, not a back end.** The decode produces
per-instruction records; there is no SSA IR, no CFG structurisation, no EXEC
handling, and no resource/descriptor tracing. That is why the emitter refuses:
it is being asked to translate masked, control-flow-bearing, descriptor-reading
machine code straight to HLSL text.

## 2. Landed (2026-12-01) — Phase A1, A2, B1, B2

- `tools/fssm_record.py` — the FSSM per-stage record decoder, the reference.
  Corpus: **25,889 payloads, 0 failures**; stage split
  `cs 2682 / es 195 / gs 195 / ms 8765 / ps 12056 / vs 1996`.
- The record layout is now **measured, not inferred**. The root-layout table holds
  one entry per *immediate sampler* as well as one per root parameter, so counts
  run into the hundreds (corpus maxima: **310 root entries, 109 used**). A fixed
  in-record array truncated them — it did, at 64, for 22,055 records — and the
  parity gate caught it on its first run.
- `components/shader-bridge/include/shader_record.h` +
  `src/shader_record.cpp` — the C++ decoder in the layer: `scarab_shader_records`
  (metadata and counts) plus `scarab_shader_root_params` /
  `scarab_shader_used_resources` accessors. No fixed arrays, nothing on the
  caller's stack, a count past the caller's buffer refused by name.
- `tests/shader_record_test.cpp` — **gate G21**: builds its own payloads, asserts
  every field, a 300-entry table (the case that would have caught the truncation),
  and nine malformed payloads, each refused by name.
- `tests/fssm_record_parity.py` — **gate G22**: diffs the C++ decoder against the
  Python reference over a 64-payload corpus sample, in the same bytes. Verified to
  fail on a one-field offset drift before being trusted.
- `scarab_shader_binding_manifest` reports the decoded record counts now (appended;
  the tail boundaries it already reported are unchanged).

Still open in Phase B: turning that data into a host contract
(`scarab_shader_synthesise_bindings`), which is Phase B3 below.

### Phase C, step 1 — the IR and its CFG (landed 2026-12-01)

- `components/shader-bridge/{include/shader_ir.h,src/shader_ir.cpp}` — the
  instruction stream as an IR: one instruction per machine instruction, operands
  decoded for the families whose fields are measured, implicit **EXEC read / EXEC
  write / SCC write** made explicit, and the branches as basic blocks with
  successors.
- **The boundary model is shared, not re-derived**: `shader_isa.{h,cpp}` was split
  out of the emitter (`src/shader_emit.cpp` lost 218 lines) so the IR and the
  emitter use one `instr_length`. Two length models over one byte stream was the
  failure this step existed to prevent. G16/G15/G6/G17 prove the move changed
  nothing.
- `tests/shader_ir_test.cpp` — **gate G23**: builds its own streams from real gfx10
  encodings and asserts operands, implicit registers, the CFG (a conditional
  branch, a backward branch that self-loops, an indirect jump), padding, and nine
  malformed streams each refused by name.
- `tests/shader_ir_check.py` — **gate G24**: 212 corpus streams agree with the
  independent Python boundary model instruction for instruction (offset, length,
  family and opcode), with the coverage and CFG invariants checked on the way.
- Two measured facts the corpus forced, both of which changed the design:
  * a span's code region holds **more than the entry program** — after its
    terminator come constant tables and sometimes a further program (16 of 60
    sampled). The IR decodes the entry program (dword 0 → first terminator) and
    **reports** the tail (`trailing_pad`, `words_after_program`) instead of
    walking into it;
  * walking it linearly is therefore **not exactly right**: two of 212 streams show
    a sweep walking off the end of the program into a constant table and decoding
    floats as instructions. VIctory follows control flow from offset 0 for exactly
    this reason (`gfx10/mod.rs`). That is Phase C's next step, and it comes before
    structurisation.

## 3. What VIctory does (the leading layer), measured

VIctory runs this same title (GTA VI, Xbox Series X|S) natively on Windows today.
Its shader crate is `~/Documents/gta6/VIctory/crates/victory-shader` — ~48,000
lines of Rust:

| file | lines | role |
|---|---|---|
| `src/gfx10/{mod,fields,opcodes,sp3}.rs` | 3,616 | GFX10 decode: instructions found by **following control flow from offset 0**, not a linear sweep (compilers put constant tables in the code region) |
| `src/ir.rs` | 1,481 | one-to-one **SSA** IR: every machine instruction is one `Inst`; SCC/M0/**EXEC** made explicit implicit operands; a VGPR write also reads its old value (lanes masked off keep it) |
| `src/structure.rs` | 1,941 | **removes EXEC**: lane masks → per-lane booleans, wave-wide mask tests → per-lane branches; a path-sensitive pass proves where EXEC holds, what it cannot prove stays as a per-lane guard |
| `src/range.rs` | 475 | bounds `v_movrel*` register-relative moves on the per-lane form |
| `src/resource.rs` | 3,899 | traces **every descriptor and scalar memory address back to the root parameter** it comes from (table, heap, root descriptor, constant) |
| `src/native.rs` | 1,321 | the **FSSM record layout**, including the root-layout and used-resource tables that give `resource.rs` its input |
| `src/emit/lower.rs` | 12,211 | IR → DXIL lowering (the bulk) |
| `src/emit/bitcode.rs` | 1,667 | **writes LLVM bitcode by hand** |
| `src/emit/container.rs` | 443 | assembles the PC container (SFI0/ISG1/OSG1/PSV0/DXIL + container hash), "as validator version 1.6 lays them out" |
| `src/emit/validator.rs` | — | `IDxcValidator` from `dxil.dll`, **tests only**, skipped when absent |
| `src/emit/{wave,sampler,rect,bvh,host,shader}.rs` | — | wave intrinsics, samplers, rectangle-GS, RT/BVH, and the host binding contract |

Key measured facts:

- **No HLSL, no DXC at runtime.** The emitter writes bitcode itself;
  `dxil.dll` is loaded only by tests to validate (`src/emit/validator.rs:1-6`).
- **Bindings are recovered from the FSSM record, not the PSO.** `native.rs` gives
  the record header (`RECORD_LAYOUT = 0x28`, `RECORD_USED = 0x30`, counts at
  `0x38`, 20-byte entries) — root type, table offset, user SGPRs, base register,
  first user-data dword, root slot; used-resource entries add resource type,
  lower bound, stride, descriptor dwords. The host contract (`emit/mod.rs:7-121`)
  is: user data at `b0 space 0`, descriptors through **SM 6.6
  `ResourceDescriptorHeap[]`/`SamplerDescriptorHeap[]` at the console's own
  descriptor index**, root CBVs/SRVs/UAVs as root descriptors, and title memory
  through a page table.
- **Cache identity is a source hash.** `build.rs` hashes the translator's
  sources + manifest + `Cargo.lock` + the compiler version into
  `VICTORY_SHADER_SOURCE_HASH`; translations key on it, so a changed translator
  never serves an old translation.
- **Coverage: all menus; the world is "all but under 300 of 24,387 programs".**
  Named remaining gaps: merged geometry stages (195), some 64-lane-wave compute.
  Ray-traced shadows/indirect light are *not built* (structures never built), so
  the RT class is unproven there too.

## 4. The comparison

| axis | SCARAB | VIctory | matters because |
|---|---|---|---|
| output | HLSL → DXC → DXIL | hand-written DXIL bitcode | runtime dependency + packaging/licence vs ~1.7k lines of bitcode writer |
| runtime compiler | `dxcompiler.dll` **in-process** | none | VIctory ships no compiler |
| decode | linear walk from span start; 100% corpus | control-flow walk from offset 0 | compilers put data in the code region — SCARAB's walk is fitted, not exact |
| IR | none (per-instruction records → HLSL) | SSA, one inst per machine inst | every later stage needs it |
| EXEC / lane masks | **not modelled** | `structure.rs`: masks → per-lane bools | without it, any masked/control-flow shader cannot translate |
| bindings | **refused** | traced from the FSSM root-layout/used-resource tables | the stated biggest unknown is already solved next door, on the same format |
| interface oracle | ISG1/OSG1 comparison vs DXC (**free, GPU-less**) | container written to validator-1.6 layout + `IDxcValidator` at test time | SCARAB's oracle is why HLSL was chosen; VIctory's is a test-time validator |
| validation | "no validation layer on this host" | `dxil.dll` + execute on GPU/WARP | a real gate beats a refusal |
| cache key | payload hash + integer version | payload hash + translator **source hash** | a translator change must not serve stale output |
| coverage (this title) | 306 / 25,321 | ~24,100 / 24,387 | the whole point |
| language/size | C++17, ~5.5k lines in shader-bridge | Rust, ~48k lines in the shader crate | porting cost is real; the *shape* is still portable |

### The three divergences that actually matter

1. **The middle of the pipeline, not the back end.** ~90% of VIctory's shader
   lines are IR + structure + range + resource + lower — output-agnostic stages
   SCARAB does not have. The HLSL-vs-bitcode question is real but it is *not*
   the long pole; adding the middle is.
2. **Bindings are a solved, portable problem.** SCARAB calls
   `scarab_shader_synthesise_bindings` "the biggest single unknown"; `native.rs`
   documents the exact FSSM tables that answer it, and `resource.rs` shows the
   tracing. Both repos are GPL-3.0, so this is a port with attribution, not a
   reverse-engineering project.
3. **SCARAB's HLSL rationale is still true, and narrower than it looks.** The
   free GPU-less interface oracle (ROADMAP §0) is a genuine advantage HLSL buys.
   But it validates the *signature*, not the body — and the body is where the
   306/25,321 lives. So the rationale justifies HLSL as the *near-term* emitter;
   it does not by itself justify HLSL as the *final* backend.

## 5. What this changes

- Stop treating bindings as an open research question; it is a bounded port of a
  documented layout (§7 Phase B).
- Add the missing IR/structure stages **before** growing the HLSL emitter. The
  emitter's coverage treadmill is a symptom of translating the wrong
  representation.
- Keep HLSL+DXC as the emitter for the near term (it preserves the interface
  oracle, G6 and G16), and make the *backend* an explicit decision gated on a
  measurement, not on taste (§5).
- Adopt a translator source hash for the cache, mirroring `build.rs`.
- Adopt a test-time DXIL validator (`dxil.dll`) so emitted output is checked, not
  assumed.

## 6. Decision points (answer these first)

**D1 — backend.** HLSL+DXC vs hand-written bitcode vs keep both.
*Recommendation:* keep HLSL+DXC through the milestones that need *a* frame
(docs/plans/2026-11-30-path-to-a-frame.md F3b), and **defer** the bitcode
decision until the middle stages exist, because the middle is backend-agnostic.
Decide with a measurement: translate the same N programs both ways and compare
host acceptance + ISG1/OSG1 agreement + bytes. The one thing that would force the
decision *early* is the licence/packaging of shipping `dxcompiler.dll`, which is
already flagged in decision D1 below.

**D2 — bindings model.** Adopt VIctory's: user data at `b0 space 0`, descriptors
via SM 6.6 `ResourceDescriptorHeap[]`/`SamplerDescriptorHeap[]` at the console's
descriptor index.
*Recommendation:* yes. It keeps the console's descriptor order, needs no per-draw
copy, and is already proven on this title.

**D3 — port vs clean-room.** Both repos are GPL-3.0(-only); VIctory is already
cited as a sibling for recovered ABI (`docs/plans/2026-11-21-...md` §3, AGENTS §3).
*Recommendation:* port the *layouts and algorithms* (native record, resource
tracing, EXEC structurisation) with explicit attribution, and keep SCARAB's own
gate discipline (byte-parity to Python where a reference exists; construct-level
tests where it does not). Do **not** adopt VIctory's Rust tree wholesale.

**D4 — IR shape.** Adopt the SSA IR with explicit EXEC/M0/SCC and a
structurisation pass, rather than emitting HLSL from raw decode.
*Recommendation:* yes — this is the load-bearing change.

## 7. Plan (ordered; each phase ends in a gate and a commit)

Estimates assume one implementer at the depth the rest of this tree is built to.

### Phase A — pin the target model (days)

**Task A1: write `docs/shader-translation-layer.md` recording §4–§6's decisions.**
- Files: create `scarab/docs/shader-translation-layer.md`; link it from
  `docs/ROADMAP.md` §0 and `components/shader-bridge/README.md`.
- Gate: none (doc); verify links resolve.

**Task A2: make the refusal distribution a first-class, queryable artefact.**
- Files: `tools/emit_depth.py` (exists) — extend to emit a per-opcode histogram of
  the *first* refusal, so "what to implement next" is a number, not a guess.
- Gate: a command that prints the top-20 blocking opcodes over the corpus.
- Verify: `python3 tools/emit_depth.py --corpus $SCARAB_ARTIFACTS/shaders --top 20`.

### Phase B — bindings (`scarab_shader_synthesise_bindings`) (1–2 weeks)

**Task B1: port the FSSM record header** (`native.rs:74-136`, `:163-195`) to C++.
- Files: new `components/shader-bridge/src/shader_record.cpp` +
  `include/shader_record.h`; test `tests/shader_record_test.cpp`.
- Gate (new, G21): parse the record header for all 25,321 payloads; assert the
  root-layout and used-resource counts are consistent with the record size, and
  that stages/`wave64`/`vgprs` are recovered for every payload.
- Verify: `ctest --test-dir build -R G21 --output-on-failure`.

**Task B2: emit the binding manifest** from the root-layout + used-resource tables.
- Files: extend `SrtManifest` in `include/shader_bridge.h`;
  `scarab_shader_binding_manifest` returns the decoded entries, not just lengths.
- Gate: extend G21 to assert a sampled program's root parameters match the
  console's `ISG1`/`OSG1` cross-check where both describe the same resource.

**B3 (landed 2026-12-01): the host contract, and where it has to be decided.**
`scarab_shader_synthesise_bindings` attaches a host root signature to the emitted
container as its 'RTS0' part: it rebuilds the part table, carries every existing
part across untouched, and refuses by name when there is no signature (11), the
payload is not a container (15), one is already present (16), the container is
signed (17), or there is no memory (18).
- **Measured, and it changes the design.** A root signature attached *after*
  compilation is rejected by `dxil.dll` — "Root Signature in DXIL container is not
  compatible with shader" — because validation compares the container's signature
  against the one the shader was *compiled* for. A real serialized signature from
  the platform's own `D3D12SerializeRootSignature` is rejected the same way, so
  this is not an artefact of a stand-in. The binding that binds is the compile-time
  one: a shader that declares `[RootSignature(...)]` comes out of DXC already
  carrying a matching 'RTS0' and validates.
- The reference blob this task was blocked on is therefore in hand: `d3d12.dll`
  exports the serialiser, so serialising a root signature from the FSSM record can
  be measured against the platform's own output rather than inferred.
- Gate: **G6**, both directions. Green (2026-12-01): the attach is structurally
  exact (part count, signature bytes, bitcode intact); a post-hoc signature is
  rejected *by name*; a declared one validates; a second one is refused rather than
  stacked. The plan first asked for "the host device creates its pipeline" — that
  needs a D3D12 device and is **not** claimed here; the validator checks the same
  property (a signature the runtime will accept) without one.

### Phase C — the middle: IR, structurisation, resources

**C1 (landed 2026-12-01):** the IR + CFG, gates G23/G24, and the shared
`shader_isa` boundary model. See the landed section above.

**C1b (landed 2026-12-01): the walk is control-flow-driven.** `shader_ir.cpp`
decodes the entry program with a worklist seeded at dword 0: NEXT and a
conditional branch push the fall-through, BRANCH and a conditional branch push
the target, a terminator ends its path, and an unresolved indirect jump keeps the
fall-through so the program's extent survives. Words the entry never reaches are
never decoded. This exposed a latent bug the linear form hid: branch targets are
dword offsets, and the CFG indexed blocks by instruction, so the two only
coincided while every test instruction was one dword wide — now mapped explicitly.
Reference: `VIctory/gfx10/mod.rs::decode`.
- Gate: `rdna2_classify.reach()` is the control-flow twin of `walk()`, and G24
  compares against it. Its contiguity assertion became a non-overlap one (gaps are
  the point), the terminator assertion became "some reached path reaches an
  s_endpgm", and the gate now *refuses to pass* unless the sample contains streams
  with an unreached hole -- otherwise a linear sweep would satisfy it too. Green
  (2026-12-01): 224 streams agree, 12 with branches, 94 with unreached holes
  (dead code after an unconditional branch — measured, not assumed).

**C2: structurisation (remove EXEC).** Masks → per-lane booleans; wave-wide
mask tests → per-lane branches; keep a guard where EXEC cannot be proven.
- Files: new `components/shader-bridge/src/shader_structure.cpp`.
- Reference: `VIctory/.../structure.rs`.
- Consumes `reads_exec` / `writes_exec` / `writes_scc`, which the IR now records.
- Gate (G25): each structured program is reducible and every vector instruction's
  guard is either proven-true or an explicit per-lane `if`.
- **This is the gate that unlocks the majority of the refusals.**

**C2a (landed 2026-12-01): the guard analysis.** `shader_structure.{h,cpp}`
classifies every instruction FULL / MASKED / UNKNOWN by a forward fixpoint over
the IR's CFG. The rule is deliberately conservative: an EXEC write puts the rest of
its block into MASKED — except a *move* of the all-ones constant into EXEC, which
puts every lane back on — and a block two paths reach where they disagree is
UNKNOWN. So it can never call an instruction unmasked that the console masks.
Nothing consumes it yet, so it cannot change what the pipeline emits today.
- Gate: **G25** in two halves. `shader_structure_test.cpp` builds real gfx10
  streams (including a merge where one path masks and the other does not) and
  checks the classification, the block attribution, and the strict-mode refusal,
  which names the instruction and the dword. `guard_analysis_check.py` runs the
  same analysis over a spread corpus sample and fails if any program is refused or
  left unclassified, or if the sample never exercises both FULL and MASKED.
- **The measurement, and it is the size of this phase.** Over a 200-stream sample
  spread across the corpus: 343,539 instructions classified FULL 17,261 (5.0%),
  MASKED 279,840 (81.5%), **UNKNOWN 46,438 (13.5%)**; of 240,225 lane-masked
  instructions, 232,083 (96.6%) are not proven unmasked and so need a per-lane
  guard.
- **The EXEC-restore refinement is in, and its effect is worth reading.** Only a
  *move* of the all-ones constant into EXEC -- `s_mov_b64 exec, -1` -- puts every
  lane back on; `s_not_b64 exec, -1` carries the same operand and clears every
  lane, so it stays MASKED, and G25 pins both. On the sample it moved FULL from
  3,557 to 17,261 and the guard count from 238,521 to 232,083. UNKNOWN went **up**
  slightly (45,919 → 46,438), and that is the refinement being honest rather than
  the change being wrong: a path that restores all lanes no longer agrees with a
  path that masks, so more merges genuinely disagree. The blunter rule had been
  hiding those by calling both MASKED.
- **And one caveat that matters more than the digits.** A first, clumped sample —
  the first 60 files alphabetically — gave UNKNOWN 0.26%. That number was *wrong
  for the corpus*: control-flow complexity tracks the shader class, and the clump
  held none of the mesh/amplification programs. **UNKNOWN at ~13.5% is the real
  difficulty of C2** — one instruction in seven is not decided by a rule that only
  tracks "has EXEC been written", and settling those needs the dataflow (was the
  register a saveexec saved all-ones?) that "restore" only approximates today.
- Reproduce: `guard_analysis_check.py <launcher> shader_structure_test.exe
  ${SCARAB_ARTIFACTS}/rdna2/rdna2` (or `shader_structure_test.exe --scan <files>`).

**C2b (the emission half) — DESIGNED 2026-12-01, not yet landed.** Two findings
this phase has to be built on, both measured rather than assumed.
- *A per-lane guard is expressible.* The emitted HLSL can test the carried mask
  against the hardware lane: `WaveGetLaneIndex()` / `WaveGetLaneCount()` are
  available to the compiler SCARAB already drives, and a probe source using them
  with a data-dependent branch compiled to a **3,496-byte DXIL blob that
  `dxil.dll` accepted** (via `dxc_emit_test --src`, the same path G6 uses). So the
  guard has a target form: `if (((exec_lo >> lane) & 1u) != 0u) { ... }`, or the
  hi half above lane 31.
- *But the emitter cannot express one yet, and this is the real work.* The emitter
  emits each instruction as a fresh temporary -- `uint v3 = expr;` -- and a guarded
  write cannot be a fresh temporary: on lanes the mask clears, the register must
  keep the value it had, and every later read must see the merged result. So C2b
  opens with an SSA-to-mutable-register change (declare the register once, assign
  under the guard), not with an `if` wrapper. The next measurement is how many of
  the 232,083 guard-needing instructions write a register that is read later --
  that is the number of registers that have to become mutable and merged.
- *It is therefore a paired change, like C4 step 1.* The emitted text changes for
  every masked instruction, so it cannot land in C++ alone while G16 demands
  byte-parity with `tools/hlsl_emit.py`. Either both emitters move in one commit,
  or G16 narrows to the construct subset Python covers and new construct-level
  gates (compiled and validated by `dxil.dll`, as G6 does) cover what is past it --
  which §7's C2 already anticipates.

**C3 (landed 2026-12-01): resource tracing.** `shader_resource.{h,cpp}` joins the
record's used-resource table to its root-layout table, so each descriptor a shader
reads becomes a binding that carries both sides: the root parameter's shader
register and the resource's lower bound / stride.
- The join key is **measured, not ported**: a used resource resolves to the root
  parameters whose `root_slot` equals its own *where one of them agrees on
  `root_type`* — several layout entries share a slot by design (a descriptor table
  plus its immediate samplers), so the rule is "some entry at that slot carries
  this type", never "the entry at that index". Measured over 3,000 payloads:
  106,328 of 106,328 used resources resolve this way. VIctory's `resource.rs` was
  **not** consulted for this — the corpus decided it.
- Gate: **G26** in two halves. `shader_resource_test.cpp` builds its own payloads
  and pins the rule (including the shared-slot case and the unmatched-descriptor
  refusal, which names the slot); `shader_resource_check.py` asserts over a corpus
  sample that every used resource resolves and refuses to pass if the sample read
  no descriptors at all. Green (2026-12-01): 300 payloads, all 4,846 used
  resources resolved.

**C4: re-point the HLSL emitter at the IR**, not the raw decode.
- Files: `src/shader_emit.cpp`; the emitter's own operand decoding and its
  `strip_record` go, since the IR owns both now.
- Keep G16 (byte-parity to `tools/hlsl_emit.py`) **only for the construct subset
  the Python covers**; add construct-level tests for everything past it.
- Report the new coverage number in `docs/shader-warmup.md`.

**C4, step 1 (the split) — LANDED 2026-12-01.** Both emitters now iterate the
*control flow* reached from dword 0: `tools/hlsl_emit.py` on
`rdna2_classify.reach()`, `shader_emit.cpp` on `scarab_shader_ir_build` (via a
`Step` list so the loop body is untouched), in one commit, with G16 as the
tripwire. Dead code after an unconditional branch is no longer emitted from.
- The measurement that sized it, kept because it is the reason this could not be
  done in two independent commits: the linear walk and the reached set agree on
  **15,138 of 25,321 streams** and differ on **10,183 (40%)**, and every difference
  is one-directional (linear carries instructions the entry never reaches, never
  the reverse).
- Both sides also gained the same "the walk never reached s_endpgm" refusal, on the
  same condition, so the wording stays identical — that is what G16 compares.
- **Green**, with an honest limit: G16 compares 250 corpus containers and reports
  0 mismatches, but all 250 are refusals, so this proves the two moved together on
  the *refusal* path. The emission path needs a sample that actually emits; until
  then the walk change is unproven there.
- Named fallback, and the rest of step 1: when the IR refuses to build, the C++
  emitter keeps its old linear walk so the refusal wording is unchanged. That
  fallback is the thing to delete when those refusals are re-sourced from the IR —
  and it is the one place where the two sides can still disagree, since Python has
  no IR to refuse with. Step 2 (deleting the emitter's operand decode) comes after
  that.

**C4, step 1b (the fallback goes) — LANDED 2026-12-01.** `shader_emit.cpp` no
longer keeps a linear walk behind the IR: when `scarab_shader_ir_build` refuses,
the emitter refuses with the IR's own reason (`ir_why`), and the linear-walk
iteration is deleted. The measurement that made this safe: over the whole corpus
the IR builds on **25,321 of 25,321** streams (0 refusals, `shader_ir_test --ir`
over `artifacts/rdna2`), so the fallback was never taken and its removal is
behaviour-neutral on every stream the title ships. G16 confirms it: 1,000 corpus
containers still compare byte-identical to `tools/hlsl_emit.py`.
- The one thing this changes is the divergence the fallback *caused*. On a span
  the IR refuses, the old C++ walked linearly and refused with the *emitter's*
  wording and a different instruction total — `6/178` against Python's `6/147` on
  the gate's fixture — which is a G16 mismatch waiting for a stream that reached
  it. That path is gone.
- Gate **G27_emit_ir_refusal** (`tests/emit_ir_refusal_check.py`): the corpus
  cannot reach this path, so it is probed with hostile input — a real container
  whose entry program's terminator is replaced, leaving the walk with no end. It
  requires the C++ to *withhold* (no body emitted from a span it cannot build) and
  the reason to be the IR's (`the program reaches padding at dword N without
  s_endpgm`), not the emitter's. Verified non-vacuous: with the fallback restored
  the gate fails (the C++ emits the emitter's own refusal instead).
- Honest limit, kept: the two emitters do not word this identically and cannot —
  the C++ consults the IR and names the structural cause, Python has no IR and
  reports whatever its linear pass hits first. G16's byte-parity contract holds on
  the corpus, where the IR builds; it is not claimed for spans the IR refuses.

**C4, step 2 (delete the emitter's operand decode) — SIZED 2026-12-01.** Step 2
cannot be the same kind of deletion as step 1b, because the IR does not yet decode
the operands the emitter needs. Over the corpus the IR decodes operands for
**33,669,108 of 43,504,712 reached instructions (77.4%)**; the remaining **22.6%**
are the families it does not decode: SOPP 4,474,456 (control — needs no operands),
**SMEM 2,620,398**, VOPC 1,103,027, **MUBUF 645,283**, **MIMG 436,211**,
VINTRP 243,087, DS 127,563, EXP 126,538, MTBUF 48,549, FLAT 10,492. The gap is
concentrated in the resource families (SMEM/MUBUF/MIMG/MTBUF — 3.75M), which is
the same descriptor model C3 traces. So step 2 is coupled to C3, and is a
*completion* of the IR's operand decode before it is a deletion from the emitter —
in the opposite order from step 1.

### Phase D — validation (parallel, days) — LANDED 2026-12-01

**Task D1: validate emitted DXIL at test time with `dxil.dll`** (done). The
compiler runs with `-Vd` so that producing output does not require `dxil.dll`
beside it — which left "a container appeared" standing in for "DXIL the runtime
will accept appeared". `src/dxc_emit_test.cpp` now loads `dxil.dll` (beside the
compiler by default, `SCARAB_DXIL_VALIDATOR` to nominate one), wraps the blob in
a local `IDxcBlob`, and runs `IDxcValidator::Validate`.
- Gate: G6 fails when the validator rejects the blob; **SKIPs (77)** when no
  validator is reachable, never a pass the check did not earn. It also validates a
  deliberately corrupted copy and requires rejection, so a validator that always
  said yes could not carry the gate. Green (2026-12-01): `dxil.dll` accepted the
  emitted blob and rejected the corrupted one.

### Phase E — cache identity (days) — LANDED 2026-12-01

**Task E1: hash the translator sources at build time** (done). `tools/gen_build_info.py`
now digests `components/shader-bridge/{src,include}` plus `tools/{fssm_record,hlsl_emit}.py`
and bakes `SCARAB_TRANSLATOR_HASH` into the generated header; `src/shader_cache.cpp`
uses it as the cache's version constant, so this *removes* the hand-bumped number
(and its documented "forgetting to bump is silent" shortcut) rather than adding a
second field.
- Gate: G20 now also asserts the header equals a fresh digest of those sources and
  that the digest moves when one changes (on a throwaway tree); G15 asserts the
  cache on disk carries that value, and the stale-version refusal already proves a
  mismatched cache is refused by name. Green (2026-12-01).

### Phase F — the dominant class and the tail — CLASSIFIED (2026-12-01)

The classification this phase asked for is done, measured and documented; the
implementation is not, and its blockers are named rather than assumed.

| class | measured | where |
|---|---|---|
| mesh / amplification | **8,420 streams (33.3%)** | `docs/isa/mesh-coverage.md` |
| RT / ray queries | **64 streams (0.25%)**, not 1,017 | `docs/isa/rt-classification.md` |
| merged geometry stages | 195 streams | mesh-coverage.md |
| 64-lane-wave compute | not yet counted | open |

Two corrections this measurement forces on the ordering below:

1. **RT is not the high risk.** ROADMAP §3's "1,017 untranslatable RT shaders"
   does not survive measuring: 64 streams contain ray ISA, the ray surface is two
   standard RDNA2 image ops (`image_bvh_intersect_ray`, `image_bvh64_intersect_ray`)
   that the recompiler already classifies as a ray query, and the ~1,000 shaders
   named for RT are ordinary compute. What remains is semantic (matching the DXR
   ray-query model), and it is not a reason to fund RT ahead of mesh.
2. **Mesh is blocked on the ABI, not the ISA.** Mesh uses ordinary RDNA2 (LDS
   payload, `s_barrier`, `s_sendmsg`). What it needs is the mesh *argument*
   plumbing moved off the PS5 push-constant layout onto the D3D12 root signature +
   `DispatchMesh`/`GetMeshPayload()` — i.e. the B3 host contract. The decode
   blocker this note was written against the IS closed (gates G17/G24); the vendor
   recompiler's own gfx1013 gap is not.

So the volume is still mesh, and mesh now depends on B3 + C rather than on the
corpus being classified. The 195 merged-geometry programs are one program per
stage group (VIctory's `MeshConfiguration`), and 64-lane-wave compute must be
counted before the host is asked to support it.

## 8. Files likely to change

- Create: `components/shader-bridge/src/{shader_record,shader_ir,shader_structure,shader_resource}.cpp`,
  matching `include/` headers; `docs/shader-translation-layer.md`;
  `tests/{shader_record_test,shader_emit_tests,dxil_validate}.cpp`.
- Modify: `components/shader-bridge/src/{shader_emit,shader_bridge,shader_cache,shader_dxc}.cpp`,
  `include/shader_bridge.h`, `components/shader-bridge/CMakeLists.txt`,
  `tests/CMakeLists.txt`, `docs/{ROADMAP,MILESTONES,shader-warmup,shader-abi-notes}.md`,
  `tools/{emit_depth,hlsl_emit}.py`.
- Reference only (do not copy wholesale): `~/Documents/gta6/VIctory/crates/victory-shader/**`.

## 9. Tests / validation

- Existing to keep green: **G6** (HLSL→DXIL contract), **G15** (warm-up/cache),
  **G16** (C++↔Python emitter parity), **G17** (decode vs reference).
- New: **G21** record/bindings, **G22** record parity (C++↔Python),
  **G23** IR shape, **G24** IR corpus (vs the Python boundary model),
  **G25** structurisation, **G26** resource tracing, **G27** the emitter's
  refusal on a span the IR will not build (hostile input), plus a test-time
  **DXIL validator** gate and the **B3** bound-shader pipeline gate.
- Every gate asserts *what* resolved, never just *that* something did
  (AGENTS §5); anything that cannot run exits **77**, never 0.
- Host execution: extend the `d3d12_xs` triangle path (`path-to-a-frame.md` F1) to
  run translated shaders on the host device + WARP, as VIctory does.

## 10. Risks, tradeoffs, open questions

| risk | impact | mitigation |
|---|---|---|
| Porting 12k-line `lower.rs` by hand in C++ | months, drift | port the *shape*; gate each stage structurally; do not chase byte-parity past the Python reference |
| `dxcompiler.dll` at runtime | packaging + licence on a player's machine | keep as near-term only; the bitcode decision (D1) is the exit |
| Bindings layout differs for merged/mesh stages | the dominant class stays blocked | `native.rs` notes merged stages use another layout ("not read"); measure it early with the vendor disassembler oracle |
| ray tracing (1,017) | may be untranslatable as-is | classify ISA against standard DXR intrinsics **before** building (§Phase F3, ROADMAP §4) |
| Host wave size (needs 64-lane waves for some compute) | draws silently wrong | declare `WaveSize` and refuse on an unsupporting device (VIctory's rule) |
| SCARAB's walk is a fitted linear walk, not control-flow | decodes data as instructions | the control-flow walk in `gfx10/mod.rs` is a candidate port for Phase C |

**Open questions**

1. **Which runtime call carries the FSSM bytes?** SCARAB's ABI notes say
   `D3D12UploadCustomMicrocodeX` is "scheduler microcode, not obviously the shader
   path". VIctory translates at **pipeline creation** from the bytes the title
   passes. Re-plan the runtime hook around that measurement; until then the seam
   is warm-up/cache only.
2. **Do we ship a cache or a compiler?** Path-to-a-frame F3b says ship a populated
   cache for the title's frame; Phase B–C make a compiler possible. Decide when
   Phase C lands.
3. **Licence text.** Confirm both LICENSE files are GPL-3.0 (VIctory's is the
   GPL-3.0 text; SCARAB's headers say `GPL-3.0-only`) and record the attribution
   requirement in `NOTICE.md` before any ported code lands.
4. **Is `native.rs`'s record layout complete?** It marks the merged-stage layout
   and XDAT kinds `0x0e`/`0x10`/`0x12` as "not decoded yet" — treat those as
   first-class work items, not trivia.

## 11. Attribution

Anything ported from VIctory (GPL-3.0) must be attributed in `NOTICE.md` and the
file header, per AGENTS §6 (public repo: state what is not ours). Layouts and
algorithms recovered independently do not require it, but citing the sibling is
honest and cheap.

## Reproduce this investigation

```
cd ~/Documents/gta6/scarab
sed -n '1,75p' docs/ROADMAP.md                     # the HLSL-vs-bitcode rationale
sed -n '1,110p' docs/plans/2026-11-30-path-to-a-frame.md
wc -l components/shader-bridge/src/*.cpp tools/hlsl_emit.py

cd ~/Documents/gta6/VIctory/crates/victory-shader
find src -name '*.rs' -exec wc -l {} + | sort -n | tail -20
sed -n '1,120p' src/emit/mod.rs                    # the host binding contract
sed -n '70,200p' src/native.rs                     # the FSSM record layout
sed -n '1,60p'  src/ir.rs src/structure.rs src/gfx10/mod.rs
sed -n '1,20p'  src/emit/validator.rs              # DXC is tests-only
sed -n '1,40p'  build.rs                           # source-hash cache key
```
