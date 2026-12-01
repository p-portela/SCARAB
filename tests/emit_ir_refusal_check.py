#!/usr/bin/env python3
"""emit_ir_refusal -- the emitter refuses by name when the IR will not build.

C4 re-sourced the emitter's refusal from the IR: shader_emit.cpp no longer falls
back to a linear walk, so a span the IR will not build is refused with the IR's
own reason. The corpus never reaches that path -- over the corpus the IR builds
and the emitter withholds for its modelling reasons, and G16 requires the two
emitters to agree there -- so this path is probed with hostile input: a real
container whose entry program has had its terminator removed, which leaves the
walk with no end.

The claim is *not* that the two emitters word it identically. They cannot: the
C++ asks the IR first and so names the structural cause, while Python has no IR
and reports whatever its linear pass hits first. The claim is that the C++ refuses
by name instead of emitting a body from a span it cannot build -- which is what
the fallback used to do. So the checks are: the marker is present (no body was
emitted), and the reason is the IR's, not the emitter's.

  tests/emit_ir_refusal_check.py <shaders-dir> --exe <hlsl_emit_test.exe>
                                 [--launcher <wine>]
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BRIDGE = os.path.join(os.path.dirname(HERE), "components", "shader-bridge")
TOOLS = os.path.join(os.path.dirname(HERE), "tools")
for p in (BRIDGE, TOOLS):
    if p not in sys.path:
        sys.path.insert(0, p)

import fssm_lib          # noqa: E402
import fssm_bindings     # noqa: E402
import hlsl_emit         # noqa: E402

SKIP = 77
ENDPGM = 0xBF810000
S_NOP = 0xBF800000
WITHHELD = "// entry point withheld:"
# The two phrasings shader_ir.cpp uses when the walk finds no terminator. The
# emitter's own wording is "the walk stopped on s_code_end padding without
# reaching s_endpgm"; seeing the IR's instead is the proof the re-sourcing holds.
IR_NO_TERMINATOR = ("the program reaches padding at dword",
                    "the program falls off the span at dword")


def containers(root):
    out = []
    for dirpath, _dirs, files in os.walk(root):
        for f in files:
            if f.endswith(".dxbc"):
                out.append(os.path.join(dirpath, f))
    out.sort()
    return out


def pick(root):
    """A container whose span holds s_endpgm: (path, payload, word index, offset)."""
    for path in containers(root):
        try:
            payload = fssm_lib.fssm_from_dxbc(open(path, "rb").read())
            code, off, _end = fssm_bindings.code_bytes(payload)
        except Exception:          # noqa: BLE001 - a bad container is data
            continue
        words = list(struct.unpack("<%dI" % (len(code) // 4), code))
        if ENDPGM in words:
            return path, payload, words.index(ENDPGM), off + 0x10
    return None, None, None, None


def cxx_emit(exe, launcher, container, payload_bytes, workdir):
    """The C++ emitter's text for a chosen span: (text, stderr)."""
    path = os.path.join(workdir, "hostile.fssm")
    with open(path, "wb") as fh:
        fh.write(payload_bytes)
    cmd = ([launcher] if launcher else []) + [exe, "--probe-payload", path, container]
    r = subprocess.run(cmd, capture_output=True, timeout=300)
    return r.stdout.decode("latin1"), r.stderr.decode("latin1")


def py_emit(container, payload_bytes):
    """(reason, None) when the Python emitter refused, else (None, body-text)."""
    code, _off, _end = fssm_bindings.code_bytes(payload_bytes)
    words = list(struct.unpack("<%dI" % (len(code) // 4), code))
    isg, _osg = hlsl_emit.interface(open(container, "rb").read())
    try:
        hlsl_emit.emit_body(words, hlsl_emit.input_seed(isg))
    except hlsl_emit.EmitterError as ex:
        return str(ex), None
    return None, "emitted"


def main(argv):
    if not argv or argv[0].startswith("-"):
        print(__doc__)
        return 2
    root = argv[0]
    exe = argv[argv.index("--exe") + 1] if "--exe" in argv else None
    launcher = argv[argv.index("--launcher") + 1] if "--launcher" in argv else ""
    if not exe or not os.path.exists(exe):
        print("SKIP: build hlsl_emit_test first (%s)" % exe, file=sys.stderr)
        return SKIP

    container, payload, k, span_off = pick(root)
    if container is None:
        print("SKIP: no container under %s with an s_endpgm" % root, file=sys.stderr)
        return SKIP

    print("G27 the emitter refuses by name on a span the IR will not build")
    print("  container: %s" % os.path.relpath(container, root))
    print("  terminator: span word %d, at payload +0x%x" % (k, span_off))

    # The hostile span: the entry program's terminator becomes a no-effect
    # instruction, so nothing ends the walk. A linear walk would run into the
    # trailing padding, treat it as the end, and emit a body from it -- which is
    # exactly what the deleted fallback did.
    mutated = bytearray(payload)
    struct.pack_into("<I", mutated, span_off + 4 * k, S_NOP)
    mutated = bytes(mutated)

    ok = True
    with tempfile.TemporaryDirectory() as workdir:
        text, err = cxx_emit(exe, launcher, container, mutated, workdir)
        if WITHHELD not in text:
            print("FAIL: the C++ emitter emitted a body from a terminator-less span "
                  "(the fallback is not gone?): rc-err=%r" % err[-200:])
            ok = False
        else:
            reason = text.split(WITHHELD, 1)[1].strip().splitlines()[0]
            print("  C++ withheld: %r" % reason)
            if not reason.startswith(IR_NO_TERMINATOR):
                print("FAIL: the refusal is not the IR's -- re-sourcing did not hold")
                ok = False
            else:
                print("  ok   the refusal is the IR's, by name")

        py, emitted = py_emit(container, mutated)
        if emitted:
            print("FAIL: the Python emitter emitted a body from the same span")
            ok = False
        else:
            print("  ok   Python also refuses (its own wording, no IR to consult):")
            print("       %r" % py)

    print("%s emit_ir_refusal" % ("ok  " if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
