#!/usr/bin/env python3
"""FSSM extraction helper: .dxbc container -> DXIL chunk -> XBCH -> zlib -> FSSM.

Stdlib only. Verified against the target title (Scarlett) shaders extracted from shaders.rpf.

Outer container (file): DXBC magic, chunk table at 0x1C (count) / 0x20 (offsets).
Chunks seen: SFI0;ISG1;OSG1;PSV0;HASH;DXIL;PRIV

DXIL chunk body (a second-level DXIL container):
  0x00 u32 0x00010066            (marker)
  0x04 u32 0x61                  (0x61 = 97; header-size-ish)
  0x08 'DXIL'                    (container fourcc)
  0x0C u32 0x106                 (version)
  0x10 u32 containerSize         (== chunk body size - 12)
  0x14 u32 partCount
  0x18 ...                       (part table / XDAT ...)
  ...  'XDAT'  data tables
  ...  'XBCH'  compressed shader (this module extracts this)
  ...  'DXIL' / 'NOBC' trailing container

Every read below is bounds-checked and raises ValueError on a container that
cannot be read, because these blobs come from a game file: a truncated one is a
normal event, not a bug in the caller.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import struct, zlib

# Deflate expands at most ~1032:1. A shader that claims more than this is not a
# shader, and decompressing it would cost gigabytes before anything noticed.
MAX_UNCOMPRESSED = 64 << 20


def dxbc_chunks(b):
    """dict fourcc -> (data_offset, size) for the outer DXBC container."""
    if len(b) < 32 or b[:4] != b"DXBC":
        raise ValueError("not DXBC (header is %d bytes, magic %r)" % (len(b), b[:4]))
    n = struct.unpack_from("<I", b, 28)[0]
    # Each chunk costs 4 bytes of offset table, so a count that cannot fit the
    # file is a corrupt header, not a container to walk.
    if n == 0 or 32 + n * 4 > len(b):
        raise ValueError("DXBC chunk count %d does not fit %d bytes" % (n, len(b)))
    offs = struct.unpack_from("<%dI" % n, b, 32)
    out = {}
    for o in offs:
        if o + 8 > len(b):
            raise ValueError("DXBC chunk offset %d is past the end (%d)" % (o, len(b)))
        fourcc = b[o:o + 4]
        sz = struct.unpack_from("<I", b, o + 4)[0]
        if o + 8 + sz > len(b):
            raise ValueError("DXBC chunk %r size %d runs past the end" % (fourcc, sz))
        if fourcc in out:
            # Keyed by fourcc, so a duplicate would be kept silently as the last
            # one and the caller would parse a chunk it did not ask for.
            raise ValueError("duplicate DXBC chunk %r" % (fourcc,))
        out[fourcc] = (o + 8, sz)
    return out


def dxil_body(b):
    chunks = dxbc_chunks(b)
    if b"DXIL" not in chunks:
        raise ValueError("no DXIL chunk (have %r)" % (sorted(chunks),))
    off, sz = chunks[b"DXIL"]
    return b[off:off + sz]


def xbch_header(b):
    body = dxil_body(b)
    i = body.find(b"XBCH")
    if i < 0 or i + 24 > len(body):
        raise ValueError("no XBCH section")
    ver, csize, z0, usize, z1 = struct.unpack_from("<5I", body, i + 4)
    return dict(off=i, version=ver, compressedSize=csize, z0=z0,
                uncompressedSize=usize, z1=z1)


def fssm_from_dxbc(b):
    """Full chain: .dxbc bytes -> decompressed FSSM bytes."""
    body = dxil_body(b)
    i = body.find(b"XBCH")
    if i < 0:
        raise ValueError("no XBCH section")
    ver, csize, z0, usize, z1 = struct.unpack_from("<5I", body, i + 4)
    z = body[i + 24:i + 24 + csize]
    if len(z) != csize:
        raise ValueError("XBCH compressed size %d runs past the chunk" % csize)
    # The declared uncompressed size is the ceiling when it looks sane; otherwise
    # the hard cap still applies, so a bad field cannot unbound the allocation.
    cap = usize if 0 < usize <= MAX_UNCOMPRESSED else MAX_UNCOMPRESSED
    d = zlib.decompressobj()
    out = d.decompress(z, cap + 64)
    if d.unconsumed_tail:
        raise ValueError("XBCH expands past its declared %d bytes" % cap)
    out += d.flush()
    if usize and len(out) != usize:
        raise ValueError("XBCH declared %d bytes, produced %d" % (usize, len(out)))
    # raise, not assert: -O strips asserts and this check must survive.
    if out[:4] != b"FSSM":
        raise ValueError("XBCH did not decompress to FSSM: %r" % (out[:4],))
    return out


if __name__ == "__main__":
    import sys
    b = open(sys.argv[1], "rb").read()
    print("xbch header:", xbch_header(b))
    f = fssm_from_dxbc(b)
    print("fssm len:", len(f), "magic:", f[:4],
          "version: 0x%x" % struct.unpack_from("<I", f, 4)[0])
