# Phase 1 — one shader end to end, and exactly where it stops

ROADMAP phase 1 is to close the shader loop once, on the simplest shader, so
everything after it is repetition. This is the honest state of that loop. Tool:
`tools/phase1_probe.py`, which walks the stages for one container and names the
blocker. Nothing here is asserted that the probe cannot show.

## The loop, stage by stage

| stage | state | evidence |
|---|---|---|
| 1 FSSM → RDNA2 | **done** | `scarab_shader_unwrap()` / `tools/fssm_bindings.py`: the container is unwrapped, the code span and stage are reported, and 25,889/25,889 corpus payloads parse. |
| 2 RDNA2 → IR (decode) | **blocked** | the gfx1013 decoder rejects RDNA2 native VOP3 source modifiers in 99.8% of streams (`docs/isa/decoder-gap.md`). |
| 2b boundary model | **blocked** | the length-aware walker agrees with the vendor on only 6.4% of a fair sample (`docs/isa/shader-isa-notes.md` §5). |
| 3 IR → HLSL | **not built** | no emitter; depends on stage 2. |
| 4 HLSL → DXIL | **ready** | gate G6 (`dxc_emit_test`) already compiles HLSL to a real DXIL container locally, verified part-by-part. |
| 5 interface oracle | **ready** | `tools/sigdiff.py` compares ISG1/OSG1/SFI0/PSV0 against the console container; it needs a stage-4 output to compare. |

Run it:

```
tools/phase1_probe.py <container.dxbc>
tools/phase1_probe.py --decoder <rdna2_recompile> <container.dxbc>   # observe stage 2 failing
```

The interesting property is the shape: **the two ends of the loop are done and the
middle is blocked.** Stages 1, 4 and 5 all work today; 2 and 3 do not. That is a
better position than a half-built translator at every stage, because the two
finished ends are exactly the parts that need no ISA knowledge (container
handling, DXC, signature comparison) and the blocked middle is one named problem.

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
