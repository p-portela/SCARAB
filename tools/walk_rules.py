#!/usr/bin/env python3
"""Corpus-wide: the two candidate VOP3 literal rules, side by side.

rule_unconditional  appends the literal dword when ANY of the three 9-bit
                    source fields is 0xFF
rule_source_gated   appends it only when a field the opcode nominally names
                    is 0xFF

The unconditional rule is the one SCARAB (and the working reference) now uses;
the source-gated rule is kept as the measured-bad baseline.

Two columns matter. "walks clean" only means no unknown encoding and no
overrun. "reaches s_endpgm + pad" is the real one: the walk must land on an
s_endpgm instruction (SOPP op 1) and every dword after it must be the pad word
the console stream ends with (0xbf9f0000). A length model that drifts cannot
fake that -- it will step over the endpgm or leave the pad misaligned.
"""
import struct
import glob

PAD = 0xBF9F0000


def rule_unconditional(w, w1):
    return 2 + int(any((s & 0x1FF) == 0xFF for s in (w1, w1 >> 9, w1 >> 18)))


def rule_source_gated(w, w1):
    op = (w >> 16) & 0x3FF
    n = 1 if 0x180 <= op < 0x200 else (2 if op < 0x140 else 3)
    return 2 + int(any((s & 0x1FF) == 0xFF for s in (w1, w1 >> 9, w1 >> 18)[:n]))


def step(w):
    if w >> 31 == 0:
        src0 = w & 0x1FF
        extra = int(src0 in (0xFF, 0xF9, 0xFA, 0xE9, 0xEA))
        t = w >> 25
        if t == 0x3F:
            return "VOP1", 1 + extra
        if t == 0x3E:
            return "VOPC", 1 + extra
        return "VOP2", 1 + extra
    if w >> 30 == 0b10:
        m = w >> 23
        if m == 0x17D:
            return "SOP1", 1 + int((w & 0xFF) == 0xFF)
        if m == 0x17E:
            return "SOPC", 1 + int(0xFF in (w & 0xFF, (w >> 8) & 0xFF))
        if m == 0x17F:
            return "SOPP", 1
        if w >> 28 == 0b1011:
            return "SOPK", 1
        return "SOP2", 1 + int(0xFF in (w & 0xFF, (w >> 8) & 0xFF))
    m = w >> 26
    if m == 0x32:
        return "VINTRP", 1
    if m == 0x33:
        return "VOP3P", 0
    if m == 0x35:
        return "VOP3", 0
    if m == 0x36:
        return "DS", 2
    if m == 0x37:
        return "FLAT", 2
    if m == 0x38:
        return "MUBUF", 2
    if m == 0x3A:
        return "MTBUF", 2
    if m == 0x3C:
        return "MIMG", 2 + ((w >> 1) & 3)
    if m == 0x3D:
        return "SMEM", 2
    if m == 0x3E:
        return "EXP", 2
    return None, "unknown encoding 0x%02x" % m


def walk(words, rule):
    """Returns (clean, stop_index, n_instrs, endpgm_then_pad)."""
    i = 0
    n = 0
    tail_ok = False
    while i < len(words):
        w = words[i]
        w1 = words[i + 1] if i + 1 < len(words) else 0
        enc, ln = step(w)
        if enc is None:
            return False, i, n, False
        ln = rule(w, w1) if enc in ("VOP3", "VOP3P") else int(ln)
        if i + ln > len(words):
            return False, i, n, False
        if w >> 23 == 0x17F and ((w >> 16) & 0x7F) == 1:
            tail_ok = all(t == PAD for t in words[i + ln:])
        i += ln
        n += 1
    return True, i, n, tail_ok


def main():
    files = sorted(glob.glob("artifacts/rdna2/rdna2/*.rdna2"))
    tot = u_ok = u_ep = s_ok = s_ep = 0
    u_stop = {}
    for f in files:
        raw = open(f, "rb").read()
        w = list(struct.unpack("<%dI" % (len(raw) // 4), raw[: len(raw) // 4 * 4]))
        if not w:
            continue
        tot += 1
        uo, ui, _, ue = walk(w, rule_unconditional)
        so, _, _, se = walk(w, rule_source_gated)
        u_ok += uo
        u_ep += ue
        s_ok += so
        s_ep += se
        if not uo:
            u_stop[ui] = u_stop.get(ui, 0) + 1

    def pct(n):
        return 100 * n / tot if tot else 0

    print("streams                          %d" % tot)
    print("unconditional  walks clean        %d (%.1f%%)" % (u_ok, pct(u_ok)))
    print("source-gated   walks clean        %d (%.1f%%)" % (s_ok, pct(s_ok)))
    print("unconditional  reaches endpgm+pad %d (%.1f%%)" % (u_ep, pct(u_ep)))
    print("source-gated   reaches endpgm+pad %d (%.1f%%)" % (s_ep, pct(s_ep)))
    print("unconditional stop index top:", sorted(u_stop.items(), key=lambda x: -x[1])[:8])


if __name__ == "__main__":
    main()
