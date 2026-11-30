#!/usr/bin/env python3
"""Generate the console extension vtable blocks from console_slots.json.

The console runtime does not declare ID3D12DeviceX-style interfaces: it appends
its extension methods to the existing vtables, so a method's *position* is part
of the ABI. This repo previously declared them in its own order, which put
CreateCommandQueueX at slot 0 where the console has it at slot 4.

console_slots.json records the recovered order. For each interface this tool
writes two files into --out:

  gen_<struct>_decl.inc   declarations in slot order, included inside the
                          derived interface struct in console_extensions.h
  gen_<struct>_impl.inc   refusing implementations for every slot this layer
                          does not implement by hand, included inside the
                          wrapper class in wrap.cpp

A slot carrying a "signature" is implemented by hand; it is declared here with
that real signature but no implementation is emitted. Every other slot declares
`(...)` and refuses: on x64 the caller cleans the stack and the stub reads no
arguments, so an unknown parameter list is safe, while the slot index and the
return kind -- the parts that actually matter -- stay exact.

`classify()` is the single place that decides which slot is refused, and
tools/notimpl_census.py imports it rather than re-deriving the rule: a second
copy of this logic is how the count in docs/ would drift from the code.

Generated files; do not edit them.
"""
import argparse
import json
import os
import sys

# Return types the console uses that this repo cannot include a declaration for.
# Each is a 4-byte enum/flags value, so UINT matches its width exactly.
RET_MAP = {"D3D12XBOX_DEBUG_FLAGS": "UINT"}


def _depth(by_struct, name):
    """Distance from the base of the inheritance chain (0 == base-most)."""
    d, cur, seen = 0, name, set()
    while cur in by_struct and cur not in seen:
        seen.add(cur)
        cur = by_struct[cur].get("pc_base", "")
        if cur in by_struct:
            d += 1
    return d


def canonical_owner(ifaces):
    """Map name -> (repo_struct, slot) for the base-most declaration.

    The console appends shared methods to more than one vtable, so the same name
    can be declared by several interfaces. The override belongs to the base-most
    declaration, because that is where the vtable slot actually lives. Picking by
    file order instead made the logged slot index a function of the order of this
    JSON: reordering it would have named the wrong console API at runtime.
    """
    by_struct = {i["repo_struct"]: i for i in ifaces}
    canonical = {}
    for iface in ifaces:
        for s in iface["slots"]:
            cur = canonical.get(s["name"])
            if cur is None or _depth(by_struct, iface["repo_struct"]) < _depth(by_struct, cur[0]):
                canonical[s["name"]] = (iface["repo_struct"], s["slot"])
    return canonical


def classify(data):
    """Decide, per slot, whether the layer implements it or refuses it.

    kind is one of:
      hand       the slot carries a real signature; wrap.cpp implements it;
      inherited  declared here but owned by a base interface, whose override
                 covers it -- not a separate refusal;
      refused    a generated stub that logs the slot index and returns
                 E_NOTIMPL.
    """
    ifaces = data["interfaces"]
    canonical = canonical_owner(ifaces)
    out = []
    for iface in ifaces:
        base = iface.get("abs_base")
        rows = []
        for s in iface["slots"]:
            if "signature" in s:
                kind = "hand"
            elif canonical[s["name"]] != (iface["repo_struct"], s["slot"]):
                kind = "inherited"
            else:
                kind = "refused"
            rows.append({
                "slot": s["slot"],
                # Absolute vtable position, which is what a title's call site
                # shows and what a crash report quotes. Falls back to the block
                # index when the base has not been recorded.
                "abs_slot": (base + s["slot"]) if base is not None else s["slot"],
                "name": s["name"],
                "ret": RET_MAP.get(s["ret"], s["ret"]),
                "params": s.get("signature", "..."),
                "comment": s.get("comment"),
                "kind": kind,
            })
        out.append({"repo_struct": iface["repo_struct"],
                    "pc_base": iface["pc_base"],
                    "abs_base": base,
                    "slots": rows})
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--slots", default=None, help="console_slots.json")
    ap.add_argument("--out", required=True, help="output directory")
    a = ap.parse_args()

    src = a.slots or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                  "..", "components", "extension-wrapper",
                                  "console_slots.json")
    data = json.load(open(src))
    os.makedirs(a.out, exist_ok=True)

    total = refused = 0
    for iface in classify(data):
        tag = iface["repo_struct"].lower()
        decl = ["// Generated by tools/gen_console_slots.py -- do not edit.",
                "// Slot order is the ABI: each method sits at the index the",
                "// console runtime gives it. Do not reorder these.",
                f"// {iface['repo_struct']}: {len(iface['slots'])} appended slots "
                f"after the {iface['pc_base']} vtable."]
        impl = ["// Generated by tools/gen_console_slots.py -- do not edit."]

        for s in iface["slots"]:
            total += 1
            ret, params = s["ret"], s["params"]
            # The console's own enum types are not shippable here; this one is a
            # 4-byte flags value, so UINT carries it with the same width.
            if s["comment"]:
                decl.append(f"    // slot {s['abs_slot']}: {s['comment']}")
            decl.append(f"    virtual {ret} STDMETHODCALLTYPE {s['name']}({params}) = 0;")
            if s["kind"] != "refused":
                continue
            refused += 1
            if ret == "HRESULT":
                body = f"        return refuse_slot({s['abs_slot']});"
            elif ret == "void":
                body = f"        refuse_slot({s['abs_slot']});"
            else:
                body = f"        refuse_slot({s['abs_slot']});\n        return 0;"
            impl += ["", f"    // slot {s['abs_slot']} (block +{s['slot']})",
                     f"    {ret} STDMETHODCALLTYPE {s['name']}(...) override {{",
                     body, "    }"]

        open(os.path.join(a.out, f"gen_{tag}_decl.inc"), "w").write("\n".join(decl) + "\n")
        open(os.path.join(a.out, f"gen_{tag}_impl.inc"), "w").write("\n".join(impl) + "\n")

    print(f"gen_console_slots: {total} slots, {refused} refused, "
          f"{total - refused} hand-implemented")
    return 0


if __name__ == "__main__":
    sys.exit(main())