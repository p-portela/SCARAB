#!/usr/bin/env python3
"""G10: the launcher maps a PE, binds its imports, runs TLS and the entry point.

Two runs:
  * a fixture PE built by this tree (always): one app-local import and one TLS
    callback, so the whole map -> bind -> callbacks -> entry path is proven from
    a clean clone;
  * the title's own exe (skipped 77 if the artifacts are absent), twice: once
    with --list, where the real 68-module, 587-import image must map and every
    non-audio import must bind through our shims; and once for real, where the
    title must execute past its entry point and call into those shims. Listing
    an image proves it binds; only running it proves it starts.

Usage: test_loader.py [launcher] scarab_launch.exe loader_fixture.exe \
           xmem.dll d3d12_xs.dll [title.exe [tools_dir [xgameruntime.dll [gameinput.dll]]]]
  launcher is SCARAB_TEST_LAUNCHER (empty on Windows, "wine" elsewhere).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import pathlib
import shutil
import subprocess
import sys

launcher = sys.argv[1].strip() if len(sys.argv) > 1 else ""
args = sys.argv[2:]
if len(args) < 4:
    print("SKIP usage: test_loader.py <launcher> <launch.exe> <fixture.exe> <xmem.dll> <d3d12_xs.dll> [title.exe]")
    sys.exit(77)

fails = []
def check(ok, what, detail=""):
    print(("  ok   " if ok else "  FAIL ") + what + (("  -- " + detail) if detail and not ok else ""))
    if not ok:
        fails.append(what)


def run(cmd, cwd, timeout=300, headless=False):
    full = ([launcher] if launcher else []) + [str(x) for x in cmd]
    # A --list pass needs no window; running a title does. Give it a private X
    # server when the environment has none, so the gate works headless.
    if headless and not os.environ.get("DISPLAY") and shutil.which("xvfb-run"):
        full = ["xvfb-run", "-a"] + full
    try:
        # stdin=DEVNULL matters: the title deliberately raises int3, and on Wine
        # that starts winedbg, which blocks reading the stdin it inherited. Left
        # attached, the run hangs to the timeout and this gate reports a false
        # "did not terminate" for a title that exits immediately.
        return subprocess.run(full, cwd=cwd, capture_output=True, text=True,
                              timeout=timeout, stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return None
    # Anything else (missing binary, bad argv, permissions) is a defect in the
    # harness: let it raise rather than launder it into a "SKIP" below.


# --- the fixture -----------------------------------------------------------
def fixture():
    launch_exe, fixture_exe = (pathlib.Path(p) for p in args[:2])
    if not launch_exe.exists() or not fixture_exe.exists():
        print(f"SKIP launcher/fixture not built ({launch_exe}, {fixture_exe})")
        return 77
    r = run([launch_exe, "--deps", fixture_exe.parent, fixture_exe], fixture_exe.parent)
    if r is None:
        # run() returns None only on timeout, and a hang in our own fixture is a
        # defect, not a gap in the environment.
        print("FAIL the fixture did not terminate (hang or timeout)")
        return 1
    out = r.stdout
    check(r.returncode == 0, "fixture process exit 0", f"exit={r.returncode} {r.stderr[-200:]}")
    check("tls=yes" in out, "the image is seen to have TLS", out[:300])
    check("FIXTURE_TLS" in out, "the TLS callback ran")
    check("FIXTURE_DEP=7" in out, "the app-local import bound (not stubbed)")
    check("FIXTURE_LARGE_PAGES=1" in out, "a large-page request still gets memory")
    # The title reads its TLS block as gs:[0x58] and assumes slot 0. The launcher
    # repoints slot 0 per thread; these check that slot 0 points at that thread's
    # own title block in the entry thread and in a CreateThread thread.
    check("FIXTURE_TLS_MAIN=1" in out, "slot 0 points at the title block in the entry thread",
          out[:400])
    check("FIXTURE_TLS_THREAD=1" in out,
          "slot 0 points at that thread's title block in a CreateThread thread", out[:400])
    check("FIXTURE_ENTRY" in out, "the entry point ran")
    check("0 stubbed" in out, "nothing in the fixture needed a stub", out[:300])
    return 0


# --- the title -------------------------------------------------------------
def dep_dirs():
    """Every directory that can satisfy one of the title's imports: this build's
    shim components, the artifacts tree the title came from, and the GDK's
    Scarlett bin when one is present. Repeated --deps, so the loader searches
    them ahead of the system directories."""
    xmem = pathlib.Path(args[2])
    dirs = [xmem.parent, pathlib.Path(args[3]).parent]
    for d in sorted(xmem.parent.parent.glob("*")):
        if d.is_dir() and any(d.glob("*.dll")) and d not in dirs:
            dirs.append(d)
    art = pathlib.Path(args[4]).parent.parent
    if art.is_dir():
        dirs.append(art)
    gdk = os.environ.get("SCARAB_GDK_ROOT")
    for d in (pathlib.Path(gdk).glob("*/GXDK/bin/Scarlett") if gdk else []):
        if d.is_dir():
            dirs.append(d)
    return [x for d in dirs for x in ("--deps", str(d))]


def title():
    xmem, d3d12 = (pathlib.Path(p) for p in args[2:4])
    game = pathlib.Path(args[4]) if len(args) > 4 else None
    if game is None or not game.exists():
        # 77, not 0: an absent title means this check did not run, and a pass
        # would report coverage that never happened.
        print("SKIP the title exe is not present (artifacts)")
        return 77
    if not xmem.exists() or not d3d12.exists():
        print("SKIP xmem.dll / d3d12_xs.dll not built")
        return 77
    r = run([pathlib.Path(args[0]), "--list", *dep_dirs(), game], xmem.parent)
    if r is None:
        print("FAIL the title did not terminate while listing (hang or timeout)")
        return 1
    out = r.stdout
    check(r.returncode == 0, "the title's PE maps and binds", f"exit={r.returncode} {r.stderr[-300:]}")
    check("modules=68" in out, "68 import modules parsed")
    check("imports 587:" in out, "587 imports parsed")
    check("tls=yes" in out, "the title's TLS directory is seen")
    # Our shims must resolve; the console-only DLLs must be named, not silent.
    check("stub xmem.dll!" not in out, "xmem.dll resolves through our shim")
    check("stub d3d12_xs.dll!" not in out, "d3d12_xs.dll resolves through our bridge")
    stubbed = {ln.split("stub ", 1)[1].split("!")[0]
               for ln in out.splitlines() if "stub " in ln and "!" in ln}
    # Nothing should be left anonymous. The audio modules used to be, because
    # nothing implemented them; they now bind to named shims that refuse with a
    # real HRESULT, which is a different thing from vanishing into a stub.
    check(not stubbed, "every import binds or is named by a shim", str(sorted(stubbed)))
    # "It bound" is not the same as "it bound to ours": the vendor's own
    # d3d12_xs.dll sits in the artifacts tree next to the title, so a name-only
    # check would pass while the wrapper was never loaded at all.
    resolved = {}
    for ln in out.splitlines():
        if "module " in ln and " from " in ln:
            mod, path = ln.split("module ", 1)[1].split(" from ", 1)
            resolved[mod.strip().lower()] = path.strip()
    check("runtime-bridge" in resolved.get("d3d12_xs.dll", ""),
          "d3d12_xs.dll resolved from our bridge, not the vendor copy",
          resolved.get("d3d12_xs.dll", "no path reported"))
    check("memory-adapter" in resolved.get("xmem.dll", ""),
          "xmem.dll resolved from our shim",
          resolved.get("xmem.dll", "no path reported"))
    for mod in ("chad.dll", "xapu.dll", "acphal.dll"):
        check("audio-shim" in resolved.get(mod, ""),
              f"{mod} resolved from our audio shim",
              resolved.get(mod, "no path reported"))
    return 0


def title_runs():
    """The title must actually execute. --list proves an image binds; only
    running it proves it starts, reaches our shims and gets as far as its own
    first fault. Faulting here is the current known state and is reported, not
    failed -- a hang or a run that never touches a shim is what fails."""
    xmem = pathlib.Path(args[2])
    game = pathlib.Path(args[4])
    r = run([pathlib.Path(args[0]), *dep_dirs(), game], xmem.parent,
            timeout=120, headless=True)
    if r is None:
        # A hang is a defect, not a gap in the environment: the docstring above
        # says so, and returning 0 here made the run look verified.
        print("FAIL the title did not terminate (hang or timeout)")
        return 1
    out = r.stdout + r.stderr
    check("gameinput: GameInputCreate" in out,
          "the running title calls our GameInput shim", out[-400:])
    # The user family is implemented now, so the evidence is the answered call, not
    # the GUID refusal that used to stand in for it.
    check("xgameruntime: XUserRegisterForChangeEvent" in out,
          "the running title initialises the GDK user family", out[-400:])
    faults = [ln.strip() for ln in out.splitlines() if "scarab_launch: fault" in ln]
    check(bool(faults) or r.returncode == 0, "the run terminates")
    if faults:
        print(f"  note first fault (expected today): {faults[0]}")
    return 0


# --- gameinput.dll's export surface ---------------------------------------
def gameinput_surface():
    gi = pathlib.Path(args[7]) if len(args) > 7 else None
    tools = pathlib.Path(args[5]) if len(args) > 5 else None
    if gi is None or tools is None or not gi.exists() or not tools.exists():
        print("SKIP gameinput.dll or tools/ not present")
        return 77
    sys.path.insert(0, str(tools))
    from peinfo import PE
    names = {n for n, _o, _r in PE(str(gi)).exports()["names"]}
    want = {"GameInputCreate"}
    missing = want - names
    check(not missing, "gameinput.dll exports GameInputCreate", str(sorted(missing)))
    return 0


# --- xmem.dll's export surface ---------------------------------------------
def xmem_surface():
    xmem = pathlib.Path(args[2]) if len(args) > 2 else None
    tools = pathlib.Path(args[5]) if len(args) > 5 else None
    if xmem is None or tools is None or not xmem.exists() or not tools.exists():
        print("SKIP xmem.dll or tools/ not present")
        return 77
    sys.path.insert(0, str(tools))
    from peinfo import PE
    names = {n for n, _o, _r in PE(str(xmem)).exports()["names"]}
    want = {
        "XMemAlloc", "XMemAllocDefault", "XMemFree", "XMemFreeDefault",
        "XMemVirtualAlloc", "XMemVirtualQuery", "XMemGetWorkingSetStatistics",
        "XMemAllocatePhysicalPages", "XMemFreePhysicalPages", "XMemMapPhysicalPages",
        "XMemMapPhysicalPagesScatter", "XMemTransferMemory", "XMemIsToolsMemAvailable",
        "XMemSetAllocationHooks", "XMemGetAllocationStatistics",
        "XMemGetAllocationHysteresis", "XMemSetAllocationHysteresis",
        "XMemMakeTag", "XMemPreallocateFreeSpace", "XMemGetWin32HeapStatistics",
    }
    missing = want - names
    check(not missing, "xmem.dll exports the full documented surface", str(sorted(missing)))
    return 0


# --- xgameruntime.dll's export surface --------------------------------------
def gdk_surface():
    gdk = pathlib.Path(args[6]) if len(args) > 6 else None
    tools = pathlib.Path(args[5]) if len(args) > 5 else None
    if gdk is None or tools is None or not gdk.exists() or not tools.exists():
        print("SKIP xgameruntime.dll or tools/ not present")
        return 77
    sys.path.insert(0, str(tools))
    from peinfo import PE
    names = {n for n, _o, _r in PE(str(gdk)).exports()["names"]}
    want = {"InitializeApiImpl", "InitializeApiImplEx", "InitializeApiImplEx2", "QueryApiImpl",
            "UninitializeApiImpl", "XErrorReport", "XGameRuntimeInitialize",
            "XGameUiShowPlayerProfileCardAsync", "XGameUiShowTextEntryAsync"}
    missing = want - names
    check(not missing, "xgameruntime.dll exports the GDK bootstrap the title resolves", str(sorted(missing)))
    return 0


rc = fixture()
if rc == 0:
    xmem_surface()
    gdk_surface()
    gameinput_surface()
if rc == 0:
    rc = title()
if rc == 0:
    rc = title_runs()
for f in fails:
    print(f"FAILED: {f}")
sys.exit(rc if rc else (1 if fails else 0))
