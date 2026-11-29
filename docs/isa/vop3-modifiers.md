# The VOP3 modifier gap — what it is, and what SCARAB now does about it

## The gap, in one paragraph

The gfx1013 (PS5) decoder used by the shader path refuses a VOP3 instruction when
its modifier bits are set and the opcode is not on a short allow-list
(`checkNativeVop3Modifiers` / `supportsNativeVop3SourceModifiers`). gfx10.3
(Scarlett) sets those bits in a large fraction of its instructions, and it stops
at the first such instruction — so 25,267 of 25,321 streams (99.8%) decode to
nothing. It is a **policy** refusal, not an encoding limit.

The in-repo ISA spec confirms modifiers are opcode-dependent and that an **SDST
encoding** exists where the same bits are a scalar destination instead:

> Instruction `'%s'` in VOP3 encoding cannot accept absolute value modifiers.
> Instruction `'%s'` modifier `'%s'` not allowed for instructions in the SDST encoding.
> — `docs/isa/xbsc-isa-docs.txt` lines 374-375

So the fix is not "ignore the bits" and not "widen a list by guesswork" — it is to
decode the fields and know, per opcode space, which role they play.

## What the working reference does

The sibling gfx10 → **DXIL** recompiler in the workspace (which renders this title
at ~1 fps) decodes VOP3/VOP3P modifiers **unconditionally** — no per-opcode
allow-list gate — and handles the scalar-destination forms separately. Its target
is DXIL (SM 6.6) containers, i.e. exactly SCARAB's target, not SPIR-V. That is the
model `gfx10_vop3.py` follows.

## What SCARAB now does — `components/shader-bridge/gfx10_vop3.py`

Decodes a VOP3/VOP3P pair to opcode, name, sources, destination, length (2 or 3
with a literal) and the modifier fields, and **never refuses**. `word0[14:8]` is
reported as `abs`/`opsel` for every VOP3/VOP3P **except the VOP3B opcode set** — ten
ids (the `*_co_*` carry-out trio, `v_div_scale_f32/64`, `v_mad_u64_u32`,
`v_mad_i64_i32`) — where it is reported as `sdst`. Two independent decoders on disk
agree on that set, and it is a *short list, not an opcode space*.

An earlier version of the rule treated whole opcode spaces (VOPC-in-VOP3,
VOP1-in-VOP3) as sdst. That was wrong: it inflated the scalar-destination share of
the census from 0.2% to 43.8% and hid the modifier bits. Corrected against both
decoders.

## Measured (400-stream sample, `tools/decode_coverage.py`)

| measure | value |
|---|---|
| VOP3/VOP3P instructions | 123,771 — **17.0%** of all instructions |
| decoded by `gfx10_vop3` | **100%** |
| in a modifier-field space | 99.8% (all but VOP3B) |
| modifier bits set there | 51,237 — **41.4%** of all VOP3/VOP3P |
| VOP3B (bits are a scalar destination) | 238 — 0.2%, none with bits set |
| modifier kinds | neg 25,475 · clamp 12,465 · omod 8,958 · abs 7,706 · opsel 3,044 |
| streams with ≥1 VOP3 whose modifier bits are set | **400/400 — 100%** |

Every stream carries at least one genuine modified VOP3 — which is exactly why the
decoder, which stops at the first one, decodes 99.8% of the corpus to nothing.

## What is NOT verified

**The per-opcode role of those bits is not observed, only documented.** A
field-level cross-check against the vendor disassembler is impossible right now:
our walk does not align with the vendor's on *any* stream tested — 0/96 mnemonic
agreement on count-matched streams, and no exact boundary agreement even on a
44-word stream (vendor: 39 boundaries, ours: 38). The cause is the same unfitted
length model as `docs/isa/shader-isa-notes.md` sections 4-5.

**Consequence, and a correction to the earlier note:** the boundary model and the
VOP3 decode are **not** fully independent. Decoding was independent; *verifying*
the modifier bits is not. The boundary fit (or the machine-readable ISA XML) is a
prerequisite for validating this decode instruction-by-instruction.

## Reproduce

```
python3 tools/decode_coverage.py <dir-of-rdna2-streams> --sample 400
python3 tools/decode_coverage.py --selftest
python3 components/shader-bridge/gfx10_vop3.py          # module selftest
```
