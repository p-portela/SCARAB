#!/usr/bin/env python3
"""Generate ABI-exact forwarding implementations for D3D12 COM interface wrappers.

The wrapper layer must implement every method of the genuine interfaces. Doing
that by hand risks an off-by-one vtable slot, which is a silent memory-corruption
bug. So we parse the real Agility SDK header (vendor/d3d12/include/d3d12.h) and
emit one forwarding stub per method. The wrapper class inherits from the real
interface, so the compiler additionally verifies via `override` that every
signature matches -- the generated code cannot drift from the ABI.

Usage:
    python3 tools/gen_wrappers.py ID3D12Device4 -o gen_device.inc
    python3 tools/gen_wrappers.py ID3D12GraphicsCommandList6 -o gen_clist.inc

Writing to a file with -o rather than relying on shell redirection keeps the
build step portable: `>` is a shell feature and does not exist in cmd.exe.
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import re, sys, os

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_VENDOR = os.environ.get("SCARAB_VENDOR", os.path.join(_ROOT, "vendor"))
H = os.path.join(_VENDOR, "d3d12", "include", "d3d12.h")
SKIP = {
    # IUnknown: hand-written, because QueryInterface is where the console IIDs
    # (IID_ID3D12ConsDmaCommandList etc.) are served.
    "QueryInterface", "AddRef", "Release",
    # hand-written: interception points (list.GetDevice must return the *wrapped*
    # device; device.CreateCommandList is where console command lists are created)
    "GetDevice", "CreateCommandList",
    # hand-written: device.CreateCommandQueue is where the queue gets wrapped, so
    # ExecuteCommandLists can replace a wrapper list with the PC list it forwards
    # to -- the runtime only accepts its own objects there.
    "CreateCommandQueue",
}

# Per-target extra skips, so a wrapper can hand-write one interception point
# without taking it away from every other interface.
SKIP_BY_TARGET = {
    "ID3D12CommandQueue": {"ExecuteCommandLists"},
    # hand-written: the console marks its scanout resources with
    # D3D12_HEAP_FLAG_ALLOW_DISPLAY, which the host rejects on a default heap.
    # hand-written: the console marks its scanout resources with
    # D3D12_HEAP_FLAG_ALLOW_DISPLAY, which the host rejects on a default heap.
    "ID3D12Device4": {"CreateCommittedResource", "CreateDescriptorHeap"},
    # hand-written: the sample's frame dies in Close() with E_INVALIDARG and we need
    # the list's own call log (the generated stubs are silent) to see it arrive.
    "ID3D12GraphicsCommandList6": {"Close", "ResourceBarrier"},
}


def load():
    return open(H, encoding="utf-8", errors="replace").read()


class ConditionalError(RuntimeError):
    """A preprocessor conditional this parser cannot decide.

    Raised, never guessed: silently evaluating an unknown directive to False takes
    the #else branch, which is how a header bump would quietly change the set of
    methods we forward.
    """


def eval_cond(expr, defined):
    """Evaluate a simple #if condition for our target (clang, _WIN32, C++)."""
    e = re.sub(r"defined\s*\(\s*(\w+)\s*\)",
               lambda m: "True" if m.group(1) in defined else "False", expr)
    e = re.sub(r"defined\s+(\w+)",
               lambda m: "True" if m.group(1) in defined else "False", e)
    e = e.replace("&&", " and ").replace("||", " or ")
    # Replace a bare `!` only: turning `!=` into ` not =` is a syntax error that
    # the old `except: return False` swallowed.
    e = re.sub(r"!(?!=)", " not ", e)
    try:
        return bool(eval(e, {"__builtins__": {}}, {}))
    except Exception as exc:  # noqa: BLE001
        raise ConditionalError(f"cannot evaluate #if {expr!r}: {exc}") from exc


def resolve_conditionals(body, defined=("__cplusplus", "_WIN32")):
    """Resolve #if/#else/#endif inside an interface body.

    d3d12.h declares some methods twice: an MSVC-only form guarded by
    `#if defined(_MSC_VER) || !defined(_WIN32)` and a by-value form in the
    #else branch (23 occurrences). We compile with clang on Windows, so the
    else branch is the live one. Without this step the parser sees both and
    emits two conflicting declarations of the same method.

    Only #if/#else/#endif are understood. #ifdef/#ifndef/#elif are refused rather
    than folded into the wrong branch.
    """
    ds = set(defined)
    lines = body.split("\n")
    out, i = [], 0
    while i < len(lines):
        s = lines[i].strip()
        if s.startswith(("#ifdef", "#ifndef", "#elif")):
            raise ConditionalError(
                "unhandled preprocessor directive inside an interface body: %r" % s)
        if s.startswith("#if"):
            cond = eval_cond(s[3:].strip(), ds)
            depth, j, haselse, elsej = 1, i + 1, False, None
            while j < len(lines) and depth:
                t = lines[j].strip()
                if t.startswith("#if"):
                    depth += 1
                elif t.startswith("#endif"):
                    depth -= 1
                elif t.startswith("#else") and depth == 1:
                    haselse, elsej = True, j
                j += 1
            if cond:
                out.extend(lines[i + 1:(elsej if haselse else j - 1)])
            elif haselse:
                out.extend(lines[elsej + 1:j - 1])
            i = j
            continue
        if s.startswith(("#else", "#endif")):
            i += 1
            continue
        out.append(lines[i])
        i += 1
    return "\n".join(out)


def interfaces(txt):
    """Map interface name -> (base, [(ret, name, params_raw)])."""
    out = {}
    for m in re.finditer(r'MIDL_INTERFACE\("[0-9a-fA-F-]+"\)\s*\n\s*(\w+)\s*:\s*public\s+(\w+)\s*\n?\s*\{', txt):
        name, base = m.group(1), m.group(2)
        body_start = m.end()
        # scan to the closing "};" of this block (lines are 4-space indented)
        end = txt.find("\n    };", body_start)
        if end < 0:
            continue
        body = txt[body_start:end]
        body = resolve_conditionals(body)
        methods = []
        for d in re.finditer(r"virtual\s+(.+?)\s*STDMETHODCALLTYPE\s+(\w+)\s*\(", body, re.S):
            ret = " ".join(d.group(1).split())
            mname = d.group(2)
            p = d.end()
            depth, i = 1, p
            while i < len(body) and depth:
                if body[i] == "(":
                    depth += 1
                elif body[i] == ")":
                    depth -= 1
                i += 1
            params = body[p:i - 1]
            methods.append((ret, mname, params))
        out[name] = (base, methods)
    return out


def chain(ifaces, name):
    """Own methods of name plus all inherited, in vtable order (base first)."""
    seq = []
    cur = name
    while cur and cur in ifaces:
        base, methods = ifaces[cur]
        seq.append((cur, methods))
        cur = base
    seq.reverse()
    return seq


def argname(param):
    p = re.sub(r"_In[^ ]*\s*|_Out[^ ]*\s*|_COM_[A-Za-z_]*\s*|_Reserved_\s*|_When_[^ ]*\s*", "", param).strip()
    p = p.strip()
    # take the trailing identifier, ignoring array/pointer decorations
    m = re.findall(r"[A-Za-z_]\w*", p)
    if not m:
        return None
    nm = m[-1]
    # "const D3D12_X *pFoo" -> pFoo ; "REFIID riid" -> riid
    return nm


def split_params(params):
    parts, depth, cur = [], 0, ""
    for ch in params:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur)
    return parts


# One log prefix per wrapper class, so a line in the log names the object kind
# it came from. Kept here rather than at the call sites: the table and the log
# have to agree about which class a target is.
LOG_PREFIX = {
    "ID3D12Device4": "dev",
    "ID3D12GraphicsCommandList6": "gfxlist",
    "ID3D12CommandQueue": "queue",
}


def emit(ifaces, target, wrapper_member="m_pc", indent="    "):
    lines = []
    total = 0
    prefix = LOG_PREFIX.get(target, "wrap")
    skip = SKIP | SKIP_BY_TARGET.get(target, set())
    for ifname, methods in chain(ifaces, target):
        lines.append("%s// ---- from %s ----" % (indent, ifname))
        for ret, name, params in methods:
            if name in skip:
                continue
            args = []
            for p in split_params(params):
                if not p.strip():
                    continue
                a = argname(p)
                if a is None:
                    lines.append("%s// !! could not parse arg in %s::%s: %r" % (indent, ifname, name, p))
                    continue
                args.append(a)
            sig = " ".join(params.split())
            if sig.strip() == "void":
                sig = ""
                args = []
            call = "%s->%s(%s)" % (wrapper_member, name, ", ".join(args))
            rets = " ".join(ret.split())
            if rets == "void":
                lines.append('%svoid STDMETHODCALLTYPE %s(%s) override '
                             '{ wlog("%s %%s", __func__); %s; }'
                             % (indent, name, sig, prefix, call))
            elif rets == "HRESULT":
                # Failure is what matters: a forwarding stub that returns E_x and
                # says nothing makes the caller's ThrowIfFailed the only trace, and
                # it names no method. Succeeding calls stay silent -- the byte log
                # is already long enough.
                lines.append('%sHRESULT STDMETHODCALLTYPE %s(%s) override '
                             '{ HRESULT _scar_hr = %s; '
                             'if (FAILED(_scar_hr)) wlog("%s %%s -> 0x%%08lx", __func__, '
                             '(unsigned long)_scar_hr); return _scar_hr; }'
                             % (indent, name, sig, call, prefix))
            else:
                lines.append("%s%s STDMETHODCALLTYPE %s(%s) override { return %s; }"
                             % (indent, rets, name, sig, call))
            total += 1
    lines.append("%s// total forwarded methods: %d" % (indent, total))
    return "\n".join(lines), total


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    out_path = None
    for i, a in enumerate(sys.argv):
        if a in ("-o", "--output") and i + 1 < len(sys.argv):
            out_path = sys.argv[i + 1]
        elif a.startswith("--output="):
            out_path = a.split("=", 1)[1]

    txt = load()
    target = args[0] if args else "ID3D12Device4"
    try:
        ifaces = interfaces(txt)
        body, n = emit(ifaces, target)
    except ConditionalError as exc:
        # Fail the build loudly rather than emit a method set we guessed at.
        sys.stderr.write("FAIL %s\n" % exc)
        return 1
    sys.stderr.write("parsed %d interfaces; emitted %d methods for %s\n" % (len(ifaces), n, target))
    if out_path:
        with open(out_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(body + "\n")
    else:
        print(body)
    return 0


if __name__ == "__main__":
    sys.exit(main())
