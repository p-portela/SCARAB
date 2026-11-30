# Shader warm-up — the first boot pays, every other boot reads

Status: **implemented and gated** (G15). `scarab_launch` runs the pass before it
maps the title; `scarab_shader_translate` answers from the cache afterwards.

## What it does

1. Reads the title's shader archive (`shaders.rpf`, RPF9) straight from the game
   directory — the records are plaintext, so no key is needed for the shaders
   themselves.
2. Unwraps each record to its FSSM payload (`DXBC` → `DXIL` → `XBCH` → zlib),
   exactly as `extract_shaders.py` does.
3. Asks the seam to translate each distinct program, and records the outcome:
   the blob, or the refusal code that says why not.
4. Writes `scarab-cache/shaders.scache` beside the archive, atomically.
5. Second boot: loads that file, prints one line, does no shader work.

Progress goes to the launcher's console as it runs, and the console is now
guaranteed to exist: `debug_console.h` attaches to the parent's, or allocates
one when the process was started with none (Explorer, a shortcut, a launcher
that does not inherit a console).

```
scarab_launch: shader warm-up: library G:\shaders.rpf
scarab_launch: shader warm-up: cache   G:\scarab-cache\shaders.scache
scarab_launch: warm-up 512/26503 (2%)  translated 0  refused 511  duplicates 1  0.2s
...
scarab_launch: warm-up done in 3.7s: 26503 records, 26503 payloads, 1182 duplicates, 0 unreadable
scarab_launch:   0 translated, 25321 refused -> 25321 cache entries
scarab_launch:   classes: vs 1652 ps 10619 gs 195 cs 2541 ms 8244
scarab_launch:   refused code 10 x25321: refused: RDNA2 -> DXIL is not implemented. …
```

Measured on the archive in hand (411,695,600 bytes, 26,503 records): **7.1 s
cold** for the whole library, and a cache hit on the next boot is ~0.1 s.

**306 of 25,321 distinct programs come out as DXIL containers today**, through the
layer's own chain (unwrap → HLSL → `dxcompiler.dll`). The other 25,015 are refused
by the body emitter, each naming the instruction family and opcode it would need
(`docs/shader-phase1.md`, stage 3). That split is the work list, and it is the
same 306 the Python chain produces — the parity gate (G16) requires the two
emitters to agree byte for byte over all 25,889 containers.

## The cache

One file, keyed by a 128-bit content hash of the FSSM payload, because that is
the only thing the runtime has when the title hands it microcode:

```
0  u32 'SCSH'     4  u32 version (bumped when the entry layout or the translator changes)
8  u32 count     12  u32 table_offset
16 ... blob bytes ...   table_offset: count * 32-byte entries
```

An entry is `{key[16], blob_offset u64, blob_size u32, status, code, stage,
reserved}` — 32 bytes, written as the struct. `status` is translated (blob) or
refused (`code` is `scarab_shader_translate`'s return value, and the diagnostic
text comes from one shared function so a cached refusal reads like a live one).
Blobs come before the table because the pass streams a translation in as it gets
it; the header is patched last and published with one rename.

`shaders.scache.txt` lists `key stage name` per entry — a sidecar for humans, not
part of the format, and its absence costs nothing.

## Why the count is 25,321 and `docs/shader-library.md` says 25,889

Different dedupe basis. `extract_shaders.py` counts distinct (name, container)
pairs; the cache counts distinct *programs*, and 568 records ship byte-identical
FSSM payloads under different outer containers. Verified independently: a Python
pass keyed on `sha256(fssm)` over the same archive yields 25,321 with 1,182
repeats, which is what the C++ walk reports.

## Running it

```
scarab_launch <image.exe>                      # warms <image dir>\shaders.rpf once
scarab_launch <image.exe> --shaders <file>     # a different archive
scarab_launch <image.exe> --no-warmup          # skip (also SCARAB_WARMUP=0)
```

The launcher publishes `SCARAB_SHADER_CACHE` so the bridge DLL opens the same
file. A missing archive, a corrupt cache, a stale version or a full disk each
cost one printed line and a cold boot; the pass can never decide whether the
game runs.

## Deliberately not done here

- **No PSO creation, no `ID3D12PipelineLibrary`.** There are DXIL blobs now, but
  the console pipeline verbs are still refused, so there is no pipeline state to
  warm them into.
- **`D3D12UploadCustomMicrocodeX` is untouched.** Its recovered signature is
  `(MicrocodeVersion, CE/PFP/ME sizes and pointers)` — scheduler microcode, not
  obviously the shader path the docs assumed. Wiring a cache into it before
  knowing which call carries FSSM would be a guess dressed as an implementation.
- **No write-through from the runtime.** The cache is written by the launcher's
  pass only; rewriting a 500 MB file from inside a draw call is not a trade
  worth making.

## Notes for whoever touches the archive reader

- The record's length prefix is `strlen + 1`, but the walk **cannot** rely on it
  alone: for names of 47–56, 64–89 and 96–121 characters that prefix byte is
  itself alphanumeric, so a naive backwards walk swallows it and loses 6,896
  records. The scan therefore reproduces the regex's leftmost-match rule
  (`components/shader-bridge/src/shader_library.cpp`).
- The archive is mapped, never copied: a second resident copy of 411 MB buys
  nothing.
- zlib is vendored (`third_party/zlib`, 1.3.2, unmodified) and linked only into
  the launcher. The bridge DLL does not need it.
