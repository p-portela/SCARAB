#!/usr/bin/env python3
"""phase1_close -- close the phase-1 loop for one shader and report a verdict.

  console container
    -> tools/hlsl_emit.py        ISG1/OSG1 read from the container, body from the
                                 decoded instruction stream
    -> vendor DXC under Wine     real DXIL container (gate G6's compiler)
    -> tools/sigdiff.py          compare the two interfaces

A MATCH is the item-2 acceptance: "our translation of shader X has the right
interface" as a number, not a claim -- no GPU, no console.

    tools/phase1_close.py <container.dxbc>
    tools/phase1_close.py --selftest

Environment (each optional; anything missing is a SKIP, exit 77, never a fake
pass -- the same convention as tools/decoder_gap.py):

    SCARAB_WINE      wine binary        (default: `wine` on PATH, else ~/opt/wine/bin/wine)
    SCARAB_DXC_TEST  dxc_emit_test.exe  (default: build/components/shader-bridge/)
    SCARAB_DXC_DLL   dxcompiler.dll     (default: artifacts/vendor/x64_dx12/)
    WINEPREFIX       wine prefix        (default: ~/.wine-scarab)
    SCARAB_DXC_TIMEOUT  seconds per compile (default: 600). A corpus sweep sets it
                     low, so one pathological shader cannot stall the whole run.

Stdlib only. Part of SCARAB (GPL-3.0-only).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import hlsl_emit  # noqa: E402
import sigdiff  # noqa: E402
import fssm_bindings  # noqa: E402

SKIP = 77


def _first(paths):
    for p in paths:
        if p and os.path.exists(p):
            return p
    return None


def toolchain():
    """(wine, exe, dll) or None when the vendor compiler is not present."""
    wine = _first([os.environ.get("SCARAB_WINE"), shutil.which("wine"),
                   os.path.expanduser("~/opt/wine/bin/wine")])
    exe = _first([os.environ.get("SCARAB_DXC_TEST"),
                  os.path.join(ROOT, "build", "components", "shader-bridge",
                               "dxc_emit_test.exe")])
    dll = _first([os.environ.get("SCARAB_DXC_DLL"),
                  os.path.join(ROOT, "artifacts", "vendor", "x64_dx12",
                               "dxcompiler.dll")])
    if not (wine and exe and dll):
        return None
    return wine, exe, dll


def zpath(path):
    """The Wine Z: view of an absolute host path."""
    return "Z:" + os.path.abspath(path).replace("/", "\\")


def compile_hlsl(wine, exe, dll, hlsl):
    """(container bytes, log) from the vendor compiler, or (None, log).

    A compile that exceeds SCARAB_DXC_TIMEOUT is a failed compile, not an
    exception: one shader the compiler cannot finish must not end a sweep.
    """
    timeout = float(os.environ.get("SCARAB_DXC_TIMEOUT", "600"))
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "in.hlsl")
        out = os.path.join(td, "out.dxbc")
        with open(src, "w") as fh:
            fh.write(hlsl)
        env = dict(os.environ, WINEPREFIX=os.environ.get(
            "WINEPREFIX", os.path.expanduser("~/.wine-scarab")))
        try:
            r = subprocess.run([wine, os.path.abspath(exe), zpath(dll), zpath(out),
                                "--src", zpath(src)],
                               capture_output=True, text=True, env=env, timeout=timeout)
        except subprocess.TimeoutExpired:
            return None, "DXC timed out after %.0fs" % timeout
        log = (r.stdout or "") + (r.stderr or "")
        if "RESULT: PASS" not in log or not os.path.exists(out):
            return None, log
        with open(out, "rb") as fh:
            return fh.read(), log


def close(container, verbose=False):
    """0 interfaces match, 1 they differ or the chain broke, 77 no toolchain."""
    tc = toolchain()
    if tc is None:
        print("SKIP: no wine + dxc_emit_test + dxcompiler.dll (set SCARAB_WINE, "
              "SCARAB_DXC_TEST, SCARAB_DXC_DLL)", file=sys.stderr)
        return SKIP
    hlsl = hlsl_emit.emit(container, check=True)
    if hlsl_emit.WITHHELD in hlsl:
        reason = hlsl.split(hlsl_emit.WITHHELD, 1)[1].strip()
        print("the emitter refused the body: %s" % reason, file=sys.stderr)
        return 1
    blob, log = compile_hlsl(*tc, hlsl)
    if blob is None:
        print("DXC did not produce a container:\n" + log[-1500:], file=sys.stderr)
        return 1
    if verbose:
        print(log[-800:])
    ours = sigdiff.parse_container(blob)
    theirs = sigdiff.parse_container(container)
    rep = sigdiff.diff_containers(ours, theirs)
    print(sigdiff.format_report(rep))
    if rep["interface_match"]:
        print("\nphase 1 closes for %s" % os.path.basename(container))
        return 0
    print("\nphase 1 does NOT close for %s" % os.path.basename(container))
    return 1


def sweep(root, limit=None, quiet=True):
    """Close the loop over every container under `root` and count the verdicts.

    The point is a number that separates the three outcomes: the emitter refused
    (a named gap in body coverage), DXC failed, or the interfaces were compared
    and matched / differed.
    """
    import glob
    from collections import Counter
    files = sorted(glob.glob(os.path.join(root, "**", "*.dxbc"), recursive=True))
    if limit:
        files = files[:limit]
    counts = Counter()
    reasons = Counter()
    tc = toolchain()
    if tc is None:
        print("SKIP: no toolchain", file=sys.stderr)
        return SKIP
    for f in files:
        try:
            hlsl = hlsl_emit.emit(f, check=True)
        except (hlsl_emit.EmitterError, sigdiff.ContainerError,
                fssm_bindings.FormatError) as ex:
            counts["emitter refused (interface)"] += 1
            reasons[str(ex).split("(")[0][:52]] += 1
            continue
        if hlsl_emit.WITHHELD in hlsl:
            # the interface emitted, the body did not: no entry point to compile,
            # so this is a body-coverage gap, not a compiler failure
            counts["emitter refused (body)"] += 1
            reasons[hlsl.split(hlsl_emit.WITHHELD, 1)[1]
                    .split("not modelled")[0].strip()[:52]] += 1
            continue
        blob, _ = compile_hlsl(*tc, hlsl)
        if blob is None:
            counts["dxc failed"] += 1
            continue
        rep = sigdiff.diff_containers(sigdiff.parse_container(blob),
                                      sigdiff.parse_container(f))
        counts["interface match" if rep["interface_match"] else
               "interface differs"] += 1
        if not quiet and not rep["interface_match"]:
            print("  differs: %s" % f)
    total = sum(counts.values())
    print("swept %d containers" % total)
    for k in ("interface match", "interface differs", "dxc failed",
              "emitter refused (body)", "emitter refused (interface)"):
        if counts[k]:
            print("  %-28s %d (%.0f%%)" % (k, counts[k], 100.0 * counts[k] / max(total, 1)))
    for r, n in reasons.most_common(6):
        print("    stopped on: %-52s %d" % (r, n))
    return 0 if counts["interface match"] else 1


def selftest():
    assert zpath("/tmp/x") == "Z:\\tmp\\x", zpath("/tmp/x")
    tc = toolchain()
    assert tc is None or len(tc) == 3
    print("phase1_close selftest: ok")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    if "--sweep" in argv:
        i = argv.index("--sweep")
        root = argv[i + 1] if i + 1 < len(argv) else os.path.join(ROOT, "artifacts")
        limit = int(argv[argv.index("--limit") + 1]) if "--limit" in argv else None
        return sweep(root, limit, quiet="--verbose" in argv)
    rest = [a for a in argv if not a.startswith("-")]
    if not rest:
        print(__doc__)
        return 2
    try:
        return close(rest[0], verbose="--verbose" in argv)
    except hlsl_emit.EmitterError as ex:
        print("emitter refused: %s" % ex, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
