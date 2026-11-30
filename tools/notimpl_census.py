#!/usr/bin/env python3
"""notimpl_census -- every place this layer refuses a call, counted.

AGENTS.md §4 grades each shim call real / recorded / refused. A refusal is only
honest if it is *visible*: the doc must not claim more coverage than the code
has, and a count that is typed by hand drifts the moment a slot is implemented.
This tool derives the numbers from the tree and prints the table that
docs/notimpl-census.md carries, so the doc is regenerated rather than retyped.

What it counts, per module:

  slots   console extension vtable positions the generator stubs out. The rule
          lives in tools/gen_console_slots.py (classify) and is imported, not
          re-implemented: two copies of that rule is how the count drifts.
  direct  `return E_NOTIMPL` statements -- a real HRESULT the caller can see.
  exports named refusals from the ...REFUSE... macros -- one function each.
  logged  a refusal that only writes a log line (void methods cannot return an
          HRESULT, so the log *is* the signal).

    tools/notimpl_census.py [--list] [--json]

Stdlib only. Exits 0 always: this is a census, not a gate; the gate asserts the
documented totals (tests/test_tools.py).
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from gen_console_slots import classify  # noqa: E402  (same rule as the generator)
import gen_vtable_order  # noqa: E402  (this is where the console-only slots are counted)

SLOTS_JSON = os.path.join(ROOT, "components", "extension-wrapper", "console_slots.json")

# Modules whose refusals live in hand-written source, keyed by the directory
# name under components/. The console slot block is handled separately.
SRC_ROOTS = ("components", "tests")

DIRECT = re.compile(r"\breturn\s+k?E_NOTIMPL\b|:\s*k?E_NOTIMPL\b")
MACRO = re.compile(r"\b(REFUSE_HR|REFUSE_U32|SCARAB_XG_REFUSE)\(\s*([A-Za-z_]\w*)\s*\)")
# A method-level refusal through a shared helper: `return refused("CreateQueue")`.
NAMED = re.compile(r"\breturn\s+(?:refuse\w*|refused)\s*\(\s*\"([^\"]+)\"")
# An explicit exported refusal: `... WINAPI Name(...) { return refuse_u32("Name"); }`
EXPLICIT_EXPORT = re.compile(r"\bWINAPI\s+(\w+)\s*\(.*\breturn\s+refuse\w*\(")
# A local helper definition, not a site: `static HRESULT refuse(const char* name)`
# or `HRESULT refused(const char* what)`. Call sites contain `;` or a leading
# `return`, so neither matches.
HELPER_DEF = re.compile(r"^\s*(?:static\s+)?(?!return\b)[\w\s\*]+?(\b\w*refus\w*|\brefused)\s*\([^;]*$")
ASSERTED = re.compile(r"[!=]=\s*k?E_NOTIMPL\b")
SKIP_DIRS = {"third_party", "build"}


def console_census():
    data = json.load(open(SLOTS_JSON))
    total = refused = 0
    per_iface = []
    for iface in classify(data):
        n = sum(1 for s in iface["slots"] if s["kind"] == "refused")
        total += len(iface["slots"])
        refused += n
        per_iface.append({"struct": iface["repo_struct"],
                          "pc_base": iface["pc_base"],
                          "slots": len(iface["slots"]),
                          "refused": n,
                          "names": [s["name"] for s in iface["slots"]
                                    if s["kind"] == "refused"]})
    # Console slots the PC header has no method for at all: generated refusal
    # thunks, so no hand-written `return E_NOTIMPL` exists for the census to see.
    # They are entry points all the same, and counted from the same committed
    # table the generator uses (docs/console-graphics-list.tsv).
    holes = gen_vtable_order.compute()[3]
    if holes:
        per_iface.append({"struct": "ID3D12GraphicsCommandListX"
                                    " (console-only slots)",
                          "pc_base": "none",
                          "slots": len(holes),
                          "refused": len(holes),
                          "names": [name for _, name, _ in holes]})
        total += len(holes)
        refused += len(holes)
    return {"total": total, "refused": refused, "interfaces": per_iface}


def scan_sources():
    """Walk hand-written sources and bucket refusal sites by component.

    Buckets, in the order they are tested per line:
      exports   a macro invocation or an explicit `WINAPI` refusal -- one
                exported function each;
      named     a call to a local refusal helper with a name literal (the
                helper is shared, so this is the method-level count);
      direct    `return E_NOTIMPL` or a `: E_NOTIMPL` ternary arm that is not
                inside a shared helper;
      asserted  a gate comparing an HRESULT against E_NOTIMPL -- a refusal the
                tests *require*, not one the layer performs;
      logged    a refusal that only writes a log line (void methods cannot
                return an HRESULT, so the log is the signal).
    """
    mods = {}
    for root in SRC_ROOTS:
        base = os.path.join(ROOT, root)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
            for fn in sorted(filenames):
                if not fn.endswith((".c", ".cpp", ".h")):
                    continue
                path = os.path.join(dirpath, fn)
                rel = os.path.relpath(path, ROOT)
                component = getattr_component(rel)
                lines = open(path, errors="replace").read().splitlines()
                # A file that never mentions E_NOTIMPL has no refusals of this
                # kind: its `refuse()` helper means something else (a corrupt
                # cache file), and counting those would inflate the census.
                mentions_notimpl = "E_NOTIMPL" in "\n".join(lines)
                helper_open = False
                for idx, line in enumerate(lines):
                    lineno = idx + 1
                    stripped = line.strip()
                    site = {"file": rel, "line": lineno, "text": stripped}
                    # Track whether the cursor is inside a shared refusal helper:
                    # its single `return E_NOTIMPL` is not a method-level site.
                    if not line[:1].isspace() and line[:1]:
                        helper_open = HELPER_DEF.match(line) is not None
                    m = MACRO.search(line)
                    if m and not stripped.startswith("#"):
                        # The macro invocation carries no E_NOTIMPL text; each
                        # expansion is one exported function that refuses.
                        bucket(mods, component, "exports", site | {"name": m.group(2)})
                        continue
                    m = EXPLICIT_EXPORT.search(line)
                    if m and not stripped.startswith("#"):
                        bucket(mods, component, "exports", site | {"name": m.group(1)})
                        continue
                    if HELPER_DEF.match(line):
                        continue  # the shared refusal helper, counted by its callers
                    mn = NAMED.search(line)
                    if mn and "E_NOTIMPL" not in line and mentions_notimpl:
                        # `return refused("CreateQueue")` -- a named refusal
                        # through a shared helper.
                        bucket(mods, component, "named",
                               site | {"name": mn.group(1)})
                        continue
                    if "E_NOTIMPL" not in line:
                        continue
                    # A trailing comment is not a site: `call(...); // E_NOTIMPL path`.
                    cut = line.find("//")
                    if cut != -1 and "E_NOTIMPL" not in line[:cut]:
                        continue
                    if stripped.startswith(("//", "*", "/*", "#")):
                        continue  # comments and macro definitions are not sites
                    if stripped.startswith("constexpr") and "return" not in line:
                        continue  # the kE_NOTIMPL constant
                    if component == "tests" or ASSERTED.search(line):
                        bucket(mods, component, "asserted", site)
                    elif DIRECT.search(line):
                        if helper_open or in_helper_body(lines, idx):
                            continue  # the helper's own `return E_NOTIMPL`
                        bucket(mods, component, "direct", site)
                    else:
                        bucket(mods, component, "logged", site)
    return mods


def in_helper_body(lines, idx):
    """True when the return belongs to a shared refusal helper.

    Look back a few lines for `static ... refuse*(` with no closing brace: the
    helpers are all short, and counting their single return as a method-level
    refusal would inflate the module's number by one.
    """
    for back in range(1, 4):
        if idx - back < 0:
            break
        prev = lines[idx - back]
        if HELPER_DEF.match(prev):
            return True
        if "}" in prev:
            break
    return False


def getattr_component(rel):
    parts = rel.split(os.sep)
    if parts[0] == "components" and len(parts) > 1:
        return "components/" + parts[1]
    return parts[0]


def bucket(mods, component, kind, site):
    mods.setdefault(component, {"direct": [], "exports": [], "named": [],
                                "logged": [], "asserted": []})[kind].append(site)


def census():
    return {"console": console_census(), "modules": scan_sources()}


def render(c):
    rows = []
    con = c["console"]
    for i in con["interfaces"]:
        rows.append(("extension-wrapper: " + i["struct"], i["refused"],
                     f"generated slot stubs ({i['slots']} slots)"))
    for name, m in sorted(c["modules"].items()):
        n = len(m["direct"]) + len(m["exports"]) + len(m["named"])
        forms = []
        if m["exports"]:
            forms.append(f"{len(m['exports'])} exported stub")
        if m["direct"]:
            forms.append(f"{len(m['direct'])} return")
        if m["named"]:
            forms.append(f"{len(m['named'])} named refusal")
        if m["logged"]:
            forms.append(f"{len(m['logged'])} log-only")
        if m["asserted"]:
            forms.append(f"{len(m['asserted'])} gate assertion")
        if not n and not m["logged"] and not m["asserted"]:
            continue
        rows.append((name, n, ", ".join(forms)))

    out = ["| Module | Refused entry points | Form |", "|---|---:|---|"]
    for name, n, form in rows:
        out.append(f"| {name} | {n} | {form} |")
    direct = sum(len(m["direct"]) for m in c["modules"].values())
    exports = sum(len(m["exports"]) for m in c["modules"].values())
    named = sum(len(m["named"]) for m in c["modules"].values())
    logged = sum(len(m["logged"]) for m in c["modules"].values())
    asserted = sum(len(m["asserted"]) for m in c["modules"].values())
    out.append(f"| **total** | **{con['refused'] + direct + exports + named}** | "
               f"{con['refused']} slots, {exports} exports, {direct} returns, "
               f"{named} named refusals |")
    out.append("")
    out.append(f"Not entry points: {logged} log-only refusals (void methods), "
               f"{asserted} gate assertions that *require* a refusal.")
    return "\n".join(out)


def names(c):
    """Every refused name, one per line, for the appendix."""
    out = []
    for i in c["console"]["interfaces"]:
        out.append(f"## {i['struct']} ({i['refused']}/{i['slots']} refused, after {i['pc_base']})")
        out += ["  " + n for n in i["names"]]
    for mod, m in sorted(c["modules"].items()):
        named = [s["name"] for s in m["exports"]]
        if named:
            out.append(f"## {mod} exports")
            out += ["  " + n for n in named]
        if m["direct"]:
            out.append(f"## {mod} returns")
            out += [f"  {s['file']}:{s['line']}" for s in m["direct"]]
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true", help="also print every refused name")
    ap.add_argument("--json", action="store_true", help="machine-readable census")
    a = ap.parse_args()
    c = census()
    if a.json:
        print(json.dumps(c, indent=2))
        return 0
    print(render(c))
    if a.list:
        print()
        print(names(c))
    return 0


if __name__ == "__main__":
    sys.exit(main())