# The shader-local binding manifest — what is verified, and what is not

The translation layer needs a PC equivalent of the console's resource bindings.
On the console those come from the PSO **root signature**, not the shader
(`docs/shader-abi-notes.md`, Q1/Q2), and the shader ABI notes' work item 1 calls
for capturing the per-shader record that follows the code region as the
*shader-local binding manifest*. This note fixes the verified boundaries of that
record. Tool: `tools/fssm_bindings.py` (Python) and
`scarab_shader_binding_manifest()` (the same extraction in `shader_bridge.cpp`).

## Verified tail structure

Measured on the FSSM payloads in hand (the ten console containers under
`artifacts/early_xmas/shader-containers`, all `FSSM` version `0x101`), and
consistent with `docs/fssm-analysis.md`:

```
... code region ends at code_end ...
code_end          trailing s_code_end (0xBF9F0000) padding words
+padding          the binding region          (variable length — NOT decoded)
+4                u32 0xFFFFFFFF              name-record marker
+8                u32 0, u16 0, u16 nameLen   (fixed)
+                 name bytes                  the shader name, e.g. *_Wrapped
```

Measured on the sample:

| field | observation |
|---|---|
| trailing `s_code_end` pad | 4 words on every payload |
| name-record marker | present, dword-aligned, on 10/10 |
| name length field | at marker+10 (u16); the name at marker+12 |
| parsed name | matches the shader's `*_Wrapped` name on 10/10 |
| binding region size | 28 bytes (a trivial PS) to 48 bytes (a matching VS); always a multiple of 4 |

## What is NOT claimed

**The layout inside the binding region is not decoded.** It is a whole number of
dwords and its first words are stable across the sample (`1, 0, 2, 0, 8, …`,
with the VS carrying extra trailing words), but no field meaning is asserted —
there is not enough of the corpus in hand to fit one, and a guessed binding layout
would be worse than none. That decoding is an open item, and it is the reason
`scarab_shader_synthesise_bindings()` still refuses: it would need a decoded
binding region *and* the DXIL blob (which does not exist yet) to bake bindings in.

The extraction above is deliberately narrow: it hands over the bytes and the
name, and refuses a payload whose name marker is missing or misaligned, rather
than inventing structure.

## Reproduce

```
python3 tools/fssm_bindings.py <dir-of-containers> [--summary|--json]
python3 tools/fssm_bindings.py --selftest          # synthetic, offline
```
