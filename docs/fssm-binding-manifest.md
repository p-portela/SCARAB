# The shader-local binding manifest — what is verified, and what is not

The translation layer needs a PC equivalent of the console's resource bindings.
On the console those come from the PSO **root signature**, not the shader
(`docs/shader-abi-notes.md`, Q1/Q2), and the shader ABI notes' work item 1 calls
for capturing the per-shader record that follows the code region as the
*shader-local binding manifest*. This note fixes the verified boundaries of that
record. Tool: `tools/fssm_bindings.py` (Python) and
`scarab_shader_binding_manifest()` in `shader_bridge.cpp`.

## Verified tail structure

```
... code region ends at code_end ...
code_end          trailing s_code_end (0xBF9F0000) padding words
+padding          the per-shader metadata region   (large, variable — NOT decoded)
+4                u32 0xFFFFFFFF                   name-record marker
+8                u32 0, u16 0, u16 nameLen        (fixed)
+                 name bytes                       the shader name, e.g. *_Wrapped
```

## Measured, corpus-wide

Read over **all 25,889 supplied containers**:

| field | observation |
|---|---|
| payloads parsed | **25,889 / 25,889 — zero refusals** |
| marker + name record | present on every payload |
| embedded name | equals the container name on 630/648 of an even sample; the rest are variant-prefixed or slot-truncated filenames (see below) |
| metadata region | **8 B to 7,708 B; median 4,748 B** (~1.2 KB…7.7 KB) |
| trailing `s_code_end` pad | 4 words on every payload |

Three consequences worth stating plainly:

1. **The "binding region" is not a small record — it is the bulk of the payload.**
   The ten containers in `artifacts/early_xmas/shader-containers` gave 8–48-byte
   regions only because every one of them is a trivial `*_Clear` shader. Across
   the real corpus it is a median 4.7 KB metadata blob, which is where the
   reflection, register map and binding tables live.
2. **The embedded name is the base shader name; the container filename carries a
   variant prefix.** Observed mismatches are all of the form `APS_MirrorReflection…`
   / `AMSNC_VS_…` / `AVBatch…` / `BTL_…` on disk whose embedded name is
   `PS_MirrorReflection…` / `MSNC_VS_…` / `VBatch…` / `TL_…`. So the letter (or
   `A…`/`B…`) prefix on the *filename* is a game-level variant/permutation tag and
   the payload holds the base name. That matters for stage derivation: the payload
   alone reports `PS` for a shader the game calls `APS` (amplification). Where a
   container-supplied name is available it is the better source of the *stage
   variant*; the payload is authoritative for the base name and everything else in
   the tail. (A few filenames are also slot-truncated, e.g. `athering_…` for
   `PS_TiledWeathering_…`.)
3. **`code_end` is the unset sentinel `0xDEADBEEFDEADBEEF` on a minority of
   payloads** — the shaders sharing the `a250f417` hash, plus two others (17 in
   total). Those are exactly the cases `docs/fssm-analysis.md` records as the
   0.1% where `code_end != code_off + code_size`. The field is simply unset, so
   the end is derived from `code_off + code_size`; that is what turned those 17
   from parse refusals into ordinary payloads, and the derivation is implemented
   in both the tool and `scarab_shader_unwrap()`.

## What is NOT claimed

**The layout inside the metadata region is not decoded.** Its size, its varying
first dword (3 or 4) and the absence of any public prior art for `FSSM`
(`docs/shader-container-prior-art.md`) mean a guessed binding layout would be worse
than none. Decoding it is an open item, and it is one reason
`scarab_shader_synthesise_bindings()` still refuses: baking bindings also needs the
DXIL blob, which does not exist yet.

The extraction is deliberately narrow: verified boundaries, the base name, and a
refusal on a payload whose marker is missing or misaligned — nothing invented.

## Reproduce

```
python3 tools/fssm_bindings.py <dir-of-containers> [--summary|--json]
python3 tools/fssm_bindings.py --selftest          # synthetic, offline
```
