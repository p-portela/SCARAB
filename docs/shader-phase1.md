# Phase 1 — one shader end to end, and exactly where it stops

ROADMAP phase 1 is to close the shader loop once, on the simplest shader, so
everything after it is repetition. This is the honest state of that loop. Tool:
`tools/phase1_probe.py`, which walks the stages for one container and names the
blocker. Nothing here is asserted that the probe cannot show.

## The loop, stage by stage

| stage | state | evidence |
|---|---|---|
| 1 FSSM → RDNA2 | **done** | `scarab_shader_unwrap()` / `tools/fssm_bindings.py`: the container is unwrapped, the code span and stage are reported, and 25,889/25,889 corpus payloads parse. Note the span opens with a 6-dword record that is not code (`docs/isa/shader-isa-notes.md` §8). |
| 2 RDNA2 → IR (decode) | **done** | the local decoder accepts every corpus stream, 25,321/25,321, 0 refusals (`tools/decoder_baseline.py`). |
| 2b boundary model | **done** | gate replaced: the walk must cover every dword and end on `s_endpgm` + pad. The old count-agreement metric could not referee it (§7). |
| 3 IR → HLSL | **partial** | `tools/hlsl_emit.py`: the ISG1/OSG1 interface is emitted exactly; the body is emitted for a measured subset (V_MOV_B32, V_MIN_U16, EXP, no-effect SOPP) and refused by name otherwise. |
| 4 HLSL → DXIL | **ready** | gate G6 (`dxc_emit_test`) compiles HLSL to a real DXIL container locally, verified part-by-part. |
| 5 interface oracle | **closes** | `tools/phase1_close.py` runs the chain for one container and reports MATCH — achieved for `PS_AlphaTransmission_187cb7f7` (ISG1 14/14, OSG1 1/1, SFI0 match). |

Run it:

```
tools/phase1_probe.py <container.dxbc>                # stage-by-stage state
tools/phase1_close.py <container.dxbc>                # the whole loop + verdict
tools/phase1_close.py --sweep artifacts/shaders       # how many containers close
```

The shape has changed. **The loop now closes for a real shader**: the console
container goes in, our HLSL comes out, the vendor DXC compiles it, and the
interface oracle matches — no GPU, no console. What is *not* done is coverage:
the body emitter models a handful of opcodes, so most shaders still stop at a
refusal that names the instruction it would need next. That is a work list, not
an unknown.

## What closes stage 2, and why it is not mesh- or RT-specific

One change unblocks everything: **teach the VOP3 decoder the gfx10.3 native
modifier encoding**, as a second decode path selected by target, alongside the
existing gfx1013 path (`checkNativeVop3Modifiers` / `supportsNativeVop3SourceModifiers`
in the upstream decoder). RDNA2 encodes `abs`/`neg`/`op_sel`/`clamp`/`omod`
directly in the VOP3 word; gfx1013 uses the older `SUDWA`/legacy encoding, so the
decoder refuses the native form and stops at the first such instruction — which is
in nearly every shader. This is independent of the corpus's mesh/RT/PS split: it is
the encoding of an instruction class, present everywhere.

The boundary model (2b) is a *separate* problem and does not need the decoder — it
is fitted against the vendor disassembler (`tools/xbsc_boundaries.py`), and it must
be fitted before a decode can be trusted instruction-by-instruction. The two meet
only when a decode is fed into the recompiler: 2 gates whether *anything* decodes,
2b gates whether the decode is *exact*.

## What is deliberately not built

The IR → HLSL emitter (stage 3) is not started, because writing it against an
unfitted decode would be building on sand — its input shape is not stable until 2b
is closed. Stages 4 and 5 are already proven, so when a decode lands the remaining
work is the emitter alone.
