# Mesh / amplification coverage — the size of the surface, and the plan

Mesh and amplification are **mandatory** on this title, not optional: they are
33% of the shader corpus and SM 6.5+. ROADMAP phase 2 places them next to ray
tracing, and the shader ABI notes (work item 4, Q5) sketch what has to change.
This note puts numbers on the surface. Tool: `tools/mesh_classify.py`.

## Measured surface

Over the full 25,321-stream corpus:

| measure | value |
|---|---|
| mesh / amplification streams (`MS*`, `MSNC`, `MSR`, `AMS`, `AMSNC`, `APS`, `MST`, `MSTS`) | **8,420 (33.3%)** |
| stage histogram (top) | PS 10,178 · MS 4,693 · MSNC 3,105 · CS 2,541 · VS 1,591 · MSR 382 · GS 195 · APS 90 · AMSNC 51 |
| `s_barrier` (SOPP opcode 10) | 16,619, across 8,330 streams |
| `s_sendmsg` (SOPP opcode 16) | 8,284; the `imm16` is `0x9` in every observed case |
| LDS traffic (`DS` family) | present (thousands of ops) |

Only **presence** is reported: the length-aware walker's exact instruction counts
are not fitted yet (`docs/isa/shader-isa-notes.md` sections 4–5), so a family
count is trustworthy but a stream's instruction count is not.

## What the ISA side says

The picture matches the model in the ABI notes exactly:

- **`s_barrier` in nearly every mesh stream** — mesh dispatch is a compute-like
  launch with thread-group synchronisation, and the payload is group-shared.
- **`s_sendmsg` with a single message value** — one message family is used
  throughout; it is not a per-shader variety of group requests.
- **LDS (`DS`) traffic** — the payload and the amplification→mesh handoff move
  through groupshared memory, which is what `DispatchMesh`'s payload and
  `GetMeshPayload()` map onto on D3D12.

So the *ISA* side of mesh (LDS payload, `s_barrier`, `s_sendmsg`) is ordinary
RDNA2 — nothing exotic — and the upstream recompiler already exercises it in its
PS5 mesh path.

## The actual work, and what is blocked

The gap is **not** the ISA; it is the binding/argument plumbing (ABI notes item 4):

- The recompiler's `GraphicsCompileContext.mesh` / `MeshConfiguration` is sized
  for **PS5** mesh draw arguments delivered through PS5 push constants
  (`MeshDrawPushOffsetBytes`, `MeshArgumentAddressDword`).
- D3D12 delivers mesh parameters through the **graphics root signature**, and the
  amplification→mesh payload through `DispatchMesh(...)` read as
  `GetMeshPayload()` — a different container for the same idea.
- So `mesh`'s argument delivery must be generalised away from the PS5
  push-constant layout to the D3D12 root-signature + payload model. The ISA
  traversal itself needs no new work.

**Everything mesh is blocked on the same two open items as the rest of the
pipeline**: a stream must decode before any of it can run — the gfx1013 decoder
rejects RDNA2 VOP3 source modifiers in ~every shader
(`docs/isa/decoder-gap.md`), and the boundary model is not fitted
(`docs/isa/shader-isa-notes.md` sections 4–5). Nothing mesh-specific can be
verified until a decode exists.

**Unverified and to be treated as such:** the console D3D12 user-SGPR slot layout
for mesh/amplification stages (ABI notes Q5) — the console SDK pages are
NDA-gated, so it has to come from the FSSM binding table plus runtime validation.

## Reproduce

```
python3 tools/mesh_classify.py <dir-of-rdna2-streams>
python3 tools/mesh_classify.py --selftest          # synthetic, offline
```
