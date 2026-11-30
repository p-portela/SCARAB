# console shader ISA evidence recovered from `xbsc_xs.dll`

`xbsc_xs.dll` (16,802,360 B, sha256 `38611e0c7d5bfce734fbe5facbd526ec45f616412be1119d294dfcf652b29e28`)
is the console shader compiler shipped in the console stack redist. It is not just a
compiler: **it embeds an ISA reference and the vendor's own encoding rules.**

Extraction tool: `tools/peinfo.py`. Outputs:
- `docs/isa/xbsc-isa-mnemonics.txt` — 1,542 ISA mnemonics
- `docs/isa/xbsc-isa-docs.txt` — 856 specification/doc sentences

## 1. What "FSSM" is, confirmed from the compiler side

Magic-byte scan (`tools/peinfo.py::MAGICS`) over the shader-toolchain DLLs:

| DLL | `FSSM` | `XBCH` | `XDAT` | `DXIL` | `DXBC` |
|---|---|---|---|---|---|
| `xbsc_xs.dll` | **5** | 3 | 3 | 6 | 6 |
| `dxcompiler_xs.dll` | **5** | 3 | 3 | 6 | 6 |
| `xgs12_pc_xs.dll` | 0 | 6 | 6 | 6 | 6 |
| `dxcompiler.dll` (PC) | **0** | 1 | 0 | 6 | 6 |
| `dxil.dll` (PC validator) | 0 | 1 | 0 | 6 | 6 |

The console compilers contain `FSSM` and `XBCH`/`XDAT`; the PC compiler does not
contain `FSSM` at all. The `FSSM` occurrences sit in `.text` immediately after
comparison instructions (`...rS.:FSSMuK.` — a 4-byte compare against the magic),
i.e. the compiler *recognises* the container, it is not a coincidental substring.

This independently confirms the earlier finding that the game's 25,889 shader
payloads are `FSSM` v0x101 wrapped in an `XBCH` (zlib) stream inside an `XDAT`
container, and that `FSSM` is the console's compiled-shader format — the thing
`d3d12_xs.dll`'s `D3D12UploadCustomMicrocodeX` exists to deliver.

## 2. The console exposes a *disassembler* — we do not have to guess the ISA

`xbsc_xs.dll` exports 43 functions. The relevant ones:

| export | role |
|---|---|
| `SCCompileMultiShadersconsole` | compile for Scarlett |
| `XBSC_AssembleShader`, `XBSC_GetAssembledShader` | **assemble** text/IR → hardware microcode |
| `XBSC_DisassembleRawShader`, `XBSC_GetDisassembly` | **disassemble** hardware microcode → text |
| `XBSC_DisassembleHwPipeline`, `XBSC_DisassembleHwPipelineWithCallback` | disassemble a whole pipeline |
| `XBSC_CompressBuffer` / `DecompressBuffer` / `GetCompressedBuffer` / `GetDecompressedBuffer` | the `XBCH` zlib container |
| `XBSC_SerializePipelineCompileInput` / `...Output`, `XBSC_Deserialize…` | the cooked-PSO container |
| `SC_ConvertRootSignatureToSCInputs`, `XBSC_CompileRootSignature`, `XBSC_GetCompiledRootSignature` | root-signature → shader-binding ABI |
| `XBSC_GetShaderStats`, `XBSC_DumpShaderStats`, `XBSC_GetRegPressure` | analysis |
| `XBSC_CreatePixDwarfApi` | PIX debug info |
| `SCDump{,Merged,Raw}HwShader{,Data}` | dump hardware shaders |

Consequence: the 25,321 extracted RDNA2 streams do not need to be decoded by
inference. The vendor ships the tool that decodes them. Running it is the
decisive validation of `docs/fssm-analysis.md`.

## 3. The VOP3 encoding rule, stated by the vendor

Among the 856 embedded spec sentences:

> Offset to add to any **VOP1** opcodes when they need to use the VOP3 encoding.
> For example, `SQ_V_OP1_OFFSET + SQ_V_MOV_B32` generates the VOP3 version of MOV.

> Offset to add to any **VOP2** opcodes when they need to use the VOP3 encoding.
> For example, `SQ_V_OP2_OFFSET + SQ_V_ADD_F32` generates the VOP3 version of ADD.

> Offset to add to any **VOPC** opcodes when they need to use the VOP3 encoding.

> Offset to add to any **VINTRP** opcodes when they need to use the VOP3 encoding.

> Instruction `'%s'` in VOP3 encoding **cannot accept absolute value modifiers**.

> Cannot represent opcode `'%s'` in any VOPC/VOP1/VOP2/VOP3 encoding.

> Vector instruction cannot be promoted to the VOP3 encoding; it must use the
> VOP2/VOP1/VOPC encoding. As a consequence these instructions may not use the
> input modifiers `-x`, `abs(x)`, nor may they use the output modifiers `mul`,
> `div`, `clamp`.

This settles the shape of the question that blocked the decoder sweep: a VOP3
opcode field is *not* a flat opcode space — it is a base space plus offset-encoded
VOP1/VOP2/VOPC/VINTRP sub-spaces. the upstream shader recompiler already implements this convention:

```
RdnaVectorOpDecoder.cpp:641   return opcode >= 0x100u && opcode <= 0x13fu;   // VOP2 in VOP3
RdnaVectorOpDecoder.cpp:645   return opcode >= 0x180u && opcode <= 0x1ffu;   // VOP1 in VOP3
RdnaVectorOpDecoder.cpp:657   const auto vop2Encoding = opcode - 0x100u;
RdnaVectorOpDecoder.cpp:664   lookupVectorOpcode(vop3EncodedVop1Opcodes, opcode - 0x180u, ...)
```

So decoding `0x180` as `VNop` (VOP1 offset + V_NOP) is **the intended behaviour of
the upstream recompiler's tables, and the vendor's documentation confirms that convention exists.**
The earlier conclusion — "either the console `0x180` mapping differs, or my field
decode is wrong" — therefore resolves toward the second option.

## 4. What this does and does not prove

Proven: the FSSM container belongs to the console shader compiler; the vendor ships
a disassembler; the VOP3 offset-encoding convention is real and documented.

**Not proven:** the numeric values of `SQ_V_OP{1,2,C}_OFFSET` / `SQ_V_INTRP_OFFSET`.
They are compiler constants and do not appear as strings. the upstream recompiler's `0x100` / `0x180`
match the well-known published convention, and the vendor text confirms the
convention's existence, but the constants themselves are still taken on trust.

That distinction matters for one specific thing: an alternative reading of the
failure list is that the affected words are simply **not instruction boundaries**
at all — the walker is misaligned, and it is decoding operand or padding bytes as
opcodes. Under that reading, opcode `0x180` carrying `abs`/`op_sel`/`clamp` is
exactly what garbage looks like: `V_NOP` cannot take modifiers, so `0x180` *with*
modifiers is not a real instruction. The check to run is whether the failing words
sit after the end of the real program (the streams are padded with repeated
`s_code_end`, `0xBF9F0000`) or immediately after a literal-consuming instruction
whose word count was mis-decoded.

The measurement has now been run, and it settles the question:

**It is our walker's instruction *length*, not a wrong opcode table and not a bad
extraction.** Evidence, with the vendor as the reference:

- The oracle runs the whole corpus: all 25,321 streams disassemble through
  `XBSC_DisassembleRawShader` with no fault (`tools/xbsc_corpus.sh`).
- Both decoders agree on *where the program ends*: the `s_code_end` padding tail and
  the word holding `s_endpgm` match. So the extracted slice is right, and the word
  streams are not the problem.
- They disagree on how the code region is *cut*. On a 2,000-shader sample our walk
  produces a different instruction count in 97.2% of shaders and is **never lower**
  than the vendor — we split instructions the vendor keeps whole (typically by 2-5%
  of the instruction count). Only 2.5% agree on the instruction index at which
  `s_endpgm` is reached.
- The families we see are the families the vendor prints (VOP*, SOP*, SMEM, EXP,
  MIMG), so the top-level table is broadly right; what is wrong is the per-instruction
  word count.

The leading identified cause is the literal dword: a 1-dword instruction whose SRC0
field is the `0xFF` sentinel is followed by a constant word, and until recently we did
not consume it (see the `LITERAL_FAMS` rule in `rdna2_classify.py`). A boundary diff on
one pixel shader (`tools/xbsc_boundaries.py`) still shows ~17% of boundaries disagreeing,
so the length model needs fitting to the oracle rather than guessing — that tool prints
the vendor's exact boundary set for any stream by prefix probing, which makes the fit
mechanical.

Also worth recording: the vendor itself emits `SOPP_invalid_32`-style lines (1-49 per
shader in the sample), i.e. some words are not valid instructions for it either.
That residue is separate from the boundary question and is not ours to fix.

### The four rules found since, and what is left

Four boundary rules were added from the sibling gfx10 → DXIL decoder (VIctory,
`gfx10/mod.rs::instruction`), which is independent of the vendor's text but
decodes the same silicon:

| rule | why it matters |
|---|---|
| `SOPK 0x15` (`s_setreg_imm32_b32`) is **2** dwords | it was the largest single bucket (12,171 streams stopped there); one missing dword shifts the rest of the stream |
| SRC0 ∈ {`0xF9` SDWA, `0xFA` DPP16, `0xE9` DPP8, `0xEA` DPP8-fetch-inactive} also appends a dword | we only consumed the `0xFF` literal |
| `SOPC`/`SOP2` test **both** source fields for the sentinel | their second source can hold it |
| `V_MADMK/V_MADAK/V_FMAMK/V_FMAAK` are 2 dwords regardless of SRC0 | the constant is the instruction |

### Resolved: the walk now matches the reference decoder exactly

The fit is done, and it was done against the *reference implementation* rather
than the vendor's text. `tools/xbsc_corpus_compare.py` over a 400-stream sample
reads 4.0% instruction-count agreement, but that metric is unusable: the vendor
prints more lines than the dword count allows in places, and its own output never
reconciles the two walks' start offsets — the prefix-probe count in
`tools/xbsc_boundaries.py` is a heuristic that skips a word after any 8-digit hex
literal. Chasing those artefacts would have fitted our walk to the tooling.

What settled it: **VIctory's `gfx10/mod.rs::instruction` is an independent
implementation for the same silicon, proven by rendering this title**, so its
length rules are the reference. `tools/decode_reference.py` reimplements those
rules from that source and requires our walk to agree boundary-for-boundary.
Result: **25,321 / 25,321 streams agree, 0 differ** (CTest gate **G17**, 70 s).

The last bug it found was a field width: SRC0 is a **9-bit** field, and the
SDWA/DPP sentinels are 8-bit values, so `0x1E9` (a VGPR address) is not the
`0xE9` sentinel. Comparing the low byte instead over-consumed a dword on 143
streams. Same class as the SOPK one: one dword, every instruction after it.

Consequence for coverage: the walk is no longer the thing limiting translation.
Refusals are now purely "this opcode is not modelled", and the count moved by one
(307 of 25,321) — which is the honest measure of what a correct walk buys on its
own.)

## 5. Update — one cause fixed, the model still unfitted

The measurement was re-run on a fair corpus sample (every 125th of the 25,321
streams, 203 shaders, all stages): `tools/xbsc_corpus_compare.py` reports
**count_match 14/203 (6.9%)**, **s_endpgm-index match 10/203 (4.9%)**. So the
walker still disagrees with the vendor on ~94% of streams — the length model is
**not** fitted yet, and section 4's "97.2% differ" is confirmed as the right
order of magnitude rather than a stale figure.

One cause is now closed, from the recompiler's own source rather than by fitting:

- **VOP3 / VOP3P with a literal operand is three dwords, not two.** The vendor
  appends a literal dword when any 9-bit source field equals the sentinel `255`
  (`DecodeRdnaScalarSource` → `RdnaOperandKind::LiteralConstant`;
  `instructionHasLiteral` / `ReadRdnaLiteralOperands` in `RdnaInstructionDecoder.cpp`).
  Implementing this (`rdna2_classify.vop3_has_literal`) raised s_endpgm-index
  agreement on a small-shader sample from **22.9% to 40.0%**, with a smaller gain
  in count agreement. It is the single largest boundary fix so far.

- **Only two decoders ever append a literal.** Grepping the recompiler, only
  `RdnaVectorOpDecoder` (15 call sites) and `RdnaScalarOpDecoder` (4) call
  `ReadRdnaLiteralOperands`. The memory, image and export decoders never do, so
  `SMEM`/`MUBUF`/`MTBUF`/`MIMG`/`FLAT`/`DS`/`EXP` are always exactly two dwords
  (`MIMG` two plus its `nsa`). A boundary diff that blames a "third dword after
  SMEM" is therefore reading a *downstream* artifact of earlier drift, not a
  missing rule — which is why the remaining fit has to be done at the first
  divergence, not at the reported symptom.

Reproduce: `tools/xbsc_corpus_compare.py <vendor-capture>` (headline rates +
buckets) and `tools/xbsc_boundaries.py <stream.rdna2>` (the vendor's exact
boundary set for one stream by prefix probing, with each extra boundary's cause
grouped by the words it sits on — the tool with which the next rule is fitted).

### 6. Fit in progress — the first-divergence loop

`tools/boundary_first_diff.py <streams...>` finds the *first* word where the two
boundary sets differ and prints the surrounding words with our length and family.
Fitting at the first divergence is the method: a later symptom is usually a
cascade from one earlier wrong length (section 5), so per-boundary cause counts
mislead.

Cause found and **reversed** this round: the VOP3 literal rule is *structural, not
per-opcode.* An earlier fix gated it on the opcode's nominal source count, so a
VOP1-in-VOP3 (`0x180..0x1FF`, one source) ignored a `0xFF` in the src2 field and
read the instruction as two dwords. That was backwards: the sentinel counts in
*any* of the three 9-bit fields (word1 bits 0, 9, 18), even a field the opcode
does not name.

The measurement that settles it is corpus-wide, not per-boundary
(`tools/walk_rules.py`, 25,321 console streams): the unconditional rule walks
**98.4%** clean and **98.4%** land on an `s_endpgm` with only pad
(`0xbf9f0000`) after it, against **80.8%** for the source-gated rule. The words
that were read as "unknown instruction family" `0x30/0x31/0x34/0x39/0x3b/0x3f`
-- the largest blocker bucket, ~600 streams each -- are the *literal payload* of
a VOP3, not a family.

The old per-boundary metric (count_match 13→14/203) moved one stream and looked
like a win; it was noise. `tools/xbsc_boundaries.py` derives its boundaries by
prefix probing under the same length model, so it cannot referee the length
model itself. Corpus walk + `s_endpgm` can.

### 7. Verdict on the `count_match` gate

`count_match` is **not a usable gate**, and the 90% target in the roadmap is not
reachable against this oracle. With the length model now proven by three
independent means, it still reads 6.4% (13/203), because it measures the capture,
not us:

- our walk's word coverage is **exact on 203 of 203** streams — it consumes every
  dword and lands on `s_endpgm` with only pad after,
- the local decoder (a separate implementation) consumes **25,321 of 25,321**
  streams to `s_endpgm` (`tools/decoder_baseline.py`),
- the vendor capture that the metric compares against prints `invalid_32` lines
  **inside** streams it counts, and the headline is filter-sensitive in a way
  that has nothing to do with boundaries: excluding its `s_code_end` lines (the
  vendor's spelling for the pad word our walker also steps over) on the vendor
  side alone drops `count_match` from 6.4% to 0.0%. Filtering the pad
  consistently on both sides is a measurement change, not a boundary finding.

The distinguishing test is not "same count" but "does the walk end where the
stream ends". That test is now the gate: `tools/walk_rules.py` (deterministic,
no capture, no decoder). The vendor capture stays useful for *names*, once
boundaries agree — not for deciding them.

### 8. Correction: the length rule was never the root cause

The section above credits the structural literal rule with 98.4% vs 80.8%. That
comparison was **confounded**, and the rule change is not what did the work.

Every extracted code span begins with a **6-dword record that is not code** —
two 3-dword entries at words 0..2 and 3..5, each `[0xd580xxxx][0x03fe_xxxx][id]`.
Measured over all 25,321 streams:

- they occur at *exactly* words 0 and 3 — two per stream, no exceptions;
- the encoding prefix (`0x35`) and the opcode field (`0x180`) are **constant
  across every stream**, VS/PS/CS/MS alike, which no instruction set does;
- the third dword is **unique in 25,321 of 25,321** streams, where real literals
  form a small repeating pool (the known ternary range `0x140..0x17F`: 477
  distinct values in 51,876 literals — 3.0, π, π/2, 2/255, -65504).

So opcode `0x180` here is not `V_NOP` *and* not a native VOP3 op: it is not an
instruction. The unconditional rule happened to consume those two records as two
3-dword instructions, which is why it looked like a 17-point win. Walk the same
streams from word 6 and the two rules are **identical** — 3,868/4,000 clean and
3,867/4,000 ending s_endpgm + pad for *both*, against 3,868 vs 3,168 from word 0.
The entire difference was the record.

Consequences:

- the real fix is in **stage 1 extraction**: the code starts 24 bytes later than
  `code_off + 0x10` assumes. Not a naming fix, not a length fix.
- the decoder's 100% coverage is owed to consuming that record, not to the rule;
  it will need re-measuring once extraction skips it.
- the unconditional rule is still defensible for genuine 3-dword VOP3s — it is
  what the reference implements, and the two rules tie on real code — but it is
  not the cause of the coverage jump and must not be described as such.


