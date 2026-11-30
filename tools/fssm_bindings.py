#!/usr/bin/env python3
"""fssm_bindings -- extract the shader-local binding manifest from an FSSM blob.

The translation layer needs a PC equivalent of the console's bindings, and on the
console those come from the PSO root signature, not the shader (see
docs/shader-abi-notes.md). But the FSSM payload also carries a small per-shader
record *after* the code region, and the shader ABI notes (item 1) call for
capturing it as the shader-local binding manifest. This tool extracts it with
boundaries that are verified against real payloads.

What is VERIFIED (measured on every payload in hand, and matching the corpus
write-up in docs/fssm-analysis.md):

  FSSM payload
    ...code region...
    code_end            trailing s_code_end (0xBF9F0000) padding words
    +padding            the binding region  (variable length, NOT decoded here)
    +4                  u32 0xFFFFFFFF      name-record marker
    +4+4                u32 0, u16 0        (fixed)
    +4                  u16 nameLength
    +                   name bytes          (the shader name, e.g. *_Wrapped)

What is NOT verified and is deliberately NOT claimed: the *record layout inside
the binding region*. It is variable length (28 bytes on a trivial PS, 48 on a
matching VS in the sample), it is a whole number of dwords, and its first words
are stable across the sample ([1, 0, 2, 0, 8, ...]) -- but no field meaning is
asserted. This tool hands the bytes over; decoding them is an open item.

    python3 tools/fssm_bindings.py <file.dxbc|bare-fssm>... [--json]
    python3 tools/fssm_bindings.py <dir> --summary
    python3 tools/fssm_bindings.py --selftest

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "components", "shader-bridge"))
import fssm_lib  # noqa: E402

S_CODE_END = 0xBF9F0000
S_ENDPGM = 0xBF810000
NAME_MARKER = 0xFFFFFFFF
DEAD = 0xDEADBEEFDEADBEEF  # "unset" sentinel in the FSSM header slots


class FormatError(ValueError):
    pass


def code_bytes(payload):
    """The RDNA2 code span of an FSSM payload: (code, code_off, code_end).

    The span runs from code_off + 0x10 (past the sub-header) to code_end. The
    code_end field is unset (0xDEADBEEFDEADBEEF) on a minority of payloads, where
    the real end is code_off + code_size -- the invariant docs/fssm-analysis.md
    records as holding in 99.9% of the corpus, so derive it rather than refuse.
    """
    code_off = struct.unpack_from("<Q", payload, 0xC0)[0]
    code_size = struct.unpack_from("<Q", payload, 0xC8)[0]
    code_end = struct.unpack_from("<Q", payload, 0xE8)[0]
    if code_end == DEAD or code_end > len(payload) or code_end < code_off + 0x10:
        code_end = code_off + code_size
    if code_off < 0x10 or (code_off & 7) != 0:
        raise FormatError("code_off not 8-aligned/past the header: 0x%x" % code_off)
    if code_end > len(payload) or code_end < code_off + 0x10:
        raise FormatError("code_end out of range (0x%x)" % code_end)
    return payload[code_off + 0x10:code_end], code_off, code_end


def parse(payload):
    """FSSM bytes -> the verified structural fields. Raises FormatError."""
    if payload[:4] != b"FSSM":
        raise FormatError("not an FSSM payload: %r" % payload[:4])
    version = struct.unpack_from("<I", payload, 4)[0]
    code_size = struct.unpack_from("<Q", payload, 0xC8)[0]
    code, code_off, code_end = code_bytes(payload)

    sub_header = payload[code_off:code_off + 0x10]
    tail = payload[code_end:]
    pad_words = 0
    while (pad_words * 4 + 4) <= len(tail) and \
            struct.unpack_from("<I", tail, pad_words * 4)[0] == S_CODE_END:
        pad_words += 1
    body = tail[pad_words * 4:]

    marker = body.find(struct.pack("<I", NAME_MARKER))
    if marker < 0:
        raise FormatError("no name-record marker (0xFFFFFFFF) after the code region")
    if marker % 4 != 0:
        raise FormatError("name-record marker is not dword-aligned")
    name_len = struct.unpack_from("<H", body, marker + 10)[0]
    name = body[marker + 12:marker + 12 + name_len].decode("latin1", "replace")
    binding = body[:marker]

    words = struct.unpack("<%dI" % (len(code) // 4), code[:len(code) // 4 * 4])
    return {
        "fssmVersion": version,
        "codeOff": code_off, "codeSize": code_size, "codeEnd": code_end,
        "codeWords": len(words),
        "subHeader": sub_header.hex(),
        "endpgm": words.count(S_ENDPGM),
        "codeEndPad": pad_words,
        "bindingBytes": len(binding),
        "bindingWords": [hex(w) for w in struct.unpack("<%dI" % (len(binding) // 4),
                                                       binding[:len(binding) // 4 * 4])],
        "name": name,
        "nameLen": name_len,
    }


def load_payload(path_or_bytes):
    """The FSSM payload of a container, given its path or its bytes."""
    b = (path_or_bytes if isinstance(path_or_bytes, (bytes, bytearray))
         else open(path_or_bytes, "rb").read())
    if b[:4] == b"FSSM":
        return b
    return fssm_lib.fssm_from_dxbc(b)


def dump(path):
    return {"file": path, **parse(load_payload(path))}


def selftest():
    """Build a synthetic FSSM by hand and check the extraction boundaries."""
    code_off = 0x100
    code = struct.pack("<II", S_ENDPGM, 0xBF9F0000)
    binding = struct.pack("<II", 1, 0)
    name = b"PS_Test_deadbeef_Wrapped"
    tail = struct.pack("<I", S_CODE_END) + binding + \
        struct.pack("<IIHH", NAME_MARKER, 0, 0, len(name)) + name
    size = code_off + 0x10 + len(code) + len(tail)
    p = bytearray(size)
    p[0:4] = b"FSSM"
    struct.pack_into("<I", p, 4, 0x101)
    struct.pack_into("<Q", p, 0xC0, code_off)
    struct.pack_into("<Q", p, 0xC8, 0x10 + len(code))
    struct.pack_into("<Q", p, 0xE8, code_off + 0x10 + len(code))
    p[code_off + 0x10:code_off + 0x10 + len(code)] = code
    p[code_off + 0x10 + len(code):] = tail
    r = parse(bytes(p))
    assert r["fssmVersion"] == 0x101, r
    assert r["codeWords"] == 2 and r["endpgm"] == 1, r
    assert r["codeEndPad"] == 1, r
    assert r["bindingBytes"] == 8, r
    assert r["name"] == name.decode(), r
    # a payload with no marker must be refused
    bad = bytearray(p)
    struct.pack_into("<I", bad, code_off + 0x10 + len(code) + 4 + len(binding), 0x1234)
    try:
        parse(bytes(bad))
    except FormatError:
        pass
    else:
        raise AssertionError("missing marker was not refused")
    print("fssm_bindings selftest: ok")
    return 0


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    flags = {a for a in argv if a.startswith("--")}
    if "--selftest" in flags:
        return selftest()
    files = []
    for a in args:
        if os.path.isdir(a):
            for dirpath, _dirs, names in os.walk(a):
                files += [os.path.join(dirpath, f) for f in sorted(names)
                          if f.endswith((".dxbc", ".fssm"))]
        else:
            files.append(a)
    if not files:
        print(__doc__, file=sys.stderr)
        return 2
    rows, bad = [], 0
    for f in files:
        try:
            rows.append(dump(f))
        except (FormatError, OSError, ValueError) as ex:
            bad += 1
            if "--summary" not in flags:
                print("FAIL %s: %s" % (f, ex))
    if "--json" in flags:
        print(json.dumps(rows, indent=2))
    elif "--summary" in flags:
        lens = sorted(r["bindingBytes"] for r in rows)
        names_ok = sum(1 for r in rows if r["name"].endswith("_Wrapped"))
        print("payloads            : %d (%d refused)" % (len(rows), bad))
        if rows:
            print("name record present : %d/%d" % (names_ok, len(rows)))
            print("binding bytes       : min %d median %d max %d"
                  % (lens[0], lens[len(lens) // 2], lens[-1]))
            print("binding bytes %%4==0 : %s"
                  % all(r["bindingBytes"] % 4 == 0 for r in rows))
            print("code_end pad words  : %s"
                  % sorted({r["codeEndPad"] for r in rows}))
    else:
        for r in rows:
            print("%-40s ver=0x%x code=%dw pad=%d bind=%dB %s"
                  % (os.path.basename(r["file"])[:40], r["fssmVersion"], r["codeWords"],
                     r["codeEndPad"], r["bindingBytes"], r["name"]))
            print("      binding words: %s" % " ".join(r["bindingWords"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
