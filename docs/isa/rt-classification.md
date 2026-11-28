# Ray tracing in the corpus — how much is actually there, and is it translatable

ROADMAP section 3 carries a **high** risk: *"XDXR ray-tracing shaders may use
console-only intrinsics with no DXIL equivalent — could make 1,017 shaders
untranslatable as-is."* This note measures that claim instead of repeating it.
Tool: `tools/rt_classify.py`. Measured on the full supplied corpus (25,321
extracted RDNA2 streams).

## 1. The ray surface is exactly two instructions

The RDNA2 ray surface is two MIMG-family ops, named by the console compiler's own
ISA strings (`docs/isa/xbsc-isa-mnemonics.txt`):

| opcode | mnemonic |
|---|---|
| `0xE6` | `image_bvh_intersect_ray` |
| `0xE7` | `image_bvh64_intersect_ray` |

There is no separate ray register file and no ray message id — ray traversal is a
BVH-descriptor image op, with the hit/stack state carried in ordinary SGPR/VGPR/LDS.
So "does this shader ray-trace" is exactly "does it contain one of those two ops".

Detection is two independent scans that must agree: the length-aware walk
(`rdna2_classify.walk`) and a flat 4-byte-aligned scan of every word. The flat scan
does not depend on the instruction-length model, so it cannot hide a misaligned
instruction — **across the whole corpus the two agree on every stream (0
disagreements).**

## 2. A hit is not always a ray instruction

The opcode bits alone are not proof. An MIMG word with family bits `0x3C` and
opcode `0xE6/0xE7` can occur by coincidence (a literal constant, or a misdecoded
word). The discriminator is the **sampler field**: a ray query does not sample, so
a real `image_bvh*_intersect_ray` carries sampler 0, and the vendor decoder's own
field check rejects a sampler above 104 outright. Applying it:

| measure | count |
|---|---|
| streams scanned | 25,321 |
| streams using ray ISA (sampler 0) | **64 (0.25%)** |
| ray instructions | 716 |
| opcode matches with sampler ≠ 0 (coincidental) | 8, across 8 files |
| walk/raw disagreements | 0 |

The 8 coincidental matches are all graphics shaders (a mesh/vertex transform, a
mirror-reflection PS, a textured-decal PS, a UI matrix shader) that contain no ray
work at all — the discriminating field separates them cleanly from the 64 real
ones, which are all compute and all named for ray work
(`CS_RTShadowTrace32*`, `CS_TraceShadowRays_*`, `CS_Raytrace*`, `CS_GatherVBuffer*`,
`CS_IrradianceCache*`, `CS_ScreenProbes_TraceRays*`, `CS_PPR_Raytrace*`,
`CS_RTDistantShadow*`). The heaviest users carry 24–72 ray queries each
(`CS_RTShadowTrace32TemporalHQ_*_Tiled`, x72).

## 3. Verdict

**The "1,017 untranslatable RT shaders" risk does not survive measurement.** Two
independent facts refute it:

1. **Count.** The number of shaders that actually contain ray ISA is **64**, not
   1,017 — 0.25% of the corpus. The ~1,000 shaders with "Raytracing" in their name
   are overwhelmingly ordinary compute (V-buffer gather, resolve, binning, shadow
   masks) and contain no ray instruction at all. The name was never the measure.
2. **Intrinsics.** The only ray instructions are `image_bvh_intersect_ray` and
   `image_bvh64_intersect_ray`, and the upstream recompiler already classifies
   both as a **ray query** (`RdnaImageOpDecoder.cpp`: `rayQuery = rayQuery64 ||
   opcode == ImageBvhIntersectRay`). They are the standard RDNA2 ray-query ops, the
   same ones a PC RDNA2 GPU uses to run a DXR ray query — **not** a console-only
   intrinsic with no DXIL equivalent.

**What remains — and it is a real, smaller risk — is semantic, not structural:**
whether the D3D12/DXR *ray-query* model covers the console's use of these ops. The
64-bit variant (`image_bvh64_intersect_ray`, used by the V-buffer/irradiance-cache
gather shaders) and the intersection-stack handling around the op have to be
matched to a DXR ray query, and that is work in the recompiler's ray path, not a
missing opcode. That belongs in ROADMAP phase 2 alongside mesh coverage; it is no
longer a phase-ordering risk that can invalidate the plan.

## 4. Reproduce

```
python3 tools/rt_classify.py <dir-of-rdna2-streams>     # per-file + aggregate
python3 tools/rt_classify.py --selftest                 # synthetic, offline
```

The per-file output names every ray-using shader and its query count; the summary
prints the confirmed count, the coincidental count, and the walk/raw disagreement
count, so each number in this note is one command away from being re-checked.
