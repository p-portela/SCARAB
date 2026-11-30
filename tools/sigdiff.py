#!/usr/bin/env python3
"""sigdiff -- the shader interface oracle.

Given two shader containers, compare the parts that describe the shader's
*interface* and nothing else: ISG1/OSG1 (the D3D12 input/output signatures),
SFI0 (shader feature flags) and PSV0 (pipeline-state validation). Those parts
are standard Microsoft format in both a console shader and a DXC-produced PC
shader -- the same container, per docs/ROADMAP.md section 0 -- so they are the
one thing that can be compared without a GPU or the console microcode.

This is the tool ROADMAP section 5 calls the highest-value item: it turns "our
translation of shader X has the right interface" into a command whose answer is
a number, not a claim.

    tools/sigdiff.py a.dxbc b.dxbc          # exit 0 if the interfaces match
    tools/sigdiff.py a.dxbc b.dxbc --json   # machine-readable report
    tools/sigdiff.py a.dxbc --dump          # print one container's interface
    tools/sigdiff.py --selftest             # exercise the diff logic offline

Exit codes: 0 interfaces match, 1 they differ, 2 usage/parse error.

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import json
import struct
import sys

# D3D12 signature chunk: a 8-byte header (element count, offset-to-first=8)
# then `count` 32-byte elements, then the semantic-name strings. Verified
# against the ten real console containers in artifacts/early_xmas -- the names
# come out as SV_VertexID / SV_Position / TEXCOORD / SV_Target, which is the
# check that the field map is right.
_SIG_HEADER = 8
_SIG_ELEM = 32
SIG_CHUNKS = ("ISG1", "OSG1")
# The other parts that carry interface/feature information worth diffing.
OTHER_CHUNKS = ("SFI0", "PSV0")

# D3D_NAME (system-value semantics), for --dump readability only.
_SYSTEM_VALUES = {
    0: "UNDEFINED", 1: "POSITION", 2: "CLIP_DISTANCE", 3: "CULL_DISTANCE",
    4: "RENDER_TARGET_ARRAY_INDEX", 5: "VIEWPORT_ARRAY_INDEX", 6: "VERTEX_ID",
    7: "PRIMITIVE_ID", 8: "INSTANCE_ID", 9: "IS_FRONT_FACE",
    10: "SAMPLE_INDEX", 64: "TARGET", 65: "DEPTH", 66: "COVERAGE",
    67: "DEPTH_GREATER_EQUAL", 68: "DEPTH_LESS_EQUAL", 69: "STENCIL",
}
# D3D_REGISTER_COMPONENT_TYPE (d3dcommon.h): 4 uint16, 5 sint16, 6 float16,
# 7 uint64, 8 sint64, 9 float64. The console library uses float16 in 10,036
# containers -- refusing it was the single largest refusal in the corpus.
_COMPONENT_TYPES = {0: "unknown", 1: "uint32", 2: "sint32", 3: "float32",
                    4: "uint16", 5: "sint16", 6: "float16",
                    7: "uint64", 8: "sint64", 9: "float64"}


class ContainerError(ValueError):
    pass


def dxbc_chunks(b):
    """dict fourcc -> (body_offset, size) for a DXBC-shaped container."""
    if len(b) < 32 or b[:4] != b"DXBC":
        raise ContainerError("not a DXBC-shaped container")
    n = struct.unpack_from("<I", b, 28)[0]
    if 32 + 4 * n > len(b):
        raise ContainerError("chunk table runs past the container")
    offs = struct.unpack_from("<%dI" % n, b, 32)
    out = {}
    for o in offs:
        if o + 8 > len(b):
            continue
        fourcc = b[o:o + 4]
        sz = struct.unpack_from("<I", b, o + 4)[0]
        if o + 8 + sz > len(b):
            continue
        out[fourcc] = (o + 8, sz)
    return out


def parse_signature(body):
    """(count, [element-dict, ...]) for an ISG1/OSG1 chunk body."""
    if len(body) < _SIG_HEADER:
        raise ContainerError("signature chunk shorter than its header")
    count = struct.unpack_from("<I", body, 0)[0]
    if _SIG_HEADER + count * _SIG_ELEM > len(body):
        raise ContainerError("signature element table runs past the chunk")
    elems = []
    for e in range(count):
        base = _SIG_HEADER + e * _SIG_ELEM
        _u0, noff, sidx, sv, ct, reg = struct.unpack_from("<6I", body, base)
        mask, rw, stream, _pad = struct.unpack_from("<4B", body, base + 24)
        name = ""
        if 0 <= noff < len(body):
            end = body.find(b"\0", noff)
            if end < 0:
                end = len(body)
            name = body[noff:end].decode("latin1", "replace")
        elems.append({
            "semantic": name,
            "semantic_index": sidx,
            "system_value_type": sv,
            "system_value": _SYSTEM_VALUES.get(sv, "sv%d" % sv),
            "component_type": ct,
            "component": _COMPONENT_TYPES.get(ct, "ct%d" % ct),
            "register": reg,
            "mask": mask,
            "rw_mask": rw,
            "stream": stream,
        })
    return count, elems


def parse_sfi0(body):
    """SFI0 is a flag word (QWave, etc.) plus a reserved word."""
    if len(body) < 4:
        return {"flags": None, "size": len(body)}
    flags = struct.unpack_from("<I", body, 0)[0]
    return {"flags": flags, "size": len(body)}


def parse_container(path_or_bytes):
    """Return {'path'|'bytes', 'chunks': [...], 'sigs': {...}, 'sfi0': {...},
    'psv0': {'size': n, 'sha': h}} for a DXBC container."""
    if isinstance(path_or_bytes, (bytes, bytearray)):
        b = bytes(path_or_bytes)
        label = "<bytes>"
    else:
        with open(path_or_bytes, "rb") as fh:
            b = fh.read()
        label = path_or_bytes
    ch = dxbc_chunks(b)
    out = {"source": label, "chunks": sorted(c.decode("latin1") for c in ch),
           "sigs": {}, "sfi0": None, "psv0": None}
    for name in SIG_CHUNKS:
        key = name.encode()
        if key in ch:
            off, sz = ch[key]
            count, elems = parse_signature(b[off:off + sz])
            out["sigs"][name] = {"count": count, "elements": elems}
    if b"SFI0" in ch:
        off, sz = ch[b"SFI0"]
        out["sfi0"] = parse_sfi0(b[off:off + sz])
    if b"PSV0" in ch:
        off, sz = ch[b"PSV0"]
        import hashlib
        out["psv0"] = {"size": sz,
                       "sha": hashlib.sha256(b[off:off + sz]).hexdigest()[:16]}
    return out


# --- diff ------------------------------------------------------------------
def _elem_key(e, use_semantic_index=True):
    return (e["semantic"].lower(), e["semantic_index"] if use_semantic_index else 0,
            e["system_value_type"], e["component_type"], e["register"], e["mask"])


def diff_signature(a, b):
    """Compare two parsed signature chunks. Returns a report dict.

    `sequence` is a positional comparison (order matters -- register assignment
    is positional in practice). `as_set` compares the multiset of element keys,
    which is the right question when only ordering differs.
    """
    rep = {"count_a": a["count"], "count_b": b["count"],
           "count_match": a["count"] == b["count"],
           "sequence_match": True, "set_match": True,
           "per_element": [], "missing_in_b": [], "extra_in_b": []}
    ea, eb = a["elements"], b["elements"]
    if len(ea) != len(eb):
        rep["sequence_match"] = False
    for i in range(max(len(ea), len(eb))):
        x = ea[i] if i < len(ea) else None
        y = eb[i] if i < len(eb) else None
        if x is None:
            rep["extra_in_b"].append(y)
            rep["sequence_match"] = False
            continue
        if y is None:
            rep["missing_in_b"].append(x)
            rep["sequence_match"] = False
            continue
        same = _elem_key(x) == _elem_key(y)
        if not same:
            rep["sequence_match"] = False
        rep["per_element"].append({"index": i, "match": same, "a": x, "b": y})
    from collections import Counter
    ca = Counter(_elem_key(e) for e in ea)
    cb = Counter(_elem_key(e) for e in eb)
    rep["set_match"] = ca == cb
    return rep


def diff_containers(a, b):
    """Full interface diff of two parsed containers."""
    rep = {"source_a": a["source"], "source_b": b["source"],
           "chunks_a": a["chunks"], "chunks_b": b["chunks"],
           "signatures": {}, "sfi0": None, "psv0": None, "interface_match": True}
    for name in SIG_CHUNKS:
        sa, sb = a["sigs"].get(name), b["sigs"].get(name)
        if sa is None and sb is None:
            continue
        if sa is None or sb is None:
            rep["signatures"][name] = {"present": False, "match": False,
                                       "note": "present in only one container"}
            rep["interface_match"] = False
            continue
        d = diff_signature(sa, sb)
        d["present"] = True
        d["match"] = d["sequence_match"] and d["count_match"]
        rep["signatures"][name] = d
        if not d["match"]:
            rep["interface_match"] = False
    if a["sfi0"] or b["sfi0"]:
        fa = (a["sfi0"] or {}).get("flags")
        fb = (b["sfi0"] or {}).get("flags")
        rep["sfi0"] = {"a": a["sfi0"], "b": b["sfi0"], "match": fa == fb}
        if fa != fb:
            # SFI0 differences are a feature-encoding signal, not necessarily a
            # failure of the interface, so they do not flip interface_match.
            pass
    if a["psv0"] or b["psv0"]:
        same = (a["psv0"] or {}).get("sha") == (b["psv0"] or {}).get("sha")
        rep["psv0"] = {"a": a["psv0"], "b": b["psv0"], "match": same}
    return rep


def format_report(rep):
    lines = []
    A, B = rep["source_a"], rep["source_b"]
    lines.append("interface diff: %s  vs  %s" % (A, B))
    verdict = "MATCH" if rep["interface_match"] else "DIFFER"
    lines.append("verdict: %s" % verdict)
    for name, d in sorted(rep["signatures"].items()):
        if not d.get("present"):
            lines.append("  %s: MISSING in one container" % name)
            continue
        lines.append("  %s: %s (%d vs %d elements)"
                     % (name, "match" if d["match"] else "DIFFER",
                        d["count_a"], d["count_b"]))
        for pe in d["per_element"]:
            if pe["match"]:
                continue
            x, y = pe["a"], pe["b"]
            lines.append("    [%d] a=%s(%d) sys=%s ct=%s reg=%d mask=0x%02x"
                         % (pe["index"], x["semantic"], x["semantic_index"],
                            x["system_value"], x["component"], x["register"], x["mask"]))
            lines.append("        b=%s(%d) sys=%s ct=%s reg=%d mask=0x%02x"
                         % (y["semantic"], y["semantic_index"],
                            y["system_value"], y["component"], y["register"], y["mask"]))
        if not d["sequence_match"] and d["set_match"]:
            lines.append("    (same elements, different order)")
        for x in d.get("missing_in_b", []):
            lines.append("    -only in A: %s" % x["semantic"])
        for y in d.get("extra_in_b", []):
            lines.append("    +only in B: %s" % y["semantic"])
    if rep.get("sfi0"):
        s = rep["sfi0"]
        lines.append("  SFI0: %s (a=%s b=%s)"
                     % ("match" if s["match"] else "differs",
                        (s["a"] or {}).get("flags"), (s["b"] or {}).get("flags")))
    if rep.get("psv0"):
        s = rep["psv0"]
        lines.append("  PSV0: %s (a=%s b=%s)"
                     % ("match" if s["match"] else "differs",
                        s["a"], s["b"]))
    return "\n".join(lines)


def dump(c):
    lines = ["container %s" % c["source"], "  chunks: %s" % " ".join(c["chunks"])]
    for name, sig in sorted(c["sigs"].items()):
        lines.append("  %s (%d):" % (name, sig["count"]))
        for e in sig["elements"]:
            lines.append("    %-16s idx=%d sys=%-20s %-8s reg=%d mask=0x%02x"
                         % (e["semantic"], e["semantic_index"], e["system_value"],
                            e["component"], e["register"], e["mask"]))
    if c["sfi0"]:
        lines.append("  SFI0 flags=0x%08x" % (c["sfi0"]["flags"] or 0))
    if c["psv0"]:
        lines.append("  PSV0 size=%d sha=%s" % (c["psv0"]["size"], c["psv0"]["sha"]))
    return "\n".join(lines)


# --- self-test -------------------------------------------------------------
def _synth(entries, sfi=0):
    """Build a minimal DXBC container with an ISG1 signature from `entries`
    (list of (name, sidx, sysval, comptype, reg, mask))."""
    names = b""
    elems = b""
    for (name, sidx, sv, ct, reg, mask) in entries:
        noff = _SIG_HEADER + len(entries) * _SIG_ELEM + len(names)
        elems += struct.pack("<6I", 0, noff, sidx, sv, ct, reg)
        elems += struct.pack("<4B", mask, 0, 0, 0) + struct.pack("<I", 0)
        names += name.encode() + b"\0"
    body = struct.pack("<II", len(entries), _SIG_HEADER) + elems + names
    sfi = struct.pack("<II", sfi, 0)
    parts = [(b"SFI0", sfi), (b"ISG1", body)]
    hdr_table = b""
    payload = b""
    off = 32 + 4 * len(parts)
    blobs = []
    for fourcc, data in parts:
        blobs.append((fourcc, data))
        hdr_table += struct.pack("<I", off)
        off += 8 + len(data)
    out = b"DXBC" + b"\0" * 16 + struct.pack("<I", 1) + struct.pack("<I", 0) + \
        struct.pack("<I", len(parts)) + hdr_table
    for fourcc, data in blobs:
        out += fourcc + struct.pack("<I", len(data)) + data
    out = out[:24] + struct.pack("<I", len(out)) + out[28:]
    return out


def selftest():
    e = [("SV_VertexID", 0, 6, 1, 0, 0x01)]
    a = _synth(e, sfi=1)
    b = _synth(e, sfi=1)
    ra = parse_container(a)
    rb = parse_container(b)
    d = diff_containers(ra, rb)
    assert d["interface_match"], "identical containers must match"
    assert ra["sigs"]["ISG1"]["elements"][0]["semantic"] == "SV_VertexID"
    # a changed mask must be caught
    c = _synth([("SV_VertexID", 0, 6, 1, 0, 0x03)], sfi=1)
    d2 = diff_containers(ra, parse_container(c))
    assert not d2["interface_match"], "changed mask must differ"
    # an added output must be caught
    d3 = diff_containers(parse_container(_synth(e)),
                         parse_container(_synth(e + [("TEXCOORD", 0, 0, 3, 1, 0x04)])))
    assert not d3["interface_match"], "added element must differ"
    print("sigdiff selftest: ok")
    return 0


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    flags = {a for a in argv if a.startswith("--")}
    if "--selftest" in flags:
        return selftest()
    if "--dump" in flags:
        if len(args) != 1:
            print("usage: sigdiff.py <container> --dump", file=sys.stderr)
            return 2
        try:
            print(dump(parse_container(args[0])))
        except (ContainerError, OSError) as ex:
            print("error: %s" % ex, file=sys.stderr)
            return 2
        return 0
    if len(args) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        ra, rb = parse_container(args[0]), parse_container(args[1])
    except (ContainerError, OSError) as ex:
        print("error: %s" % ex, file=sys.stderr)
        return 2
    rep = diff_containers(ra, rb)
    if "--json" in flags:
        print(json.dumps(rep, indent=2))
    else:
        print(format_report(rep))
    return 0 if rep["interface_match"] else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
