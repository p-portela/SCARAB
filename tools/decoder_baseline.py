#!/usr/bin/env python3
"""decoder_baseline -- rebuild the local decoder and record its corpus coverage.

The decoder is a local build dependency, not a vendored file. Rebuilding it needs
the recompiler tree (env SCARAB_RECOMPILER_DIR, default ~/Documents/ps5/re/anyps5)
with its build/ already configured for Ninja. This turns decoder coverage from a
one-off measurement into a number SCARAB re-runs and gates on.

    tools/decoder_baseline.py                # rebuild, then measure
    tools/decoder_baseline.py --no-build     # measure with the binary in place
    tools/decoder_baseline.py --top 8        # more failure reasons

Stdlib only; no repo state is written except the rebuilt binary under artifacts/.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BINARY = os.path.join(ROOT, "artifacts", "build", "rdna2_recompile")
CORPUS = os.path.join(ROOT, "artifacts", "rdna2", "rdna2")
LIB = "libshader_recompiler_agc_driver.a"
INCLUDES = [
    "core/shader/recompiler",
    "core/shader/recompiler/RdnaDecoder/include",
    "core/shader/recompiler/ControlFlow/include",
    "core/shader/recompiler/IntermediateRepresentation/include",
    "core/shader/recompiler/Optimization/include",
    "core/shader/recompiler/SpirvBackend/include",
    "core/libs",
    "3rdparty/SPIRV-Headers/include",
]


def recompiler_dir():
    return os.environ.get("SCARAB_RECOMPILER_DIR",
                          os.path.expanduser("~/Documents/ps5/re/anyps5"))


def build(tree):
    """Rebuild the decoder library and relink the bridge binary."""
    env = dict(os.environ, PATH=os.path.expanduser("~/.local/bin") + ":" + os.environ["PATH"])
    r = subprocess.run(["ninja", "-C", "build", LIB], cwd=tree, env=env,
                       capture_output=True, text=True)
    if r.returncode != 0:
        print("build failed:\n" + r.stderr[-2000:], file=sys.stderr)
        return False
    inc = [a for p in INCLUDES for a in ("-I" + p,)]
    src = os.path.join(ROOT, "components", "shader-bridge", "src", "rdna2_recompile.cpp")
    os.makedirs(os.path.dirname(BINARY), exist_ok=True)
    cmd = (["c++", "-std=c++2b", "-O1"] + inc + [src,
           "-Lbuild/core/libs/prx/libSceAgcDriver", "-lshader_recompiler_agc_driver",
           "-lpthread", "-o", BINARY])
    r = subprocess.run(cmd, cwd=tree, capture_output=True, text=True)
    if r.returncode != 0:
        print("link failed:\n" + r.stderr[-2000:], file=sys.stderr)
        return False
    return True


def measure(top):
    r = subprocess.run([sys.executable, os.path.join(HERE, "decoder_gap.py"),
                        "--decoder", BINARY, CORPUS], capture_output=True, text=True)
    if r.returncode not in (0, 1):
        print(r.stderr[-1500:], file=sys.stderr)
        return None
    lines = r.stdout.splitlines()
    head = [l.strip() for l in lines if l.startswith(("streams", "decoded ok", "failed", "skipped"))]
    reasons = [l.strip() for l in lines
               if l.startswith("   ") and l.strip() and not l.strip().startswith(("FAIL", "at "))][:top]
    for l in head:
        print(l)
    print("top reasons:")
    for l in reasons:
        print("  " + l)
    return head


def main(argv):
    build_first = "--no-build" not in argv
    top = 6
    if "--top" in argv:
        top = int(argv[argv.index("--top") + 1])
    if build_first:
        tree = recompiler_dir()
        if not os.path.isdir(os.path.join(tree, "build")):
            print("no configured build/ under %s (set SCARAB_RECOMPILER_DIR)" % tree, file=sys.stderr)
            return 77
        if not build(tree):
            return 1
    head = measure(top)
    if head is None:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
