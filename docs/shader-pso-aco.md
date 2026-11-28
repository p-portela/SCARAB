# The cooked PSO / ACO container — what it is, and whether we can translate it

Status: **the container is understood and parsed; translation is refused in both
directions, and both refusals are the same recompilation problem, not a format
gap.** Closes the "cooked-PSO / ACO" open gap in `docs/ROADMAP.md` (section 4,
open question 2) with a verdict. Container parser: `components/shader-bridge/include/cooked_pso.h`
(honest port of the vendor's MIT `aco_*` container helpers, with attribution).

## 1. What "cooked" means here

On the console a pipeline state can be lowered ahead of time and serialised to a
self-contained blob. The vendor exposes that as an offline API ("ACO"): cook a
stage, serialise the pipeline state, and inject the result into a DXIL-shaped
container as a named part. The relevant verbs, read from the vendor's own
(headers are MIT, safe to read and to port):

| verb | direction |
|---|---|
| `AcoOfflineCookGraphicsStage(stage, pDxilBytes, rootSig, opts, &blob, &size)` | **DXIL in** → cooked stage blob out |
| `AcoOfflineSerializePipelineStateX(streamDesc, rootSig, gfxOut, csOut)` | pipeline description → serialised PSO |
| `AcoOfflineInjectCookPartIntoDxil(dxilContainer, fourcc, payload, …)` | insert a cooked part into a DXIL container |
| `AcoOfflineFindCookPartInDxil`, `AcoOfflineEnumPartsInDxil`, `AcoOfflineStripPartsFromDxil` | read / enumerate / strip cooked parts |

The single most important fact is the **input type of the cook**: `pDxilBytes`,
`cbDxil`. The vendor's cooking path **consumes DXIL and produces console GPU
machine code.** It is an offline lowering, in the same direction as the runtime
driver. It is not a decompiler and does not go the other way.

## 2. The container layout

A cooked pipeline state is a standard DXBC-shaped container (the same 32-byte
header the repo already walks for `DXIL`/`DXBC` parts) carrying one of two parts:

| part | meaning |
|---|---|
| `'ACGS'` (`0x53474341`) | a cooked **graphics** stage |
| `'ACCC'` (`0x43434341`) | a cooked **compute** PSO |

`'ACCC'` is itself an `'XPSF'` directory (`magic 0x58505346`, 16-byte header,
`count` 16-byte entries `{type, offset, size, reserved}`, then payloads). The
entry types that matter:

| type | span |
|---|---|
| 0 | the command packet (always present) |
| 1 | PSO-level metadata |
| 6 | the compute shader's **console GPU ISA** (`ALIGN 256`) |
| 7 | compute-shader metadata |

So the cooked container, like the FSSM container, ends in **console GPU ISA**. The
cooked-PSO problem and the FSSM-shader problem converge at the same place: once
you have the ISA span, the job is the RDNA2 → DXIL recompilation
(`docs/fssm-analysis.md`, `docs/shader-abi-notes.md`), not container parsing.

`cooked_pso.h` implements exactly this and nothing more: `..._find_dxbc_part`,
`..._view_from_xpsf`, `..._view_from_container` (accepts either an `XPSF` blob or
a DXBC container carrying `'ACCC'`), and `..._enum_parts`. It touches bytes, never
a driver or a compiler, so it self-tests with synthetic input on any host — the
check lives in the emitter test binary (`components/shader-bridge/src/dxc_emit_test.cpp`)
so a container regression fails even where no vendor compiler is linked.

## 3. Relation to `D3D12UploadCustomMicrocodeX`

These are **two different delivery paths**, and `docs/ROADMAP.md` section 4 asked
them as separate questions:

- **Custom microcode upload** — the title hands pre-compiled GPU microcode to
  `D3D12UploadCustomMicrocodeX` at run time. The payload is the FSSM container
  holding RDNA2 machine code (`docs/shader-library.md`). This is what the title in
  hand actually ships: a `shaders.rpf` full of FSSM records.
- **Cooked PSO** — a pipeline state is lowered offline (via ACO) and serialised
  into a DXIL-shaped container as an `'ACGS'`/`'ACCC'` part, then loaded as a
  pipeline state. No runtime compiler call is needed.

A blob tells you which one it is by its container: FSSM carries `'FSSM'` inside a
`'DXIL'` part; a cooked PSO carries `'ACGS'`/`'ACCC'`. Both end in console ISA, so
**neither changes the translation work** — the front half differs, the back half
(RDNA2 → DXIL) is identical.

## 4. Verdict

**Can the repo parse a cooked PSO?** Yes — `cooked_pso.h`, with a synthetic
self-test. It resolves a pipeline blob to its packet / metadata / ISA / meta spans
and refuses loudly (`ACO_CSO_E_*`) on anything malformed.

**Can the repo translate a cooked PSO into something a PC runtime accepts?**
**No — not yet, and not by a container trick.** The ISA span inside `'ACGS'`/
`'ACCC'` is the same RDNA2/gfx10 machine code the FSSM path carries, so this is
the same RDNA2 → DXIL recompilation that `docs/ROADMAP.md` phase 1 has not yet
closed. Parsing the container and translating the program inside it are different
problems; only the first is done.

**Can the vendor's ACO be used to reverse a cooked PSO?** **No.** Its cook entry
points take `pDxilBytes`; the offline path only runs DXIL → console ISA. There is
no export that turns console ISA back into DXIL, so ACO is useful to us as
*format documentation* (which is exactly what `cooked_pso.h` ports) and as the
proof of the cook direction — not as a translator.

**Can the repo emit a cooked PSO?** **No, and it should not want to.** A cooked
PSO is an artifact for the *console* driver. The PC targets accept DXIL and PC
pipeline state; the useful PC-side output is the DXIL shader
(`docs/ROADMAP.md` section 0), which is a DXC job, not an ACO one.
