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

## The "unknown family" bucket is not (yet) 7 missing families

`tools/decoder_blockers.py` ranks the 18,937 blocked streams. The largest bucket
looks like missing dispatch: 3,625 streams reach `unknown RDNA instruction family`.
Keeping the numbers shows it is exactly six values, ~600 streams each:

| family | streams | family | streams |
|---|---|---|---|
| `0x39` | 649 | `0x3f` | 599 |
| `0x3b` | 617 | `0x31` | 589 |
| `0x30` | 614 | `0x34` | 557 |

Two readings, and the evidence does not yet separate them:

- **Missing families.** `GetRdnaInstructionFamily` (`RdnaInstructionDecoder.cpp:85`)
  knows 0x32/0x33/0x35/0x36/0x37/0x38/0x3a/0x3c/0x3d/0x3e. Six gfx10.3 values are
  absent, so each needs a dispatch case and a table.
- **Decoder drift, not missing families.** Every stream sampled has the failing
  word immediately after a `VOP3` (`0xd580xxxx`) whose second dword has
  `src2 == 0xFF`, the literal sentinel. If such a VOP3 really carries three
  sources, the instruction is three dwords and the decoder dropping the literal
  lands mid-instruction — on a value that cannot be an opcode word. Note
  `0x3f` with bit 31 set (`0xff...`) is not a valid family in any encoding, which
  is what a continuation word looks like. That would make this bucket the same
  literal bug already fixed in the walker
  (`docs/isa/shader-isa-notes.md` section 6), not new work.

The vendor cannot arbitrate on the sampled stream: its own output for
`AMSNC_VS_MirrorReflectionPedTransformSkinDecalsD_*` is incoherent
(`v_readlane_b32 s255, v152, s210`, `SOPP_invalid_32`), so it is not ground truth
there.

**Test that settles it** — run over 250 failing streams, and the two halves
disagree:

- Vendor side: the failing word is printed as an operand in **0** of 250 (0 of 4
  whose vendor text is clean, 0 of 246 with `invalid` lines). Not a literal, which
  argues for a short family list.
- Reference side: the working gfx10 → DXIL recompiler, which renders this title,
  has **no case for those six values either** (`gfx10/mod.rs`: its dispatch knows
  0x32/0x33/0x35/0x36/0x37/0x38/0x3A/0x3C/0x3D/0x3E and otherwise errors). So the
  decoder is not short by six values the reference has — neither implements them.

That contradiction has a third reading, and the code data points at it: every
sampled code span *opens* with the repeating shape

```
0xd580XXXX   VOP3, opcode in 0x180..0x1FF
0x03feXXXX   second dword whose src2 field == 0xFF   (the literal sentinel)
<value>      a word whose family varies per shader (0x3b, 0x0a, 0x24, 0x13, ...)
0xd580XXXX   next VOP3
```

If that VOP3 carries a literal the instruction is three dwords, the value is not an
opcode, and the six "families" are that value's top bits — a *word-length* bug
shared by our walker, the PS5 decoder and the reference, not a family gap. The
vendor failing to print it as an operand then means the vendor's own decode of
those streams is not aligned with ours, which the 246 `invalid` streams already
suggest.

Also measured while checking: one container yields **many** streams (the
`AMSNC_VS_MirrorReflection*` container produced six with different code sizes), so
stream↔container is not one-to-one and any per-container analysis must group by
payload, not by file.

**Next decisive step**: take one of the 4 clean-vendor streams, align our
walk to the vendor's line list, and read the mnemonic the vendor prints at the
failing index. That names the instruction and its true length, and settles
operand count for the 0x180 space in one observation.

## Reproduce

```
python3 tools/decoder_baseline.py          # rebuild + rate + top reasons
python3 tools/decoder_blockers.py --top 14 # ranked, with the opcode/family named
```

```
python3 tools/decoder_gap.py --decoder <path-to>/rdna2_recompile <corpus-dir>
python3 tools/decoder_gap.py --selftest          # offline, no decoder needed
```

The per-file output names each stream and its exact failure string; the summary
prints the normalised distribution above.

## Resolution: the six families are VOP3 literal payloads

The bucket above is not a family gap. The words reported as
`unknown RDNA instruction family` (`0x30/0x31/0x34/0x39/0x3b/0x3f`) are the
**literal payload dword of a VOP3**, reached because the walker read the
instruction as two dwords instead of three.

The rule is structural, not per-opcode: VOP3/VOP3P append the extra dword when
*any* of the three 9-bit source fields (word1 bits 0, 9, 18) is the sentinel
`0xFF`, including a field the opcode does not name as an operand. Two things had
to line up:

- `RdnaInstructionDecoder::instructionHasLiteral` decided from the *decoded
  operand list*, so a field the opcode skipped was invisible.
- `DecodeRdnaVop3` had early-return paths (the no-operand VOP1-in-VOP3 case is
  the common one) that returned *before* the literal word was ever appended.

Both are fixed in the local decoder tree, and the effect is the whole gap:

| round | decoded OK | failed | reason |
|---|---|---|---|
| 1 (source modifiers) | 6,384 | 18,937 | `unknown instruction family` 3,625 · `SOP2 opcode` 3,353 · `scalar source operand code` 2,533 |
| 2 (literal rule) | 25,274 | 47 | `VOP3 perm-lane op_sel bits are not implemented` |
| 3 (permlane op_sel) | **25,321 (100.0%)** | **0** | — |

**Round 2 is mis-credited** — see docs/isa/shader-isa-notes.md section 8. Most of
that jump came from the decoder consuming the 6-dword non-code record every
extracted span begins with, not from the literal rule; the count stands, the
*reason* does not. Fixing stage 1 to skip the record will move this number again,
and it must be re-measured then.

100% here means the decoder consumes every extracted stream to its `s_endpgm`
without refusing. It is not a claim that the emitted IR is correct — that is what
the IR stages and `tools/sigdiff.py` are for. Reproduce with
`python3 tools/decoder_baseline.py`.

The measurement behind the rule is `tools/walk_rules.py` (no decoder needed,
25,321 streams):

| rule | walks clean | reaches s_endpgm + pad |
|------|-------------|------------------------|
| unconditional (current) | 98.4% | 98.4% |
| source-count-gated (old) | 80.8% | 80.8% |

The old per-boundary probe metric (`tools/xbsc_boundaries.py`) moved one stream
when the source-count rule was introduced, which is why the wrong rule looked
like a win: its boundaries come from prefix probing *under the same length
model*, so it cannot referee the length model. A corpus walk that has to land on
`s_endpgm` followed only by pad (`0xbf9f0000`) can.
