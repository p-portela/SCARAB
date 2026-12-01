#!/usr/bin/env python3
"""G20: a build must name the commit it was made from.

Why this is a gate and not a log line: a title report that does not name its
build cannot be acted on -- "it crashed" from an unknown commit is a session
spent establishing which code ran. Baking the commit in (tools/gen_build_info.py)
only helps if the baked value is *true*, so this checks the two things that can
silently rot:

  * the generated header agrees with the repository it was generated from --
    the short sha and the dirty flag, using the same `status
    --untracked-files=no` notion the generator uses; and
  * the built launcher actually carries it -- running `scarab_launch --version`
    and reading the sha back out of the running binary, not out of the file the
    generator wrote. A header that never reached the compile is the failure mode
    this half exists to catch.

It also checks the *translator* hash the shader cache keys its invalidation on
(Phase E): the header must equal a fresh digest of the translator's sources, and
that digest must move when a source it covers moves.

Skips (77) with no git checkout: a source tarball has no commit to name, and a
fake one would be worse than none.

Usage: test_build_info.py [launcher] <scarab_build_info.h> <scarab_launch.exe>
  launcher is SCARAB_TEST_LAUNCHER (empty on Windows, "wine" elsewhere).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import pathlib
import re
import subprocess
import sys

launcher = sys.argv[1].strip() if len(sys.argv) > 3 else ""
header = pathlib.Path(sys.argv[-2])
exe = pathlib.Path(sys.argv[-1])
repo = pathlib.Path(__file__).resolve().parent.parent

fails = []


def check(ok, what, detail=""):
    print(("  ok   " if ok else "  FAIL ") + what
          + (("  -- " + detail) if detail and not ok else ""))
    if not ok:
        fails.append(what)


def git(*args):
    out = subprocess.run(["git", "-C", str(repo)] + list(args),
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if out.returncode != 0:
        return None
    return out.stdout.decode("utf-8", "replace").strip()


# --- what the source says, if it is a git checkout at all ------------------
full = git("rev-parse", "HEAD")
if not full:
    print("SKIP no git checkout here - no commit to bake or to check against")
    sys.exit(77)
short = git("rev-parse", "--short", "HEAD") or full[:12]
# Same dirty notion as the generator and `git describe --dirty`: tracked files
# only, so an untracked scratch file does not fail the build's identity.
dirty = bool(git("status", "--porcelain", "--untracked-files=no"))
expected_id = short + ("-dirty" if dirty else "")

# --- what the generated header says ---------------------------------------
if not header.exists():
    print(f"SKIP {header} not generated - the build did not run the generator")
    sys.exit(77)
text = header.read_text(encoding="utf-8")


def macro(name):
    m = re.search(r'^#define\s+%s\s+"([^"]*)"' % name, text, re.M)
    return m.group(1) if m else None


hdr_id = macro("SCARAB_BUILD_ID")
hdr_short = macro("SCARAB_BUILD_COMMIT_SHORT")
hdr_commit = macro("SCARAB_BUILD_COMMIT")

check(hdr_id is not None, "the header defines SCARAB_BUILD_ID")
check(hdr_short == short,
      "the header's short sha is this checkout's",
      f"header={hdr_short} git={short}")
check(hdr_commit == full,
      "the header's full sha is this checkout's",
      f"header={hdr_commit} git={full}")
check(hdr_id == expected_id,
      "the header's id matches the tree (sha, and dirty when dirty)",
      f"header={hdr_id} expected={expected_id}")

# --- the translator identity the cache keys its invalidation on -------------
# The shader cache refuses a cache written by a different translator, and that
# only works if the value is a *true* digest of the translator's sources. So:
# the header must agree with a fresh computation, and the digest must actually
# move when a source it covers moves -- on a throwaway tree, never the checkout.
sys.path.insert(0, str(repo / "tools"))
import gen_build_info as gbi  # noqa: E402

m = re.search(r"^#define\s+SCARAB_TRANSLATOR_HASH\s+0x([0-9a-fA-F]+)", text, re.M)
hdr_thash = int(m.group(1), 16) if m else None
fresh = gbi.translator_hash(str(repo))
check(hdr_thash is not None, "the header defines SCARAB_TRANSLATOR_HASH")
check(hdr_thash == fresh,
      "the header's translator hash is a fresh digest of the translator sources",
      f"header={hdr_thash} fresh={fresh}")

import tempfile  # noqa: E402
import pathlib as _pathlib  # noqa: E402

with tempfile.TemporaryDirectory() as td:
    src = _pathlib.Path(td) / "components" / "shader-bridge" / "src"
    src.mkdir(parents=True)
    srcf = src / "translator.cpp"
    srcf.write_text("int v = 1;\n", encoding="utf-8")
    before = gbi.translator_hash(td)
    srcf.write_text("int v = 2;\n", encoding="utf-8")
    after = gbi.translator_hash(td)
    again = gbi.translator_hash(td)
check(before != after, "editing a translator source moves the translator hash")
check(after == again, "the translator hash is a pure function of the sources")

# --- what the built binary says -------------------------------------------
if not exe.exists():
    check(False, "the launcher was built", f"{exe} is missing")
else:
    cmd = ([launcher] if launcher else []) + [str(exe), "--version"]
    try:
        r = subprocess.run(cmd, cwd=exe.parent, capture_output=True,
                           text=True, timeout=180)
        out = (r.stdout or "") + (r.stderr or "")
    except Exception as exc:  # noqa: BLE001
        check(False, "the launcher --version ran", str(exc))
    else:
        check(r.returncode == 0, "the launcher --version exited 0",
              f"exit={r.returncode}")
        # "scarab_launch <id>" on stdout, read back from the running binary.
        check(("scarab_launch %s" % expected_id) in out,
              "the launcher reports the commit it was built from",
              f"expected 'scarab_launch {expected_id}' in: {out.strip()[:200]!r}")

if fails:
    print(f"G20 build identity: {len(fails)} check(s) failed")
    sys.exit(1)
print(f"G20 build identity: ok ({expected_id})")
sys.exit(0)
