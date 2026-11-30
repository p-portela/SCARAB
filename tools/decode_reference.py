"""Our walk must be word-for-word the reference decoder's.

VIctory's `gfx10/mod.rs::instruction` is the rule set: same silicon, and it is
proven by rendering this title. This reimplements its length rules independently
(straight from that source) and requires our walker to agree on every stream.

  tools/decode_reference.py [--limit N] [corpus]
"""
import glob
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
import rdna2_classify as rc  # noqa: E402

# ---------------------------------------------------------------- reference --
# Transcribed from VIctory crates/victory-shader/src/gfx10/mod.rs::instruction.
SENTINELS = {0xFF, 0xF9, 0xFA, 0xE9, 0xEA}          # literal, SDWA, DPP16, DPP8, DPP8-fi
MADMK = {"V_MADMK_F32", "V_MADAK_F32", "V_FMAMK_F32", "V_FMAAK_F32",
         "V_MADMK_F16", "V_MADAK_F16", "V_FMAMK_F16", "V_FMAAK_F16"}
S_ENDPGM = 0xBF810000


def ref_len(words, i):
    w = words[i]
    if (w >> 31) == 0:
        src0 = w & 0x1FF
        extra = 1 if src0 in SENTINELS else 0
        sel = (w >> 25) & 0x3F
        if sel == 0x3F or sel == 0x3E:                 # VOP1 / VOPC
            return 1 + extra
        mk = rc.name_of("VOP2", w) in MADMK
        return 1 + max(extra, 1 if mk else 0)
    if (w >> 30) == 0b10:
        lit = lambda ok: 1 + (1 if ok else 0)
        if (w >> 23) == 0x17D:                         # SOP1
            return lit((w & 0xFF) == 0xFF)
        if (w >> 23) == 0x17E:                         # SOPC
            return lit((w & 0xFF) == 0xFF or ((w >> 8) & 0xFF) == 0xFF)
        if (w >> 23) == 0x17F:                         # SOPP
            return 1
        if (w >> 28) == 0b1011:                        # SOPK
            # S_SETREG_IMM32_B32 is opcode 0x15 and is the only one carrying a
            # 32-bit immediate. Compared by opcode, not by name: this tree has no
            # SOPK name table, and a missing name must not turn into a length.
            return 1 + (1 if ((w >> 23) & 0x1F) == 0x15 else 0)
        return lit((w & 0xFF) == 0xFF or ((w >> 8) & 0xFF) == 0xFF)   # SOP2
    w1 = words[i + 1] if i + 1 < len(words) else 0
    vop3 = 2 + (1 if any(((w1 >> (9 * k)) & 0x1FF) == 0xFF for k in range(3)) else 0)
    top = w >> 26
    if top == 0x32:
        return 1                                        # VINTRP
    if top in (0x33, 0x35):
        return vop3                                     # VOP3P / VOP3
    if top == 0x3C:
        return 2 + ((w >> 1) & 3)                       # MIMG
    if top in (0x36, 0x37, 0x38, 0x3A, 0x3D, 0x3E):
        return 2                                        # DS FLAT MUBUF MTBUF SMEM EXP
    return 1                                            # unknown: one dword


def our_lens(words):
    out = []
    i = 0
    while i < len(words):
        n, _fam = rc.instr_length(words, i)
        out.append((i, n))
        i += n
    return out


def main(argv):
    limit = None
    args = [a for a in argv if not a.startswith("--")]
    for a in argv:
        if a.startswith("--limit"):
            limit = int(a.split("=")[1]) if "=" in a else None
    root = args[0] if args else os.path.join(ROOT, "artifacts", "rdna2", "rdna2")
    files = sorted(glob.glob(os.path.join(root, "*.rdna2")))
    if limit:
        files = files[:limit]
    if not files:
        print("no streams under %s" % root, file=sys.stderr)
        return 2

    bad = 0
    streams = 0
    for path in files:
        data = open(path, "rb").read()
        words = list(struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4]))
        # A stream ends at s_endpgm; what follows in these files is recording
        # metadata (the shader's name as ASCII), not instructions. Without this
        # cut both walks describe that tail, and they disagree there for a reason
        # that says nothing about decoding: a VOP2 madmk on the last dword has no
        # room for its literal, so we stop at one word and the reference form does
        # not. That is nine "mismatches" made entirely of text bytes.
        if S_ENDPGM in words:
            words = words[:words.index(S_ENDPGM) + 1]
        ours = our_lens(words)
        ref = []
        i = 0
        while i < len(words):
            n = ref_len(words, i)
            ref.append((i, n))
            i += n
        streams += 1
        if ours != ref:
            bad += 1
            if bad <= 3:
                diff = next((k for k in range(min(len(ours), len(ref))) if ours[k] != ref[k]),
                            min(len(ours), len(ref)))
                print("MISMATCH %s at boundary %d: ours=%r ref=%r (word 0x%08x)"
                      % (os.path.basename(path)[:40], diff,
                         ours[diff] if diff < len(ours) else None,
                         ref[diff] if diff < len(ref) else None,
                         words[ours[diff][0]] if diff < len(ours) else 0))
    print("streams %d, agreeing with the reference %d, differing %d" % (streams, streams - bad, bad))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
