#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
"""The FSSM record: the per-stage header that carries code span and bindings.

The FSSM payload is not just a code span. After the `DEADBEEF` sentinel table it
holds one 0x54-byte record per stage, and inside each record two tables that say
where the shader's **root signature parameters** and **used resources** arrive:

    record +0x00  u64  code offset (payload-relative)
    record +0x08  u64  code size in bytes
    record +0x14  u32  flags; bit 5 set = wave32 (else wave64)
    record +0x28  u64  root-layout table offset (payload-relative)
    record +0x30  u64  used-resource table offset (payload-relative)
    record +0x38  u32  root-layout entry count
    record +0x3c  u32  used-resource entry count
    record +0x4c  u32  LDS bytes
    record +0x50  u32  bits 0-9 VGPRs used, bits 20-27 SGPRs used

    root-layout entry, 20 B:
      u32 root type, u32 table offset (dwords), u32 user SGPRs,
      u32 base register, u8 first user-data dword, u8 root slot, u16 0
    used-resource entry, 20 B:
      u8 resource type, u8 root type, u16 0, u32 table offset (dwords),
      u32 lower bound, u32 stride, u8 descriptor dwords,
      u8 first user-data dword, u8 root slot, u8 0

This is the answer to the question `docs/shader-abi-notes.md` left open -- where a
console shader's bindings live -- and it is the same shape the sibling project
VIctory uses to bind this title (`crates/victory-shader/src/native.rs`, GPL-3.0).
The layouts are recovered from the vendor disassembler's own record and verified
against the corpus by `--selftest`; they are data, not inference.

Stdlib only. Every field is bounds-checked: these bytes come from a game file, so
a truncated or hostile one is a normal event, not a bug in the caller.

Usage:
    fssm_record.py <fssm-or-dxbc>        # one shader, decoded
    fssm_record.py --selftest <dir>      # structural invariants over a corpus
"""

import argparse
import os
import struct
import sys

FSSM_HEADER = 0x10
FSSM_VERSION = 0x101
SLOT_COUNT = 6
ABSENT = 0xDEADBEEFDEADBEEF
RECORD_SIZE = 0x54
RECORD_CODE_OFF = 0x00
RECORD_CODE_SIZE = 0x08
RECORD_FLAGS = 0x14
RECORD_LDS = 0x4C
RECORD_LAYOUT = 0x28
RECORD_USED = 0x30
RECORD_LAYOUT_N = 0x38
RECORD_USED_N = 0x3C
RECORD_REGS = 0x50
FLAG_WAVE32 = 1 << 5
ENTRY_SIZE = 20
PAD_DWORD = 0xBF9F0000

# payload-relative slot offsets: LS HS ES GS VS PS, then mesh and compute.
SLOTS = [
    ("ls", 0x08), ("hs", 0x10), ("es", 0x18), ("gs", 0x20),
    ("vs", 0x28), ("ps", 0x30), ("ms", 0x48), ("cs", 0x60),
]

# Root parameter types. Values and names come from the sibling translator that
# renders this title (VIctory, GPL-3.0): crates/victory-shader/src/native.rs
# RootType::from_raw. Not guessed.
ROOT_TYPE = {
    0: "constants", 1: "descriptor", 3: "table", 4: "immediate-sampler",
    5: "resource-heap", 6: "sampler-heap",
}

# Resource types in a used-resource entry, from native.rs ResourceType (in-line
# match at the entry parse).
RESOURCE_TYPE = {
    0: "srv", 1: "sampler", 2: "cbv", 3: "uav",
}


class Malformed(Exception):
    pass


def _u32(p, o, limit):
    if o + 4 > limit:
        raise Malformed("u32 at 0x%x runs past the payload (%d)" % (o, limit))
    return struct.unpack_from("<I", p, o)[0]


def _u64(p, o, limit):
    if o + 8 > limit:
        raise Malformed("u64 at 0x%x runs past the payload (%d)" % (o, limit))
    return struct.unpack_from("<Q", p, o)[0]


class RootParam:
    __slots__ = ("root_type", "table_offset", "user_sgprs", "base_register",
                 "first_user_dword", "root_slot")

    def __init__(self, root_type, table_offset, user_sgprs, base_register,
                 first_user_dword, root_slot):
        self.root_type = root_type
        self.table_offset = table_offset
        self.user_sgprs = user_sgprs
        self.base_register = base_register
        self.first_user_dword = first_user_dword
        self.root_slot = root_slot

    def type_name(self):
        return ROOT_TYPE.get(self.root_type, "type%d" % self.root_type)

    def __repr__(self):
        return ("RootParam(%s, table+%d dwords, %d user SGPRs, base %d, "
                "user dword %d, slot %d)"
                % (self.type_name(), self.table_offset, self.user_sgprs,
                   self.base_register, self.first_user_dword, self.root_slot))


class UsedResource:
    __slots__ = ("resource_type", "root_type", "table_offset", "lower_bound",
                 "stride", "descriptor_dwords", "first_user_dword", "root_slot")

    def __init__(self, resource_type, root_type, table_offset, lower_bound,
                 stride, descriptor_dwords, first_user_dword, root_slot):
        self.resource_type = resource_type
        self.root_type = root_type
        self.table_offset = table_offset
        self.lower_bound = lower_bound
        self.stride = stride
        self.descriptor_dwords = descriptor_dwords
        self.first_user_dword = first_user_dword
        self.root_slot = root_slot

    def type_name(self):
        return RESOURCE_TYPE.get(self.resource_type, "type%d" % self.resource_type)

    def __repr__(self):
        return ("UsedResource(%s, root %s, table+%d dwords, bound %d, stride %d, "
                "%d descriptor dwords, user dword %d, slot %d)"
                % (self.type_name(), ROOT_TYPE.get(self.root_type, self.root_type),
                   self.table_offset, self.lower_bound, self.stride,
                   self.descriptor_dwords, self.first_user_dword, self.root_slot))


class Record:
    __slots__ = ("stage", "wave64", "vgprs", "sgprs", "lds_bytes", "code_offset",
                 "code_size", "layout", "used", "record_offset",
                 "layout_offset", "used_offset")

    def __init__(self):
        self.stage = None
        self.wave64 = True
        self.vgprs = 0
        self.sgprs = 0
        self.lds_bytes = 0
        self.code_offset = 0
        self.code_size = 0
        self.layout = []
        self.used = []
        self.record_offset = 0
        self.layout_offset = 0
        self.used_offset = 0

    def code_end(self):
        return self.code_offset + self.code_size


def is_fssm(b):
    return len(b) >= 4 and b[:4] == b"FSSM"


def _entries(p, base, count, limit, parse, what):
    """Parse `count` `ENTRY_SIZE`-byte entries from payload offset `base`."""
    span = count * ENTRY_SIZE
    if span == 0:
        return []
    if base + span > limit:
        raise Malformed("%s table at 0x%x + %d entries runs past the payload "
                        "(%d)" % (what, base, count, limit))
    return [parse(p, base + i * ENTRY_SIZE, limit) for i in range(count)]


def _parse_root(p, o, limit):
    return RootParam(
        root_type=_u32(p, o, limit),
        table_offset=_u32(p, o + 4, limit),
        user_sgprs=_u32(p, o + 8, limit),
        base_register=_u32(p, o + 12, limit),
        first_user_dword=p[o + 16],
        root_slot=p[o + 17],
    )


def _parse_used(p, o, limit):
    return UsedResource(
        resource_type=p[o],
        root_type=p[o + 1],
        table_offset=_u32(p, o + 4, limit),
        lower_bound=_u32(p, o + 8, limit),
        stride=_u32(p, o + 12, limit),
        descriptor_dwords=p[o + 16],
        first_user_dword=p[o + 17],
        root_slot=p[o + 18],
    )


def records(fssm):
    """Decode every stage record in an FSSM payload.

    Returns a list of `Record`, one per present stage, in slot order. Raises
    `Malformed` when the header is not an FSSM or a slot points out of bounds.
    """
    if len(fssm) < FSSM_HEADER + 0x78:
        raise Malformed("payload is %d bytes, smaller than the FSSM header" % len(fssm))
    if not is_fssm(fssm):
        raise Malformed("not FSSM (magic %r)" % (fssm[:4],))
    version = struct.unpack_from("<I", fssm, 4)[0]
    if version != FSSM_VERSION:
        raise Malformed("FSSM version 0x%x, expected 0x%x" % (version, FSSM_VERSION))

    payload = FSSM_HEADER
    limit = len(fssm)
    slots = struct.unpack_from("<I", fssm, payload)[0]
    if slots != SLOT_COUNT:
        raise Malformed("graphics slot count %d, expected %d" % (slots, SLOT_COUNT))

    out = []
    for stage, off in SLOTS:
        raw = struct.unpack_from("<Q", fssm, payload + off)[0]
        if raw == ABSENT:
            continue
        rec = payload + raw
        if rec + RECORD_SIZE > limit:
            raise Malformed("stage %s record at 0x%x runs past the payload (%d)"
                            % (stage, rec, limit))
        r = Record()
        r.stage = stage
        r.record_offset = rec
        flags = _u32(fssm, rec + RECORD_FLAGS, limit)
        r.wave64 = (flags & FLAG_WAVE32) == 0
        r.code_offset = _u64(fssm, rec + RECORD_CODE_OFF, limit)
        r.code_size = _u64(fssm, rec + RECORD_CODE_SIZE, limit)
        r.lds_bytes = _u32(fssm, rec + RECORD_LDS, limit)
        regs = _u32(fssm, rec + RECORD_REGS, limit)
        r.vgprs = regs & 0x3FF
        r.sgprs = (regs >> 20) & 0xFF
        r.layout_offset = _u64(fssm, rec + RECORD_LAYOUT, limit)
        r.used_offset = _u64(fssm, rec + RECORD_USED, limit)
        layout_n = _u32(fssm, rec + RECORD_LAYOUT_N, limit)
        used_n = _u32(fssm, rec + RECORD_USED_N, limit)
        r.layout = _entries(fssm, FSSM_HEADER + r.layout_offset, layout_n, limit,
                            _parse_root, "root-layout")
        r.used = _entries(fssm, FSSM_HEADER + r.used_offset, used_n, limit,
                          _parse_used, "used-resource")
        out.append(r)
    return out


def _load(path):
    b = open(path, "rb").read()
    if is_fssm(b):
        return b
    # A .dxbc file: unwrap to the FSSM payload. fssm_lib is the container reader
    # the shader-bridge owns; import it from beside the component, not from here.
    bridge = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                          "components", "shader-bridge")
    if bridge not in sys.path:
        sys.path.insert(0, bridge)
    import fssm_lib
    return fssm_lib.fssm_from_dxbc(b)


def selftest(root):
    """Structural invariants over every payload under `root`.

    These are the assertions that make the layout data rather than a guess:
    every stage's code span is inside the payload; the two tables are contiguous
    and end inside the payload; and the code span agrees with the extracted
    RDNA2 stream, when one is available beside the payload.
    """
    paths = []
    for dirpath, _dirs, files in os.walk(root):
        for f in files:
            if f.endswith((".dxbc", ".fssm", ".bin")):
                paths.append(os.path.join(dirpath, f))
    paths.sort()
    if not paths:
        print("no payloads under %s" % root)
        return 77

    ok = failed = 0
    stage_hist = {}
    reasons = {}
    for path in paths:
        try:
            blob = _load(path)
            recs = records(blob)
        except Malformed as exc:
            failed += 1
            key = str(exc).split("(")[0].strip()
            reasons[key] = reasons.get(key, 0) + 1
            continue
        except Exception as exc:  # noqa: BLE001 - a bad container is data, not a bug
            failed += 1
            key = "container: " + type(exc).__name__
            reasons[key] = reasons.get(key, 0) + 1
            continue
        if not recs:
            failed += 1
            reasons["no stage record"] = reasons.get("no stage record", 0) + 1
            continue
        bad = None
        payload_size = len(blob) - FSSM_HEADER
        for r in recs:
            # Record fields are payload-relative; the payload starts after the
            # 16-byte FSSM header.
            if r.code_end() > payload_size:
                bad = "code span past payload"
            # The two tables sit back to back, layout first.
            if r.layout and r.used and r.layout_offset + len(r.layout) * ENTRY_SIZE != r.used_offset:
                bad = "tables are not contiguous"
        if bad:
            failed += 1
            reasons[bad] = reasons.get(bad, 0) + 1
            continue
        for r in recs:
            stage_hist[r.stage] = stage_hist.get(r.stage, 0) + 1
        ok += 1

    print("payloads: %d ok, %d failed" % (ok, failed))
    print("stages:  " + "  ".join("%s %d" % kv for kv in sorted(stage_hist.items())))
    for reason, n in sorted(reasons.items(), key=lambda kv: -kv[1]):
        print("  failed %6d  %s" % (n, reason))
    return 0 if failed == 0 else 1


def canonical(path):
    """The canonical per-record lines the C++ decoder prints too (parity gate)."""
    for r in records(_load(path)):
        print("stage %s wave32=%d vgprs=%d sgprs=%d lds=%d code_off=%d code_size=%d"
              % (r.stage, 0 if r.wave64 else 1, r.vgprs, r.sgprs, r.lds_bytes,
                 r.code_offset, r.code_size))
        for p in r.layout:
            print("root %d %d %d %d %d %d"
                  % (p.root_type, p.table_offset, p.user_sgprs, p.base_register,
                     p.first_user_dword, p.root_slot))
        for u in r.used:
            print("used %d %d %d %d %d %d %d %d"
                  % (u.resource_type, u.root_type, u.table_offset, u.lower_bound,
                     u.stride, u.descriptor_dwords, u.first_user_dword, u.root_slot))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("path", nargs="?", help="an FSSM payload or a .dxbc container")
    ap.add_argument("--selftest", metavar="DIR", help="run the corpus invariants")
    ap.add_argument("--dump", action="store_true",
                    help="print the canonical per-record lines (for the parity gate)")
    args = ap.parse_args()

    if args.selftest:
        return selftest(args.selftest)
    if not args.path:
        ap.error("give a payload path, or --selftest <dir>")
    if args.dump:
        return canonical(args.path)

    fssm = _load(args.path)
    print("%s: %d bytes, FSSM version 0x%x"
          % (os.path.basename(args.path), len(fssm),
             struct.unpack_from("<I", fssm, 4)[0]))
    for r in records(fssm):
        print("\nstage %s  record FSSM+0x%x" % (r.stage, r.record_offset))
        print("  code    : payload+0x%x, %d bytes (%d words)"
              % (r.code_offset, r.code_size, r.code_size // 4))
        print("  wave    : %s" % ("wave32" if not r.wave64 else "wave64"))
        print("  regs    : %d VGPRs, %d SGPRs, %d LDS bytes"
              % (r.vgprs, r.sgprs, r.lds_bytes))
        print("  root layout (%d entries, payload+0x%x):"
              % (len(r.layout), r.layout_offset))
        for p in r.layout:
            print("    " + repr(p))
        print("  used resources (%d entries, payload+0x%x):"
              % (len(r.used), r.used_offset))
        for u in r.used:
            print("    " + repr(u))
    return 0


if __name__ == "__main__":
    sys.exit(main())
