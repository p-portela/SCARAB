#!/usr/bin/env python3
"""shader_cache_build -- fill the runtime's shader cache offline.

The launcher warms the cache at boot, but it can only cache what the C++ seam can
translate, and the seam has no translator yet. This tool runs the *proven* chain
(tools/hlsl_emit.py -> the vendor DXC through gate G6's binary) over an extracted
shader library and writes exactly the file the runtime reads:

    components/shader-bridge/include/shader_cache.h   (the layout)
    components/shader-bridge/src/shader_cache.cpp     (the reader this must match)

So the cache becomes the shipped artifact: build it here, drop it beside the
layer, and a first boot loads it instead of translating nothing.

    tools/shader_cache_build.py <shaders-dir> <out.scache> [--limit N]
    tools/shader_cache_build.py --verify <cache>
    tools/shader_cache_build.py --selftest

Environment, when compiling (same variables as tools/phase1_close.py):

    SCARAB_WINE      wine binary        (default: `wine` on PATH, else ~/opt/wine/bin/wine)
    SCARAB_DXC_TEST  dxc_emit_test.exe  (default: build/components/shader-bridge/)
    SCARAB_DXC_DLL   dxcompiler.dll     (default: artifacts/vendor/x64_dx12/)
    WINEPREFIX       wine prefix        (default: ~/.wine-scarab)

An entry is written for every distinct program: a DXIL container when the whole
chain closes, or a refusal code when it does not (12 = the IR -> HLSL emitter
does not model an instruction here, 13 = the compiler produced nothing). Stdlib
only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import glob
import os
import struct
import sys
import time
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))

import fssm_bindings  # noqa: E402
import fssm_lib  # noqa: E402
import hlsl_emit  # noqa: E402
import phase1_close  # noqa: E402
import sigdiff  # noqa: E402

MAGIC = b"SCSH"
VERSION = 1                  # must equal kCacheVersion in shader_cache.cpp
HEADER = struct.Struct("<4sIII")
ENTRY = struct.Struct("<16sQIBBBB")   # key, blob_offset, blob_size, status, code, stage, pad

UNCACHED, TRANSLATED, REFUSED = 0, 1, 2
CODE_EMITTER = 12            # the emitter refused the body (docs/shader-phase1.md)
CODE_COMPILER = 13           # DXC produced no container
CODE_NOT_FSSM = 2            # mirrors scarab_shader_unwrap's failure

# XtlShaderStage, in the header's order: UNKNOWN, VS, PS, GS, HS, DS, CS, MS, AS, RAY
STAGES = {"VS": 1, "PS": 2, "GS": 3, "HS": 4, "DS": 5, "CS": 6,
          "MS": 7, "MSNC": 7, "MSR": 7, "APS": 8, "AMS": 8, "AMSNC": 8}
STAGE_NAMES = {0: "unknown", 1: "vs", 2: "ps", 3: "gs", 4: "hs", 5: "ds",
               6: "cs", 7: "ms", 8: "as", 9: "ray"}

assert ENTRY.size == 32, ENTRY.size
assert HEADER.size == 16, HEADER.size

M64 = (1 << 64) - 1


def key_of(payload):
    """scarab_shader_key() from shader_cache.cpp, bit for bit. Two FNV-1a passes
    with different seeds, the length mixed in, little-endian out."""
    a = 0xCBF29CE484222325
    b = 0x84222325CBF29CE4 ^ (len(payload) & M64)
    # The C++ walks the bytes as uint8_t; Python's iteration is the same order.
    for i, ch in enumerate(payload):
        a = ((a ^ ch) * 0x100000001B3) & M64
        b = ((b ^ ((ch + i) & 0xFF)) * 0x100000001B3) & M64
    a ^= (len(payload) * 0x9E3779B97F4A7C15) & M64
    return struct.pack("<QQ", a, b)


def stage_of(name):
    return STAGES.get(name.split("_")[0], 0)


def classify(path):
    """(payload, key, stage, name, refusal_code, hlsl) for one container file."""
    raw = open(path, "rb").read()
    try:
        payload = fssm_lib.fssm_from_dxbc(raw)
    except ValueError:
        return None, None, 0, os.path.basename(path), CODE_NOT_FSSM, None
    try:
        name = fssm_bindings.parse(payload)["name"]
    except fssm_bindings.FormatError:
        name = os.path.basename(path)
    return payload, key_of(payload), stage_of(name), name, None, None


def build(shaders_dir, out_path, limit=None):
    files = sorted(glob.glob(os.path.join(shaders_dir, "**", "*.dxbc"), recursive=True))
    if limit:
        files = files[:limit]
    if not files:
        print("no containers under %s" % shaders_dir, file=sys.stderr)
        return 2
    tc = phase1_close.toolchain()

    seen = {}
    order = []
    counts = Counter()
    reasons = Counter()
    started = time.time()

    for n, path in enumerate(files, 1):
        payload, key, stage, name, code, _ = classify(path)
        if payload is None:
            counts["not an FSSM container"] += 1
            continue
        if key in seen:
            counts["repeat"] += 1
            continue

        blob = None
        if tc is None:
            code = CODE_COMPILER
            reasons["no wine + dxc toolchain"] += 1
        else:
            try:
                hlsl = hlsl_emit.emit(path, check=True)
            except (hlsl_emit.EmitterError, sigdiff.ContainerError,
                    fssm_bindings.FormatError) as ex:
                code = CODE_EMITTER
                reasons[str(ex).split("(")[0].strip()[:56]] += 1
                hlsl = None
            if hlsl is not None and hlsl_emit.WITHHELD in hlsl:
                code = CODE_EMITTER
                reasons["body: " + hlsl.split(hlsl_emit.WITHHELD, 1)[1]
                        .split("not modelled")[0].strip()[:48]] += 1
                hlsl = None
            if hlsl is not None:
                counts["compiled"] += 1
                blob, log = phase1_close.compile_hlsl(*tc, hlsl)
                if blob is None:
                    code = CODE_COMPILER
                    reasons["DXC produced no container" if "timed out" not in log
                            else "DXC timed out"] += 1

        status = TRANSLATED if blob else REFUSED
        seen[key] = (status, code or CODE_EMITTER, stage, name, blob)
        order.append(key)
        counts["translated" if blob else "refused (code %d)" % (code or CODE_EMITTER)] += 1

        if n % 256 == 0 or n == len(files):
            el = time.time() - started
            print("  %6d/%d  distinct %d  compiled %d  translated %d  refused %d  %.0fs"
                  % (n, len(files), len(order), counts["compiled"],
                     sum(1 for k in order if seen[k][0] == TRANSLATED),
                     sum(1 for k in order if seen[k][0] == REFUSED), el),
                  file=sys.stderr)

    # blobs first, table last, header patched at the end -- the same order the C++
    # writer uses, so one rename publishes a complete file.
    body = bytearray()
    table = bytearray()
    for key in order:
        status, code, stage, name, blob = seen[key]
        offset = HEADER.size + len(body)
        if blob:
            body += blob
        table += ENTRY.pack(key, offset, len(blob or b""), status, code, stage, 0)

    with open(out_path + ".tmp", "wb") as fh:
        fh.write(HEADER.pack(MAGIC, VERSION, len(order), HEADER.size + len(body)))
        fh.write(body)
        fh.write(table)
    os.replace(out_path + ".tmp", out_path)

    with open(out_path + ".txt", "w") as fh:
        for key in order:
            status, code, stage, name, blob = seen[key]
            fh.write("%s %s %s%s\n" % (key.hex(), STAGE_NAMES.get(stage, "unknown"), name,
                                       "" if status == TRANSLATED else "  [refused %d]" % code))

    total = sum(counts.values())
    print("wrote %s: %d entries (%d blobs, %.1f MB) from %d containers in %.0fs"
          % (out_path, len(order),
             sum(1 for k in order if seen[k][0] == TRANSLATED),
             sum(len(seen[k][4] or b"") for k in order) / 1e6, total,
             time.time() - started))
    for k, v in counts.most_common():
        print("  %-26s %d" % (k, v))
    for r, v in reasons.most_common(6):
        print("  stopped on: %-52s %d" % (r, v))
    return 0


def verify(path):
    """Read a cache the way the C++ reader does, independently of the writer."""
    with open(path, "rb") as fh:
        raw = fh.read()
    if len(raw) < HEADER.size:
        print("FAIL: shorter than its header (%d bytes)" % len(raw))
        return 1
    magic, version, count, table = HEADER.unpack_from(raw, 0)
    print("magic %r version %d entries %d table at %d, file %d bytes"
          % (magic, version, count, table, len(raw)))
    if magic != MAGIC or version != VERSION:
        print("FAIL: magic/version is not this build's")
        return 1
    if table < HEADER.size or table + count * ENTRY.size > len(raw):
        print("FAIL: entry table runs past the file")
        return 1
    bad = 0
    statuses = Counter()
    stages = Counter()
    for i in range(count):
        key, off, size, status, code, stage, _ = ENTRY.unpack_from(raw, table + i * ENTRY.size)
        if status not in (TRANSLATED, REFUSED):
            print("FAIL: entry %d has status %d" % (i, status))
            bad += 1
        if off + size > table:
            print("FAIL: entry %d points past the blob region (%d+%d > %d)"
                  % (i, off, size, table))
            bad += 1
        if status == TRANSLATED and size == 0:
            print("FAIL: entry %d is translated with no blob" % i)
            bad += 1
        statuses[status] += 1
        stages[stage] += 1
    dupes = count - len({ENTRY.unpack_from(raw, table + i * ENTRY.size)[0]
                         for i in range(count)})
    print("translated %d, refused %d, duplicate keys %d, malformed %d"
          % (statuses[TRANSLATED], statuses[REFUSED], dupes, bad))
    print("by stage: " + ", ".join("%s %d" % (STAGE_NAMES.get(s, s), n)
                                   for s, n in sorted(stages.items())))
    return 0 if bad == 0 and dupes == 0 else 1


def selftest():
    # The key is the contract with the C++ reader. This pin catches an accidental
    # change here; the cross-language identity itself was checked against a cache
    # the C++ side wrote over the real corpus -- 200/200 keys matched.
    assert key_of(b"") == bytes.fromhex("25232284e49cf2cbe49cf2cb25232284"), key_of(b"").hex()
    assert len(key_of(b"FSSM")) == 16
    assert key_of(b"FSSM") != key_of(b"FSMM")
    assert key_of(b"FSSM") != key_of(b"FSSM\x00")     # length is mixed in
    assert STAGES["MSNC"] == 7 and stage_of("MSNC_Foo_Wrapped") == 7
    assert stage_of("ptfx_Thing") == 0                # not guessed
    assert ENTRY.size == 32 and HEADER.size == 16
    print("shader_cache_build selftest: ok")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    if "--verify" in argv:
        i = argv.index("--verify")
        if i + 1 >= len(argv):
            print(__doc__)
            return 2
        return verify(argv[i + 1])
    args = [a for a in argv if not a.startswith("--")]
    if len(args) < 2:
        print(__doc__)
        return 2
    limit = int(argv[argv.index("--limit") + 1]) if "--limit" in argv else None
    # A sweep over the corpus: a compiler that never returns costs one shader, not
    # the run. phase1_close keeps 600 s for a single deliberate compile.
    os.environ.setdefault("SCARAB_DXC_TIMEOUT", "60")
    return build(args[0], args[1], limit)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
