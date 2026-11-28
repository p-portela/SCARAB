#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
"""xbsc_pdb_symbols.py -- extract named symbols from a Microsoft PDB (MSF 7.0).

The console shader toolchain ships shrink-wrapped DLLs, so historically the repo
could only annotate them by address (see docs/isa/shader-isa-notes.md). Microsoft
also ships the matching PDBs, which turn those address-only annotations into
function/type names.

This reads the PDB directly (MSF 7.0 superblock + stream directory + DBI + the
symbol-record stream) so no Windows tooling, Wine, or llvm-pdbutil is required.
Only the record kinds that carry an inline name are decoded:

    S_PUB32   0x110e   public symbol  (flags, offset, segment, name)
    S_GDATA32 0x110d   global data    (type, offset, segment, name)
    S_LDATA32 0x110c   local data     (type, offset, segment, name)
    S_GPROC32 0x1110   global proc    (name after the frame fields)
    S_LPROC32 0x110f   local proc

Usage:
    python3 tools/xbsc_pdb_symbols.py <x.pdb> [--grep PATTERN] [--kind pub|proc|data|all]
                                       [--csv OUT] [--limit N]
"""

import argparse
import struct
import sys

MSF_MAGIC = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"

S_PUB32 = 0x110E
S_GDATA32 = 0x110D
S_LDATA32 = 0x110C
S_LPROC32 = 0x110F
S_GPROC32 = 0x1110


class PdbError(Exception):
    pass


class Pdb:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        self.block_size, self.num_blocks, self.num_dir_bytes, self.block_map_addr = \
            self._superblock()
        self.dir_blocks = self._directory_blocks()
        self.streams = self._stream_directory()

    def _superblock(self):
        if self.data[:32] != MSF_MAGIC:
            raise PdbError("not an MSF 7.0 PDB (bad superblock magic)")
        bs, _free, nb, nd, _unk, bma = struct.unpack_from("<6I", self.data, 32)
        return bs, nb, nd, bma

    def _block(self, index):
        off = index * self.block_size
        if off + self.block_size > len(self.data):
            raise PdbError("block %d out of range" % index)
        return self.data[off:off + self.block_size]

    def _directory_blocks(self):
        "The block map is itself a stream of u32 block ids for the directory."
        needed = (self.num_dir_bytes + self.block_size - 1) // self.block_size
        map_bytes = needed * 4
        map_span = (map_bytes + self.block_size - 1) // self.block_size
        raw = b"".join(self._block(self.block_map_addr + i) for i in range(map_span))
        ids = struct.unpack_from("<%dI" % needed, raw, 0)
        return [self._block(i) for i in ids]

    def _stream_directory(self):
        d = b"".join(self.dir_blocks)[:self.num_dir_bytes]
        (num_streams,) = struct.unpack_from("<I", d, 0)
        sizes = struct.unpack_from("<%dI" % num_streams, d, 4)
        ptr = 4 + num_streams * 4
        streams = []
        for size in sizes:
            nblk = (size + self.block_size - 1) // self.block_size
            ids = struct.unpack_from("<%dI" % nblk, d, ptr) if nblk else ()
            ptr += nblk * 4
            streams.append((size, ids))
        return streams

    def stream(self, index):
        size, ids = self.streams[index]
        return b"".join(self._block(i) for i in ids)[:size]

    def sym_record_stream_index(self):
        dbi = self.stream(3)
        # DBI header: SymRecordStream is a u16 at offset 20.
        return struct.unpack_from("<H", dbi, 20)[0]


def _cstr(buf, off):
    end = buf.find(b"\x00", off)
    if end < 0:
        end = len(buf)
    return buf[off:end].decode("latin-1")


def iter_symbols(pdb):
    """Yield (kind, name, extra) for every name-carrying record."""
    srs = pdb.sym_record_stream_index()
    if srs <= 0 or srs >= len(pdb.streams):
        raise PdbError("DBI SymRecordStream index %d is not usable" % srs)
    buf = pdb.stream(srs)
    pos, n = 0, len(buf)
    while pos + 4 <= n:
        (reclen, kind) = struct.unpack_from("<HH", buf, pos)
        body = buf[pos + 4: pos + 2 + reclen]
        pos += 2 + reclen
        if reclen == 0:
            break
        try:
            if kind == S_PUB32 and len(body) >= 10:
                flags, offset, seg = struct.unpack_from("<IIH", body, 0)
                # name follows; bit0 of flags = function ("code" vs "data")
                yield "pub", _cstr(body, 10), {"flags": flags, "offset": offset,
                                               "segment": seg,
                                               "is_func": bool(flags & 1)}
            elif kind in (S_GDATA32, S_LDATA32) and len(body) >= 10:
                typ, offset, seg = struct.unpack_from("<IIH", body, 0)
                yield "data", _cstr(body, 10), {"type": typ, "offset": offset,
                                                "segment": seg}
            elif kind in (S_GPROC32, S_LPROC32) and len(body) >= 35:
                # parent,end,next,len,dbgstart,dbgend (6x u32), typ(u32),
                # offset(u32), seg(u16), flags(u8), name
                typ, offset, seg = struct.unpack_from("<IIH", body, 24)
                yield "proc", _cstr(body, 35), {"type": typ, "offset": offset,
                                                "segment": seg}
            elif kind == 0x1125 or kind == 0x1126:  # S_PROCREF / S_LPROCREF
                pass  # name lives in the /names stream; not decoded here
        except struct.error:
            continue


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("pdb")
    ap.add_argument("--grep", help="only symbols whose name matches this (case-insensitive substring or /re/)")
    ap.add_argument("--kind", default="all", choices=["pub", "proc", "data", "all"])
    ap.add_argument("--csv", help="write kind,segment,offset,name rows to this file")
    ap.add_argument("--limit", type=int, default=0)
    args = ap.parse_args(argv)

    import fnmatch
    import re

    pdb = Pdb(args.pdb)
    matcher = None
    if args.grep:
        if args.grep.startswith("/") and args.grep.endswith("/"):
            rx = re.compile(args.grep[1:-1], re.I)
            matcher = lambda s: bool(rx.search(s))
        else:
            pat = args.grep.lower()
            matcher = lambda s: pat in s.lower()

    counts = {}
    rows = []
    for kind, name, extra in iter_symbols(pdb):
        counts[kind] = counts.get(kind, 0) + 1
        if args.kind != "all" and kind != args.kind:
            continue
        if matcher and not matcher(name):
            continue
        rows.append((kind, extra.get("segment", 0), extra.get("offset", 0), name))

    for kind, seg, off, name in rows:
        print("%-4s %04x:%08x %s" % (kind, seg, off, name))
    if args.limit and len(rows) > args.limit:
        rows = rows[:args.limit]
    if args.csv:
        with open(args.csv, "w") as f:
            f.write("kind,segment,offset,name\n")
            for kind, seg, off, name in rows:
                f.write("%s,%d,%d,%s\n" % (kind, seg, off, name))
    print("# %s: %d records (%s)" % (args.pdb, sum(counts.values()),
                                     ", ".join("%s=%d" % kv for kv in sorted(counts.items()))),
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
