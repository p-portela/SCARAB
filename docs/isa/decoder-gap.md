# The gfx1013 decoder gap — what one real console shader needs that it lacks

The shader ABI notes ask whether the upstream recompiler's **gfx1013** (PS5)
decoder can consume a real console (gfx10.3 / RDNA2) stream, and item 5 asks to
extend it to full gfx10.3 forms. This note answers the first question with a
measurement. Tool: `tools/decoder_gap.py`; decoder: the upstream recompiler's
`rdna2_recompile --disasm` (external, not vendored).

## Measurement

Ran the decoder's `--disasm` over **all 25,321** extracted streams and bucketed the
failure reasons (normalised — the decoder's messages embed a per-shader program
counter and opcode id, which are stripped so the reasons bucket).

| verdict | count | share |
|---|---|---|
| decoded OK | 4 | 0.0% |
| failed | 25,317 | 100.0% |

Failure reasons:

| count | reason |
|---|---|
| 25,267 | `VOP3 source modifiers are not implemented` |
| 9 | `unsupported SOP2 opcode N` |
| 9 | `unknown RDNA instruction family` |
| 6 | `unsupported scalar source operand code N` |
| 6 | `VOP2 opcode is not implemented` |
| 3 + 3 + 2 + 2 + 2 + 1 + 1 + 1 + 1 | MUBUF / FLAT / export / MIMG / VOP1 / VOP3P / DS / branch-target tail |

**99.8% of the corpus fails for one reason**, and it fails at the very first such
instruction — so the decoder never gets far enough to hit the tail.

## What the reason means

RDNA2 (gfx10.3) encodes **native** source and result modifiers — `abs`, `neg`,
`op_sel`, `clamp`, `omod` — directly in the VOP3 word for a large set of ops.
gfx1013 has a different (`SUDWA`/legacy-modifier) encoding and the decoder's
`checkNativeVop3Modifiers` rejects a VOP3 whose modifier bits are set unless the
opcode is in `supportsNativeVop3SourceModifiers`. On this corpus essentially every
shader sets them: the console compiler targets full RDNA2 and emits the native
form throughout.

So this is not "a decoder gap on a few exotic opcodes". It is the encoding *style*
of an entire instruction class, present in almost every shader, and it blocks 100%
of the corpus at the first VOP3-with-modifiers.

## Consequence

- **The gfx1013 decoder cannot be used as-is on this title.** Both the recompiler
  front end (ROADMAP phase 1, `rdna2_recompile`) and any recompiler-based
  boundary oracle are blocked on it. The `RDNA2 decoder gaps` risk in ROADMAP
  section 3 is therefore not "medium" in effect — it is a hard gate on the whole
  shader pipeline.
- **The fix is bounded and named:** teach the VOP3 decoder the gfx10.3 native
  modifier encoding (a second decode path selected by target, alongside the
  existing gfx1013 path). Everything else in the reason table is a small tail
  (SOP2, VOP1/VOP2 opcode cover, scalar operand codes, MUBUF/FLAT/DS/export edge
  cases) and cannot even be reached until this lands.
- **It is independent of the length model** (`docs/isa/shader-isa-notes.md`
  sections 4–5): the boundary fit uses the *vendor's* disassembler and does not
  need the gfx1013 decoder. The two workstreams meet only when a decode is fed
  into the recompiler.

## Reproduce

```
python3 tools/decoder_gap.py --decoder <path-to>/rdna2_recompile <corpus-dir>
python3 tools/decoder_gap.py --selftest          # offline, no decoder needed
```

The per-file output names each stream and its exact failure string; the summary
prints the normalised distribution above.
