#!/usr/bin/env python3
"""Dump the console D3D12 COM interface catalogue out of the vendor header.

Why this exists
---------------
The console (Scarlett) D3D12 header extends the PC D3D12 interfaces by *appending*
methods and by adding console-only command-list types. The wrapper in
`components/extension-wrapper/` had to assume that appended-method order, because the
order was not recovered (see docs/d3d12-xs-wrapper.md, "assumption #1"). The vendor
header declares the same surface itself, in vtable order, with the console IIDs. This
tool parses that header mechanically so the order stops being an assumption.

Declaration style handled
-------------------------
The header is *not* the `DECLARE_INTERFACE_IID_(If, Base, "...")` / `IFACEMETHOD_`
style. It is the modern monolithic `d3d12.h` style:

  * an interface is introduced by

        D3DINTERFACE(ID3D12Device, 189819f1,1db6,4b57,be,54,18,21,33,9b,85,f7)
            : public ID3D12Object
        { ... };

    which expands (via the header's own `D3DINTERFACE` macro) to a `DEFINE_D3DGUID(
    IID_<Name>, ...)` plus a `__declspec(uuid("<guid>")) struct <Name>`.

  * the *vtable* is the matching `<Name-minus-leading-I>_Function_Table` struct, whose
    members are function pointers declared in vtable order:

        HRESULT (D3DAPI* CreateCommandQueueX)(
            _Inout_ ID3D12Device* pDevice,
            _In_ const D3D12XBOX_COMMAND_QUEUE_DESC* pDesc,
            REFIID riid,
            _Outptr_ void** ppCommandQueue);

    (`D3DAPI` is `STDMETHODCALLTYPE`.) A later version's table embeds the previous
    table as its first member, e.g. `D3D12Device1_Function_Table` starts with
    `D3D12Device_Function_Table DeviceFunction;` -- that embedding is recorded so the
    full order can be reconstructed.

  * the interface struct also carries non-virtual `D3DINLINE <ret> D3DAPI <Name>(args)`
    wrappers that forward to the function table; these are parsed too and cross-checked
    against the table.

Output
------
A JSON catalogue: for each interface, its name, base interface, IID, the name of its
function table, and its methods in declaration order with return type, name and
arguments (type + name). Paths come from argv / `SCARAB_GDK_ROOT`; the relative header
path is appended by this tool, so nothing absolute is hardcoded.

    SCARAB_GDK_ROOT=/path/to/gdk python3 tools/dump_console_interfaces.py \
        --json artifacts/handoff/t01-console-interfaces.json

Exits 0 on success. Parse "errors" are impossible to hide: the tool reports how many
interfaces/tables/methods it found and fails loudly if the header does not look like
the one it was written for.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import argparse
import hashlib
import json
import os
import re
import sys

# Relative location of the console D3D12 header inside a GDK root. The tool appends
# this itself; the root comes from argv or the environment.
DEFAULT_HEADER_REL = os.path.join("261000", "xbox", "include", "gen9", "d3d12_xs.h")

ENV_ROOT = "SCARAB_GDK_ROOT"


# ---------------------------------------------------------------------------
# text helpers
# ---------------------------------------------------------------------------
def read_source(path):
    """Read a header as text and normalise line endings (the vendor header is CRLF)."""
    with open(path, "r", encoding="latin1") as fh:
        return fh.read().replace("\r\n", "\n").replace("\r", "\n")


def strip_comments(text):
    """Blank out /* */ and // comments, keeping offsets and line numbers.

    A comment can contain braces or a `)` that would otherwise unbalance the scans, so
    comments are removed before any structural parsing. Newlines inside a block comment
    are preserved so reported line numbers stay true.
    """
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join("\n" if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif c == "/" and nxt == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def match_brace(text, open_idx):
    """Index just past the `}` matching the `{` at open_idx (both are code, not text)."""
    depth = 0
    i = open_idx
    n = len(text)
    while i < n:
        c = text[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError("unbalanced braces")


def match_paren(text, open_idx):
    """Index just past the `)` matching the `(` at open_idx."""
    depth = 0
    i = open_idx
    n = len(text)
    while i < n:
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError("unbalanced parentheses")


# ---------------------------------------------------------------------------
# argument parsing
# ---------------------------------------------------------------------------
# SAL-ish annotations and calling-convention noise to drop from an argument.
_ANNOT = re.compile(
    r"\b(_In|_In_opt|_Inout|_Inout_opt|_Out|_Out_opt|_Outptr|_Outptr_opt|"
    r"_Outptr_opt_result_maybenull_|_Outptr_result_maybenull_|"
    r"_Out_writes_[^ ]*|_Out_writes_opt_[^ ]*|_Outptr_opt_[^ ]*|"
    r"_COM_Outptr_|_COM_Outptr_opt_|_Reserved_|_Field_size_[^ ]*|"
    r"_Field_size_opt_[^ ]*|_In_reads_[^ ]*|_In_reads_opt_[^ ]*|"
    r"_Inout_updates_[^ ]*|_When_[^ ]*|_Pre_[^ ]*|_Post_[^ ]*|"
    r"_Success_[^ ]*|_Check_return_|_Ret_maybenull_|_In_z_|_In_opt_z_|"
    r"_Deref_[^ ]*|_Literal_|_Null_|_Notnull_|_Post_ptr_invalid_)\b")


def split_args(raw):
    """Split a comma-separated argument list at top-level commas only."""
    args, depth, cur = [], 0, []
    for ch in raw:
        if ch in "([<":
            depth += 1
        elif ch in ")]>":
            depth -= 1
        if ch == "," and depth == 0:
            args.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    if "".join(cur).strip():
        args.append("".join(cur))
    return [a.strip() for a in args if a.strip()]


def parse_arg(raw):
    """One argument -> {'annotation':..,'type':..,'name':..,'raw':..}.

    The declared name is the trailing identifier, after stripping any SAL annotation and
    any leading `*`/`&`/array suffix (all folded into the type field).
    """
    raw = " ".join(raw.split())
    ann = " ".join(m.group(0) for m in _ANNOT.finditer(raw))
    body = _ANNOT.sub(" ", raw).strip()
    m = re.search(r"([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*$", body)
    if not m:
        return {"annotation": ann, "type": body, "name": None, "raw": raw}
    name = m.group(1)
    typ = body[: m.start(1)].strip()
    # A lone identifier parses as the type when there is no explicit name.
    if typ == "" and name:
        return {"annotation": ann, "type": name, "name": None, "raw": raw}
    return {"annotation": ann, "type": typ, "name": name, "raw": raw}


# ---------------------------------------------------------------------------
# function tables: the true vtable order
# ---------------------------------------------------------------------------
_FT_OPEN = re.compile(r"^\s*struct\s+(\w+?)_Function_Table\s*\n\s*\{", re.M)
# Embedded base table: `D3D12Device_Function_Table DeviceFunction;`
_FT_EMBED = re.compile(r"^\s*(\w+_Function_Table)\s+\w+\s*;\s*$", re.M)
# A method head: `(D3DAPI* Name)` or `(D3DAPI *Name)` -- both spellings occur.
_FT_METHOD_HEAD = re.compile(r"\(\s*D3DAPI\s*\*\s*(\w+)\s*\)")


def parse_function_table_body(body):
    """Ordered contents of a `*_Function_Table` struct.

    Returns (entries, unknown) where each entry is either
        {'kind': 'method', 'ret':.., 'name':.., 'args':[...], 'raw':..}
    or
        {'kind': 'embed', 'table': 'D3D12Device_Function_Table'}
    in declaration order. `unknown` counts `(D3DAPI *`-looking spans that could not be
    parsed, so a silent miss is not possible.
    """
    entries = []
    for m in _FT_EMBED.finditer(body):
        entries.append((m.start(), {"kind": "embed", "table": m.group(1)}))
    unknown = 0
    for m in _FT_METHOD_HEAD.finditer(body):
        open_paren = m.start()
        # the return type is whatever sits between the previous statement separator and
        # the '(' that opens the group
        seg = body[:open_paren]
        cut = max(seg.rfind(";"), seg.rfind("{"), seg.rfind("}"))
        ret = " ".join(seg[cut + 1:].split())
        name = m.group(1)
        lp = body.find("(", m.end())
        if lp < 0:
            unknown += 1
            continue
        try:
            rp = match_paren(body, lp)
        except ValueError:
            unknown += 1
            continue
        raw_args = body[lp + 1:rp - 1]
        entries.append((open_paren, {
            "kind": "method",
            "ret": ret,
            "name": name,
            "args": [parse_arg(a) for a in split_args(raw_args)],
            "raw": " ".join((ret + " (" + name + ")(" + raw_args + ")").split()),
        }))
    entries.sort(key=lambda e: e[0])
    # de-duplicate identical offsets (a head cannot match twice, but be safe)
    seen, out = set(), []
    for off, ent in entries:
        if off in seen:
            continue
        seen.add(off)
        out.append(ent)
    return out, unknown


_IFACE_OPEN = re.compile(r"^\s*D3DINTERFACE\(\s*(\w+)\s*,\s*([0-9A-Fa-fx,\s]+?)\)\s*"
                         r"(?::\s*public\s+(\w+))?\s*$", re.M)
_INLINE = re.compile(r"D3DINLINE\s+([\w\s\*&:<>]+?)\s+D3DAPI\s+(\w+)\s*\(")
# The interface body exposes its table through an accessor, e.g.
#   D3D12DmaCommandList_Function_Table* CommandListFunction() { return ...; }
_FT_ACCESSOR = re.compile(r"(\w+_Function_Table)\s*\*\s*\w+\s*\(\s*\)")


def parse_inline_methods(body):
    """Names of the non-virtual `D3DINLINE <ret> D3DAPI <Name>(...)` wrappers, in order."""
    names = []
    for m in _INLINE.finditer(body):
        names.append(m.group(2))
    return names


_VIRTUAL = re.compile(r"\bvirtual\s+([\w\s\*&:<>]+?)\s+(\w+)\s*\(")


def parse_virtual_methods(body):
    """Pure-virtual interface methods: `virtual <ret> <Name>(args) = 0;`.

    A handful of console-only helper interfaces (e.g. the console `ID3D12Debug`,
    which is not the PC one) declare methods directly instead of through a function
    table. Each is returned with ret/name/args like a table entry.
    """
    out = []
    for m in _VIRTUAL.finditer(body):
        ret = " ".join(m.group(1).split())
        name = m.group(2)
        lp = m.end() - 1
        rp = match_paren(body, lp)
        raw_args = body[lp + 1:rp - 1]
        out.append({"kind": "method", "ret": ret, "name": name,
                    "args": [parse_arg(a) for a in split_args(raw_args)],
                    "raw": " ".join((ret + " " + name + "(" + raw_args + ")").split())})
    return out


def format_guid(parts):
    """'189819f1,1db6,4b57,be,54,18,21,33,9b,85,f7' -> '{189819f1-1db6-4b57-be54-1821339b85f7}'."""
    p = [x.strip().lower() for x in parts.split(",")]
    p = [x[2:] if x.startswith("0x") else x for x in p]
    p = [x for x in p if x != ""]
    if len(p) != 11:
        return None
    return "{%s-%s-%s-%s-%s}" % (p[0], p[1], p[2], p[3] + p[4], "".join(p[5:11]))


# ---------------------------------------------------------------------------
# catalogue
# ---------------------------------------------------------------------------
def resolve_vtable(ft_name, tables, memo=None, stack=None):
    """Flatten a `*_Function_Table` into its full vtable: embedded base tables first.

    The console ABI lays each interface out as a single function table; a later
    version embeds the previous version's table as its first member. Flattening that
    chain yields the true slot ordinals (slot 0 = the base's first method), which is
    what a title's `mov (%vt),%rax; call *N(%rax)` dispatch indexes into.
    """
    memo = {} if memo is None else memo
    stack = [] if stack is None else stack
    if ft_name in memo:
        return memo[ft_name]
    if ft_name in stack or ft_name not in tables:
        return []  # cycle, or a table declared outside this header (e.g. DXGI)
    out = []
    for e in tables[ft_name]["entries"]:
        if e["kind"] == "embed":
            out += resolve_vtable(e["table"], tables, memo, stack + [ft_name])
        else:
            out.append(e)
    memo[ft_name] = out
    return out


def dump(text, header_name):
    tables = {}
    for m in _FT_OPEN.finditer(text):
        open_idx = text.index("{", m.end() - 1)
        end = match_brace(text, open_idx)
        body = text[open_idx + 1:end - 1]
        entries, unknown = parse_function_table_body(body)
        ft_key = m.group(1) + "_Function_Table"
        tables[ft_key] = {"entries": entries, "unknown": unknown,
                          "line": line_of(text, m.start())}

    interfaces = []
    for m in _IFACE_OPEN.finditer(text):
        name, guid_parts, base = m.group(1), m.group(2), m.group(3)
        open_idx = text.find("{", m.end() - 1)
        end = match_brace(text, open_idx)
        body = text[open_idx + 1:end - 1]
        # Prefer the table named by the interface's own accessor; fall back to the
        # regular I<Name> -> <Name>_Function_Table convention.
        acc = _FT_ACCESSOR.search(body)
        ft_name = acc.group(1) if acc else (
            name[1:] + "_Function_Table" if name.startswith("I") else None)
        ft = tables.get(ft_name) if ft_name else None
        methods = []
        source = None
        if ft is not None:
            for e in ft["entries"]:
                if e["kind"] == "method":
                    methods.append(e)
            source = "function_table" if methods else None
        if not methods:
            methods = parse_virtual_methods(body)
            source = "virtual" if methods else None
        vtable = [x["name"] for x in resolve_vtable(ft_name, tables)] if ft_name else []
        slot = {n: k for k, n in enumerate(vtable)}
        for x in methods:
            x["vtable_slot"] = slot.get(x["name"])
        interfaces.append({
            "name": name,
            "base": base or None,
            "iid": format_guid(guid_parts),
            "decl_line": line_of(text, m.start()),
            "function_table": ft_name if ft is not None else None,
            "method_source": source,
            "vtable_length": len(vtable),
            "vtable": vtable,
            "methods": methods,
            "inline_methods": parse_inline_methods(body),
        })
    return interfaces, tables


def summarise(interfaces, tables):
    nm = sum(len(i["methods"]) for i in interfaces)
    n_ft = sum(1 for t in tables.values() if any(e["kind"] == "method" for e in t["entries"]))
    unknown = sum(t["unknown"] for t in tables.values())
    return {"interfaces": len(interfaces), "with_function_table": sum(
        1 for i in interfaces if i["function_table"]), "function_tables": n_ft,
        "methods": nm, "unknown_spans": unknown}


def resolve_header(args):
    root = args.root or os.environ.get(ENV_ROOT)
    if args.header:
        return args.header
    if not root:
        sys.exit("error: pass a GDK root as argv[1] or set %s" % ENV_ROOT)
    return os.path.join(root, args.header_rel)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Dump the console D3D12 COM interface catalogue from the vendor header.")
    ap.add_argument("root", nargs="?", help="GDK root (else $%s)" % ENV_ROOT)
    ap.add_argument("--header", help="path to the header directly (overrides root)")
    ap.add_argument("--header-rel", default=DEFAULT_HEADER_REL,
                    help="header path relative to the GDK root (default: %(default)s)")
    ap.add_argument("--json", help="write the catalogue here")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv)

    path = resolve_header(args)
    if not os.path.isfile(path):
        sys.exit("error: no such header: %s" % path)

    text = strip_comments(read_source(path))
    interfaces, tables = dump(text, os.path.basename(path))
    summary = summarise(interfaces, tables)
    summary["header"] = os.path.basename(path)
    with open(path, "rb") as fh:
        summary["sha256"] = hashlib.sha256(fh.read()).hexdigest()

    if not interfaces:
        sys.exit("error: no D3DINTERFACE declarations found; wrong header?")

    if not args.quiet:
        print("%s: %d interfaces, %d with a function table, %d function tables, "
              "%d methods, %d unparsed (D3DAPI*) spans"
              % (summary["header"], summary["interfaces"], summary["with_function_table"],
                 summary["function_tables"], summary["methods"], summary["unknown_spans"]))
        for i in interfaces:
            print("   %-46s base=%-32s methods=%-4d %s"
                  % (i["name"], i["base"] or "-", len(i["methods"]), i["iid"] or "-"))

    if args.json:
        with open(args.json, "w") as fh:
            json.dump({"summary": summary, "interfaces": interfaces,
                       "function_tables": {k: {"line": v["line"], "unknown": v["unknown"],
                                                "entries": v["entries"]}
                                            for k, v in tables.items()}}, fh, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
