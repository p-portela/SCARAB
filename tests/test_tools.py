#!/usr/bin/env python3
"""G5: unit tests for the analysis tooling.

These cover the parts of the pipeline that everything else depends on being right:
the PE parser (used by every measurement in docs/), the forwarding-stub generator
(whose output must match the real header exactly), and the IID extraction that
the wrapper's QI routing is built on.

Runs with pytest if available, otherwise standalone:
    python3 tests/test_tools.py
"""
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
import os
import re
import struct
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))

VENDOR = os.environ.get("SCARAB_VENDOR", os.path.join(ROOT, "vendor"))
REF = os.path.join(VENDOR, "x64_dx12", "d3d12_xs.dll")
SHARED_REF = os.path.join(VENDOR, "d3d12", "os", "d3d12.dll")
HEADER = os.path.join(VENDOR, "d3d12", "include", "d3d12.h")

have = os.path.exists(REF)
need = lambda: (not have) and (print("SKIP (artifacts not linked)") or True)


# ---------------------------------------------------------------- peinfo ----
def test_peinfo_exports_and_ordinals():
    if need():
        return
    from peinfo import PE
    pe = PE(REF)
    ex = pe.exports()
    names = {n: o for n, o, _ in ex["names"]}
    assert len(names) == 116, "expected 116 exports, got %d" % len(names)
    assert names["D3D12ZeroMemoryX"] == 1
    assert names["D3D12CreateDevice"] == 5
    assert names["InternalDriverCallX"] == 116
    assert sum(1 for n in names if n.startswith(("IID_", "DXGI_DEBUG_"))) == 93


def test_peinfo_iid_bytes_match_pc_header():
    """The load-bearing measurement of the whole design (E1).

    IID_ID3D12Device read out of the console runtime must equal the value the PC
    header declares. If this ever fails, forwarding is no longer valid.
    """
    if need():
        return
    from peinfo import PE
    pe = PE(REF)
    got = None
    for n, o, r in pe.exports()["names"]:
        if n == "IID_ID3D12Device":
            got = pe.b[pe.r2o(r):pe.r2o(r) + 16]
    assert got is not None, "IID_ID3D12Device not exported"
    d1, d2, d3 = struct.unpack_from("<IHH", got, 0)
    assert (hex(d1), hex(d2), hex(d3)) == ("0x189819f1", "0x1db6", "0x4b57")
    assert got[8:16] == bytes([0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7])

    txt = open(HEADER, encoding="utf-8", errors="replace").read()
    m = re.search(r"DEFINE_GUID\(IID_ID3D12Device\s*,\s*([^;]+)\);", txt)
    assert m, "IID_ID3D12Device not defined in the PC header"
    vals = [int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]+)", m.group(1))]
    assert vals[0] == d1 and vals[1] == d2 and vals[2] == d3, "GUID differs from PC header"
    assert bytes(vals[3:11]) == got[8:16], "GUID tail differs from PC header"


def test_peinfo_loads_every_console_dll():
    if need():
        return
    from peinfo import PE
    d = os.path.join(VENDOR, "x64_dx12")
    expect = {
        "d3d12_xs.dll": 116, "xgs12_pc_xs.dll": 21, "xbsc_xs.dll": 43,
        "dxcompiler_xs.dll": 4, "xg_xs.dll": 27, "xdxrofflinebvh.dll": 119,
    }
    for f, n in expect.items():
        p = os.path.join(d, f)
        if not os.path.exists(p):
            continue
        assert len(PE(p).exports()["names"]) == n, f


# ----------------------------------------------------------- gen_wrappers ---
def test_gen_wrappers_matches_the_real_header():
    """The generator must produce exactly the live declarations.

    Counts are pinned: a drift here means the wrapper no longer covers the
    interface it claims to, which the compiler would only catch on recompile.
    """
    if not os.path.exists(HEADER):
        print("SKIP (artifacts not linked)")
        return
    import gen_wrappers as g
    ifaces = g.interfaces(g.load())
    body_dev, n_dev = g.emit(ifaces, "ID3D12Device4")
    body_cl, n_cl = g.emit(ifaces, "ID3D12GraphicsCommandList6")
    body_q, n_q = g.emit(ifaces, "ID3D12CommandQueue")
    # 53 methods minus the hand-written ones: CreateCommandQueue (where the queue
    # gets wrapped and console lists are unwrapped before submission), and
    # CreateCommittedResource/CreateDescriptorHeap (the console marks scanout
    # resources with D3D12_HEAP_FLAG_ALLOW_DISPLAY, which the host rejects on a
    # default heap, so those two are translated in wrap.cpp). 53 - 3 = 50.
    # See AGENTS.md §10: a list the runtime will not accept is not a forwarding
    # problem, so interception points move out of the generated set on purpose.
    assert n_dev == 50, "ID3D12Device4 forwarding count changed: %d" % n_dev
    # 82 methods minus the hand-written ones: the IUnknown members, GetDevice (the
    # wrapped device), the CreateCommandList/CreateCommandQueue interception points
    # (console lists and the queue), plus Close and ResourceBarrier -- the generated
    # stubs are silent, and the frame's Close() returning E_INVALIDARG could only be
    # traced with the list's own call log. 82 - 8 = 74.
    assert n_cl == 74, "ID3D12GraphicsCommandList6 forwarding count changed: %d" % n_cl
    # The queue's own methods minus ExecuteCommandLists, hand-written for the unwrap;
    # the IUnknown/DeviceChild members are hand-written with it.
    assert n_q == 14, "ID3D12CommandQueue forwarding count changed: %d" % n_q
    assert "ExecuteCommandLists" not in body_q, "queue ExecuteCommandLists must be hand-written"
    assert "CreateCommandQueue" not in body_dev, "device CreateCommandQueue must be hand-written"
    # no half-parsed declarations may survive
    for body in (body_dev, body_cl, body_q):
        assert "= 0;" not in body, "generator emitted an unparsed declaration"
        for line in body.splitlines():
            if "STDMETHODCALLTYPE" in line and "override" not in line and "//" not in line:
                raise AssertionError("malformed generated line: " + line[:120])


def test_gen_wrappers_resolves_msvc_only_guards():
    """d3d12.h declares 23 methods twice behind `#if defined(_MSC_VER) || !defined(_WIN32)`.

    We compile with clang on Windows, so the #else branch is live. Both branches
    must never appear together, or the generated code declares the same method
    twice with different signatures.
    """
    if not os.path.exists(HEADER):
        print("SKIP (artifacts not linked)")
        return
    import gen_wrappers as g
    txt = g.load()
    assert txt.count("#if defined(_MSC_VER) || !defined(_WIN32)") >= 20
    ifaces = g.interfaces(txt)
    for name in ("ID3D12Device", "ID3D12GraphicsCommandList"):
        _base, methods = ifaces[name]
        seen = [m[1] for m in methods]
        dupes = {m for m in seen if seen.count(m) > 1}
        assert not dupes, "%s declares %s twice after guard resolution" % (name, dupes)


# ------------------------------------------------------------ wrapper IIDs --
def test_wrapper_console_iids_come_from_the_runtime():
    """The wrapper's PROVEN console IIDs must be the bytes the runtime exports.

    A CANDIDATE entry must never leak into src/iid_console.inc: only GUIDs that
    are actually exported may be used for QI routing.
    """
    if need():
        return
    from peinfo import PE
    from gen_def import load_mapping
    inc = open(os.path.join(ROOT, "components", "extension-wrapper", "src",
                            "iid_console.inc"), encoding="utf-8").read()
    defined = dict(re.findall(r"const GUID (\w+) = \{0x([0-9a-f]+),", inc))
    assert "IID_ID3D12ConsDmaCommandList" in defined
    assert defined["IID_ID3D12ConsDmaCommandList"] == "30bc77b9"

    # Our source symbols deliberately differ from the vendor's export names (the
    # .def aliases them, see tools/gen_def.py). Map exported name -> source symbol
    # with the one shared definition so the two can never drift apart.
    pe = PE(REF)
    mapping = load_mapping(REF, SHARED_REF)
    real = {}
    for n, o, r in pe.exports()["names"]:
        if n.startswith("IID_"):
            real[mapping[n]] = pe.b[pe.r2o(r):pe.r2o(r) + 16]
    assert "IID_ID3D12ConsDmaCommandList" in real, "runtime no longer exports this IID"
    d1 = struct.unpack_from("<I", real["IID_ID3D12ConsDmaCommandList"], 0)[0]
    assert d1 == int(defined["IID_ID3D12ConsDmaCommandList"], 16)


def test_extension_catalogue_is_present_and_complete():
    p = os.path.join(ROOT, "components", "extension-wrapper", "docs",
                     "console-extension-catalogue.tsv")
    assert os.path.exists(p), "catalogue missing"
    rows = [l for l in open(p, encoding="utf-8").read().splitlines() if l.strip()]
    methods = [r for r in rows if r.startswith("method\t")]
    enums = [r for r in rows if r.startswith("enum\t")]
    assert len(methods) >= 100, "expected >=100 recovered methods, got %d" % len(methods)
    assert len(enums) >= 100, "expected >=100 recovered symbols, got %d" % len(enums)
    for want in ("CreateCommandQueueX", "FillRawBuffer", "SetFrameIntervalX",
                 "OMSetFrontAndBackStencilRef"):
        assert any(want in m for m in methods), "catalogue lost %s" % want


# --------------------------------------------------------------- repo hygiene --
def _git(*args):
    import subprocess
    return subprocess.run(["git", "-C", ROOT] + list(args),
                          capture_output=True, text=True)


def test_repo_hygiene_no_artifacts_tracked():
    """No artefact may ever enter the index.

    Regression guard with a real history: the first .gitignore used `vendor/`, a
    directory pattern, which does NOT match a symbolic link - so `git add -A`
    committed the vendor symlink itself. Only an ad-hoc check caught it, which is
    why this test exists.
    """
    if not os.path.isdir(os.path.join(ROOT, ".git")):
        print("SKIP (not a git checkout)")
        return
    tracked = _git("ls-files").stdout.split()
    bad = [p for p in tracked
           if re.match(r"^(vendor|corpora|build)(/|$)", p)
           or p.endswith((".dll", ".exe", ".log", ".obj", ".lib", ".pdb"))
           or os.path.basename(p) in ("gen_device.inc", "gen_clist.inc")]
    assert not bad, "artefacts are tracked: %s" % bad[:5]


def test_repo_hygiene_ignore_rules_cover_the_symlinks():
    """The ignore rules must match the links, not just hypothetical directories.

    `vendor` is a symlink on a Linux checkout, so a `vendor/` pattern silently
    fails to match it. --no-index because a tracked path is reported as
    not-ignored, which would mask exactly the failure being guarded against.
    """
    if not os.path.isdir(os.path.join(ROOT, ".git")):
        print("SKIP (not a git checkout)")
        return
    for name in ("vendor", "corpora"):
        r = _git("check-ignore", "-q", "--no-index", name)
        assert r.returncode == 0, "%s is not ignored (rc=%d)" % (name, r.returncode)
    for gen in ("gen_device.inc", "gen_clist.inc"):
        r = _git("check-ignore", "-q", "--no-index", gen)
        assert r.returncode == 0, "%s is not ignored" % gen


def test_platform_module_discriminates_on_the_host_not_the_target():
    """WIN32 is true when cross-compiling *to* Windows, so it identifies the
    target. Using it to decide how to launch a test executable silently runs a PE
    through the shell. CMAKE_CROSSCOMPILING is the host question.
    """
    p = os.path.join(ROOT, "cmake", "scarab-platform.cmake")
    txt = open(p, encoding="utf-8").read()
    assert "CMAKE_CROSSCOMPILING" in txt, "platform module does not test the host"
    assert not re.search(r"^if\(WIN32\)", txt, re.M), \
        "platform module branches on WIN32, which describes the target"
    assert "find_package(Python3" in txt, \
        "python must be resolved, not assumed to be `python3` (absent on Windows)"


# ------------------------------------------------- device_slot_usage.py -----
def _ins(addr, ins, comment=""):
    return (addr, ins, comment)


def _dev_ins(addr, ins, target):
    """An objdump-style comment naming a global. Built by concatenation on purpose: the
    `(%rip)` in the instruction text is itself a format conversion, so `%`-formatting an
    instruction string silently eats the next argument."""
    return (addr, ins, ins + "  # " + hex(target))


def test_slot_usage_parsers():
    """The tool reads objdump text; a parser that is wrong reports slots that are wrong,
    so each form it depends on is pinned here."""
    import device_slot_usage as dsu

    assert dsu.rip_global("mov 0x5166a6d(%rip),%rax", "mov  0x5166a6d(%rip),%rax        # 0x1475df048") \
        == ("rax", 0x1475df048)
    assert dsu.rip_global("mov (%rcx),%rax", "mov (%rcx),%rax") == (None, None)
    assert dsu.vtable_load("mov (%rcx),%rax") == ("rcx", "rax")
    assert dsu.reg_copy("mov %rcx,%rsi") == ("rcx", "rsi")
    assert dsu.slot_call("call   *0x428(%rax)") == (133, "rax")
    assert dsu.slot_call("call   *(%rax)") == (0, "rax")
    assert dsu.slot_call("call   0x144e9b660") == (None, None)
    assert dsu.written_register("mov %rax,%rdx") == "rdx"
    assert dsu.written_register("xor %r8d,%r8d") == "r8", "a 32-bit write clears the 64-bit reg"
    assert dsu.written_register("call   *0x428(%rax)") is None
    assert dsu.canon_reg("eax") == "rax" and dsu.canon_reg("r9d") == "r9"


def test_slot_usage_proves_only_register_tracked_calls():
    """A call is attributed to the device only when the receiver provably came from the
    device pointer in the same straight line. A pointer that goes into a struct field
    must produce no slot at all - a wrong slot is worse than a missing one."""
    import device_slot_usage as dsu

    dev = 0x1475df048
    proven = [
        _dev_ins(0x1000, "mov 0x1234(%rip),%rcx", dev),
        _ins(0x1007, "mov (%rcx),%rax", "mov (%rcx),%rax"),
        _ins(0x100a, "call *0x270(%rax)", "call   *0x270(%rax)"),
    ]
    got = dsu.scan_device_calls(proven, {dev})
    assert [c["slot"] for c in got] == [78], got

    # through another register, and through a copy of the device pointer
    indirect = [
        _dev_ins(0x2000, "mov 0x1234(%rip),%rax", dev),
        _ins(0x2007, "mov %rax,%rcx", "mov %rax,%rcx"),
        _ins(0x200a, "mov (%rcx),%rdx", "mov (%rcx),%rdx"),
        _ins(0x200d, "call *0x3b8(%rdx)", "call   *0x3b8(%rdx)"),
    ]
    assert [c["slot"] for c in dsu.scan_device_calls(indirect, {dev})] == [119]

    # the device pointer stored into a struct field, then a call on the field: unknown
    unproven = [
        _dev_ins(0x3000, "mov 0x1234(%rip),%rax", dev),
        _ins(0x3007, "mov %rax,0x18(%rsi)", "mov %rax,0x18(%rsi)"),
        _ins(0x300b, "mov (%rsi),%rax", "mov (%rsi),%rax"),
        _ins(0x300e, "call *0x420(%rax)", "call   *0x420(%rax)"),
    ]
    assert [c["slot"] for c in dsu.scan_device_calls(unproven, {dev})] == [None]

    # a stale register: the vtable register is overwritten before the call, so no slot
    clobbered = [
        _dev_ins(0x4000, "mov 0x1234(%rip),%rcx", dev),
        _ins(0x4007, "mov (%rcx),%rax", "mov (%rcx),%rax"),
        _ins(0x400a, "mov $0x1,%rax", "mov    $0x1,%rax"),
        _ins(0x4011, "call *0x270(%rax)", "call   *0x270(%rax)"),
    ]
    assert [c["slot"] for c in dsu.scan_device_calls(clobbered, {dev})] == [None]


def test_slot_usage_function_lookup_and_family_growth():
    """Slot -> function entry is what makes a slot actionable, and family growth is what
    finds the per-subsystem copies of the device pointer without swallowing the image."""
    import device_slot_usage as dsu

    entries = [(0x1000, 0x1100), (0x2000, 0x2100)]
    assert dsu.containing_function(entries, 0x1050) == (0x1000, 0x100)
    assert dsu.containing_function(entries, 0x1100) is None      # end is exclusive
    assert dsu.containing_function(entries, 0x1500) is None

    dev, copy = 0x1475df048, 0x1475df000
    stream = [
        _dev_ins(0x5000, "mov 0x1234(%rip),%rax", dev),
        _dev_ins(0x5007, "mov %rax,0x5678(%rip)", copy),
        _ins(0x500e, "mov $0x2,%rax", "mov    $0x2,%rax"),
        _dev_ins(0x5015, "mov %rax,0x9abc(%rip)", 0xdeadbeef),
    ]
    assert dsu.grow_device_family(stream, dev) == {dev, copy}


def test_measured_device_slots_are_committed():
    """The measurement the wrapper's slot evidence rests on is committed next to the
    catalogue, with its provenance, so a reader can check the numbers the docs cite
    instead of taking them on trust."""
    tsv = os.path.join(ROOT, "components", "extension-wrapper", "docs",
                       "device-slot-measurements.tsv")
    assert os.path.exists(tsv), "missing %s" % tsv
    lines = open(tsv, encoding="utf-8").read().splitlines()
    head = [l for l in lines if l.startswith("#")]
    assert any("sha256" in l for l in head), "the measurement does not name its input"
    assert any("device_slot_usage" in l for l in head), "the measurement does not name its tool"
    rows = [l.split("\t") for l in lines if l and not l.startswith("#")]
    assert rows[0] == ["slot", "call_site", "function_entry", "via_global"], rows[0]
    slots = {}
    for slot, call_site, fn, glob in rows[1:]:
        assert call_site.startswith("0x") and glob.startswith("0x")
        assert fn == "-" or fn.startswith("0x")
        slots.setdefault(int(slot), set()).add(call_site)
    # The frame-pacing trio at 78/79/80 is the anchor that makes the rest readable:
    # its order is measured, and it fixes where the console's appended block begins.
    for slot in (78, 79, 80):
        assert slot in slots, "the frame-trio anchor at slot %d is missing" % slot
    assert slots[78] != slots[79] and slots[79] != slots[80], "anchors share a call site"


def test_measured_device_slots_tool_is_wired_into_the_repo():
    """The tool must run with no hidden dependency and skip (77) rather than lie when the
    host has no disassembler."""
    tool = os.path.join(TOOLS, "device_slot_usage.py")
    assert os.path.exists(tool)
    txt = open(tool, encoding="utf-8").read()
    assert "return 77" in txt, "the tool does not use the suite's SKIP convention"
    assert "peinfo import PE" in txt, "the tool should reuse the repo's PE parser"
    import subprocess
    r = subprocess.run([sys.executable, tool, "--help"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


# ------------------------------------------------------------------ sigdiff --
def _shader_containers():
    import glob
    d = os.path.join(ROOT, "artifacts", "early_xmas", "shader-containers")
    return sorted(glob.glob(os.path.join(d, "*.dxbc")))


def test_sigdiff_selftest_and_offline_behaviour():
    """The interface oracle's own diff logic, with no artifacts needed.

    It is the tool every later shader claim rests on, so its three answers --
    identical, added element, changed mask -- are pinned here."""
    sys.path.insert(0, TOOLS)
    import sigdiff
    assert sigdiff.selftest() == 0
    ra = sigdiff.parse_container(sigdiff._synth([("SV_VertexID", 0, 6, 1, 0, 1)]))
    assert ra["sigs"]["ISG1"]["elements"][0]["system_value"] == "VERTEX_ID"


def test_sigdiff_parses_the_real_console_containers():
    """Every supplied console container must parse, and its signatures must read
    as real D3D semantics -- that is the evidence the field map is right, not a
    guess. SKIPs when the artifacts tree is not linked."""
    cs = _shader_containers()
    if not cs:
        print("SKIP (artifacts not linked)")
        return
    sys.path.insert(0, TOOLS)
    import sigdiff
    seen_semantics, seen_sysvals = set(), set()
    for f in cs:
        c = sigdiff.parse_container(f)
        assert c["sigs"], "%s has no signature chunk" % f
        for sig in c["sigs"].values():
            for e in sig["elements"]:
                seen_semantics.add(e["semantic"])
                seen_sysvals.add(e["system_value"])
    assert {"SV_VertexID", "SV_Position"} <= seen_semantics, seen_semantics
    assert "TARGET" in seen_sysvals and "POSITION" in seen_sysvals, seen_sysvals


def test_sigdiff_detects_a_interface_difference():
    """Two real containers with different interfaces must not compare equal, and
    a container must equal itself. This is what makes a future 'the interface
    matches' statement falsifiable."""
    cs = _shader_containers()
    if len(cs) < 2:
        print("SKIP (artifacts not linked)")
        return
    sys.path.insert(0, TOOLS)
    import sigdiff
    same = sigdiff.diff_containers(sigdiff.parse_container(cs[0]),
                                   sigdiff.parse_container(cs[0]))
    assert same["interface_match"], "a container must match itself"
    differ = [sigdiff.diff_containers(sigdiff.parse_container(cs[0]),
                                      sigdiff.parse_container(g))
              for g in cs[1:]]
    assert any(not d["interface_match"] for d in differ), \
        "the sample set has no interface differences to detect"


# ----------------------------------------------------------------- rt_classify --
def test_rt_classify_selftest_and_wiring():
    """The RT surface measurement must run offline and never lie about a hit.

    A hit is only real when the sampler field is 0; the selftest pins that a
    coincidental opcode match with a non-zero sampler is not counted."""
    sys.path.insert(0, TOOLS)
    import rt_classify
    assert rt_classify.selftest() == 0
    import subprocess
    r = subprocess.run([sys.executable, os.path.join(TOOLS, "rt_classify.py"),
                        "--selftest"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


# --------------------------------------------------------------- rdna2 walk --
def test_rdna2_vop3_literal_is_unconditional():
    """Any of the three 9-bit source fields holding 0xFF appends the literal
    dword -- the opcode's nominal source count does not gate the check.

    Measured over the corpus (tools/walk_rules.py): gating on the source count
    loses alignment on the dominant blocker bucket, whose words read as
    "unknown instruction family" 0x30/0x31/0x34/0x39/0x3b/0x3f are the literal
    payload of a VOP3 whose opcode nominally has fewer sources."""
    sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
    import rdna2_classify as rc
    # VOP1-in-VOP3 (0x180..0x1FF) names one source, but a 0xFF in the src2
    # field still appends the dword -- the rule is structural, not per-opcode.
    w = [(0x35 << 26) | (0x180 << 16), 0xFF << 18, 0xDEADBEEF]
    assert rc.vop3_source_count(0x180) == 1          # naming only
    assert rc.vop3_has_literal(w, 0) is True
    assert rc.instr_length(w, 0)[0] == 3
    # VOP3-native ternary (0x140..0x17F) names three
    w = [(0x35 << 26) | (0x140 << 16), 0xFF << 18, 0xDEADBEEF]
    assert rc.vop3_source_count(0x140) == 3
    assert rc.vop3_has_literal(w, 0) is True
    assert rc.instr_length(w, 0)[0] == 3
    # a field the opcode does not name is still scanned in the decoder
    import gfx10_vop3 as v
    i = v.decode([(0x35 << 26) | (0x180 << 16), 0xFF << 18, 0xDEADBEEF], 0)
    assert i["length"] == 3 and i["literal"] == 0xDEADBEEF, i


def test_rdna2_vop3_literal_is_three_dwords():
    """VOP3/VOP3P append a literal dword when a 9-bit source field is 255.

    This is the vendor's rule (ReadRdnaLiteralOperands) and the largest boundary
    fix so far; the walker must count the third dword or every later boundary
    drifts. Only the vector and scalar decoders ever append a literal, which is
    why the memory/image/export families stay two dwords."""
    sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
    import rdna2_classify as rc
    vop3 = 0x35 << 26                      # family() == "VOP3"
    assert rc.family(vop3) == "VOP3"
    # src0 field (bits [8:0]) == 255 -> literal, three dwords
    w_lit = [vop3, 0x000000FF, 0xDEADBEEF, 0xBF810000]
    assert rc.instr_length(w_lit, 0) == (3, "VOP3")
    assert rc.vop3_has_literal(w_lit, 0)
    # src1 field (bits [17:9]) == 255 also counts
    w_lit1 = [vop3, 0xFF << 9, 0, 0]
    assert rc.instr_length(w_lit1, 0)[0] == 3, hex(w_lit1[1])
    # src2 field (bits [26:18]) == 255 counts too, whatever the opcode names
    w_lit2 = [(0x35 << 26) | (0x140 << 16), 0xFF << 18, 0, 0]
    assert rc.instr_length(w_lit2, 0)[0] == 3, hex(w_lit2[1])
    # no field is 255 -> two dwords
    w_plain = [vop3, 0x01020304, 0, 0]
    assert rc.instr_length(w_plain, 0) == (2, "VOP3")
    # the memory families are always two dwords; a walk must keep that invariant
    for top, fam in ((0x3D, "SMEM"), (0x38, "MUBUF"), (0x3C, "MIMG")):
        w = [top << 26, 0, 0, 0]
        assert rc.family(w[0]) == fam
        assert rc.instr_length(w, 0)[0] >= 2


# --------------------------------------------------------------- decoder_gap --
def test_decoder_gap_selftest_and_skip_convention():
    """The decoder-gap harness must bucket reasons and SKIP (77) when the decoder
    binary is absent, rather than reporting a fake zero."""
    sys.path.insert(0, TOOLS)
    import decoder_gap
    assert decoder_gap.selftest() == 0
    assert decoder_gap.normalize_reason(
        "VOP3 source modifiers are not implemented at program counter 8") == \
        "VOP3 source modifiers are not implemented"
    assert decoder_gap.main([]) == 77, "no decoder -> SKIP, not a false pass"


# ------------------------------------------------------------ fssm_bindings --
def test_fssm_bindings_selftest_and_container_parse():
    """The shader-local binding manifest extraction must assert only verified
    boundaries: the trailing pad, the binding region, and the name record. It must
    refuse a payload with no name marker."""
    sys.path.insert(0, TOOLS)
    import fssm_bindings
    assert fssm_bindings.selftest() == 0
    cs = _shader_containers()
    if not cs:
        print("SKIP (artifacts not linked)")
        return
    names_ok = 0
    for f in cs:
        r = fssm_bindings.dump(f)
        assert r["bindingBytes"] % 4 == 0, r
        assert r["fssmVersion"] == 0x101, r
        if r["name"].endswith("_Wrapped"):
            names_ok += 1
    assert names_ok == len(cs), "a name record failed to parse: %d/%d" % (names_ok, len(cs))


def test_fssm_bindings_corpus_name_record():
    """Corpus-wide: every container's tail must carry a name record, and the
    embedded name must match the container name except where the filename carries
    a game-level variant prefix (A/B/C..., AMSNC vs MSNC, APS vs PS). That
    distinction is the reason the payload is authoritative for the base name but
    the container name is the better source of the stage variant."""
    import glob
    d = os.path.join(ROOT, "artifacts", "shaders")
    if not os.path.isdir(d):
        print("SKIP (artifacts not linked)")
        return
    files = sorted(glob.glob(os.path.join(d, "*", "*.dxbc")))
    assert len(files) > 100, "unexpectedly small shader tree"
    sys.path.insert(0, TOOLS)
    import fssm_bindings
    exact = variant = 0
    for f in files[::40]:
        r = fssm_bindings.dump(f)
        stem = os.path.basename(f)[:-5].split(".", 1)[0]
        if r["name"] == stem:
            exact += 1
        elif r["name"] and (stem.endswith(r["name"]) or r["name"].endswith(stem)
                            or stem in r["name"]):
            variant += 1          # filename = variant prefix and/or truncated stem
        else:
            raise AssertionError("unexplained name mismatch: %r vs %r" % (r["name"], stem))
    assert exact + variant == len(files[::40]), (exact, variant)


# --------------------------------------------------------------- mesh_classify --
def test_mesh_classify_selftest_and_wiring():
    """The mesh/AS surface tool must report family presence and stay offline for
    its self-test. Presence, not exact counts: the walker's counts are not fitted."""
    sys.path.insert(0, TOOLS)
    import mesh_classify
    assert mesh_classify.selftest() == 0
    import subprocess
    r = subprocess.run([sys.executable, os.path.join(TOOLS, "mesh_classify.py"),
                        "--selftest"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


# --------------------------------------------------------------- phase1_probe --
def test_phase1_probe_selftest_and_stage1_done():
    """The phase-1 probe must run offline, classify stages from names, and report
    stage 1 working, the boundary gate done, and no HLSL emitter yet -- never
    claim the loop is finished."""
    import struct
    sys.path.insert(0, TOOLS)
    import phase1_probe
    assert phase1_probe.selftest() == 0
    # the boundary gate: accept a walk that ends on s_endpgm + pad, reject one
    # that never reaches s_endpgm
    s_endpgm, pad = 0xBF810000, 0xBF9F0000
    ok, nw, ni, cov, tail = phase1_probe.boundary_verdict(
        struct.pack("<4I", s_endpgm, pad, pad, pad))
    assert ok and cov == nw == 4 and tail == 1, (ok, nw, cov, tail)
    ok2 = phase1_probe.boundary_verdict(struct.pack("<2I", pad, pad))[0]
    assert not ok2, "a walk with no s_endpgm must not pass the gate"
    cs = _shader_containers()
    if not cs:
        print("SKIP (artifacts not linked)")
        return
    rows = phase1_probe.probe(cs[0])
    states = {n: s for n, s, _ in rows}
    assert states["1 FSSM -> RDNA2"] == "DONE", states
    assert states["2b boundary model"] == "DONE", states
    assert states["3 IR -> HLSL"] == "PARTIAL", states
    # without a decoder stage 2 stays blocked and the loop is not claimed closed
    assert states["2 RDNA2 -> IR"] == "BLOCKED", states


# ---------------------------------------------------------------- hlsl_emit --
def test_rdna2_vop1_opcode_is_not_the_destination_field():
    """vop1_opcode read bits 24:17 -- which is the destination register -- so
    every VOP1 reported its dst as its opcode. The opcode is at bits 16:9
    (measured 100% against the decoder over 108,591 instructions), and the
    inline-constant table makes src0=0x80 mean the integer 0, not 0.0."""
    sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
    import rdna2_classify as rc
    word = 0x7E040280                          # v_mov_b32 v2, 0 per the decoder
    assert (word >> 17) & 0xFF == 2, "the destination really is v2"
    assert rc.vop1_opcode(word) == 0x01, hex(rc.vop1_opcode(word))
    assert rc.vop1_fields(word) == (2, 0x80), rc.vop1_fields(word)
    assert rc.inline_int(0x80) == 0 and rc.inline_int(0x81) == 1
    assert rc.inline_int(0xC0) == 64 and rc.inline_int(0x7F) is None
    assert rc.name_of("VOP1", word) == "V_MOV_B32", rc.name_of("VOP1", word)
    # VOP2 layout: dst[24:17], src1[16:9] 8-bit, src0[8:0]
    assert rc.vop2_fields(0x5E000502) == (0, 2, 258), rc.vop2_fields(0x5E000502)


def test_hlsl_emit_signature_and_body():
    """Stage 3 must emit exactly the container's ISG1/OSG1, and either emit a
    body or refuse it with the offending instruction named."""
    sys.path.insert(0, TOOLS)
    import hlsl_emit
    assert hlsl_emit.selftest() == 0
    cs = _shader_containers()
    if not cs:
        print("SKIP (artifacts not linked)")
        return
    checked = 0
    for c in cs:
        try:
            isg, osg = hlsl_emit.interface(c)
        except hlsl_emit.EmitterError:
            continue
        text = "\n".join(hlsl_emit.emit_struct("PSInput", isg))
        assert hlsl_emit.decls(text) == [hlsl_emit._decl_triple(e) for e in isg]
        assert len(hlsl_emit.decls(text)) == len(isg) >= 1
        checked += 1
        if checked >= 8:
            break
    assert checked > 0, "no container exposed an ISG1/OSG1"
    # the body is either modelled (and then it must return an expression to
    # store) or refused with the offending instruction named -- never silent
    for c in cs[:8]:
        try:
            body, out = hlsl_emit.emit_body(hlsl_emit.code_words(c))
        except hlsl_emit.EmitterError as ex:
            assert "opcode" in str(ex), ex
        else:
            assert out.startswith("float4(") and body, (body, out)


# -------------------------------------------------------------- phase1_close --
def test_phase1_close_helpers_and_skip_convention():
    """phase1_close must translate host paths to the Wine view, report SKIP (77)
    when the vendor compiler is absent rather than a fake pass, and only ever
    nominate a toolchain whose three paths actually exist.

    The full chain is exercised by gate G6 (CTest) and by --sweep, not here: it
    needs Wine, so it does not belong in a hermetic unit run.
    """
    sys.path.insert(0, TOOLS)
    import phase1_close
    assert phase1_close.selftest() == 0
    assert phase1_close.SKIP == 77
    assert phase1_close.zpath("/tmp/x") == "Z:\\tmp\\x", phase1_close.zpath("/tmp/x")
    tc = phase1_close.toolchain()
    if tc is not None:
        assert all(os.path.exists(p) for p in tc), tc


# --------------------------------------------------------------- gfx10_vop3 --
def test_gfx10_vop3_selftest_and_modifier_role():
    """The VOP3 decoder must decode the modifier fields and must not report them
    as modifiers where the same bits are a scalar destination."""
    sys.path.insert(0, os.path.join(ROOT, "components", "shader-bridge"))
    import gfx10_vop3 as v
    assert v.selftest() == 0
    # VOP3B is a short opcode list: sdst, not a modifier
    assert v.modifier_role(0x129, False) == "sdst"      # v_sub_co_ci_u32
    assert v.modifier_role(0x16d, False) == "sdst"      # v_div_scale_f32
    assert v.modifier_role(0x30f, False) == "sdst"      # v_add_co_u32
    # everything else carries abs/opsel, including the spaces once wrongly sdst
    assert v.modifier_role(0x101, False) == "modifiers"
    assert v.modifier_role(0x150, False) == "modifiers"
    assert v.modifier_role(0x182, False) == "modifiers"
    # VOP3P always uses its own modifier layout
    assert v.modifier_role(0x000, True) == "modifiers"


# ------------------------------------------------------------ decode_coverage --
def test_decode_coverage_selftest():
    """The decode census must count a modifier only in a modifier-field space."""
    sys.path.insert(0, TOOLS)
    import decode_coverage
    assert decode_coverage.selftest() == 0


# ----------------------------------------------------------- decoder_blockers --
def test_decoder_blockers_names_the_failing_opcode():
    """The decoder's messages carry no opcode, so the blocker ranking must read
    it back: from the word at the reported pc, or the raw word in the message."""
    sys.path.insert(0, TOOLS)
    import decoder_blockers as db
    # VOP2 encoding 0x24 sits in bits [30:25]; message names the family only
    words = [0, 0, 0x24 << 25]
    r = db.reason_of("x.rdna2: FAIL VOP2 opcode is not implemented at pc 0x8", words)
    assert "opcode=0x24" in r, r
    # an unknown family is named from the raw word the message already carries
    r = db.reason_of("FAIL unknown RDNA instruction family raw word 0x%08x"
                     % ((0x39 << 26) | 1), [])
    assert "family=0x39" in r, r


# ------------------------------------------------------------------- runner --
def _dxbc_container(chunks):
    """Build a minimal DXBC container from [(fourcc, payload)]."""
    n = len(chunks)
    header = b"DXBC" + b"\0" * 24 + struct.pack("<I", n)
    off = 32 + 4 * n
    offs, body = [], b""
    for fourcc, payload in chunks:
        offs.append(off + len(body))
        body += fourcc + struct.pack("<I", len(payload)) + payload
    return header + struct.pack("<%dI" % n, *offs) + body


def _xbch_payload(fssm, declare=None, version=3):
    """A DXIL-chunk body carrying one zlib-compressed FSSM payload."""
    z = zlib.compress(fssm)
    usize = len(fssm) if declare is None else declare
    return b"XBCH" + struct.pack("<5I", version, len(z), 0, usize, 0) + z


def test_fssm_lib_refuses_malformed_containers():
    """The Python container parsers read every shader in the corpus, and the C++
    parser is already tested against malformed input. These are the cases that
    used to raise something unhelpful or nothing at all."""
    import fssm_lib

    fssm = b"FSSM" + struct.pack("<I", 0x101) + b"\0" * 60
    good = _dxbc_container([(b"DXIL", _xbch_payload(fssm))])

    # positive control: the shape we accept must still parse
    assert fssm_lib.fssm_from_dxbc(good) == fssm

    def refuses(blob, why):
        try:
            fssm_lib.fssm_from_dxbc(blob)
        except ValueError:
            return
        raise AssertionError("accepted a blob that should be refused: " + why)

    refuses(b"DXBC", "truncated header")
    refuses(b"NOPE" + good[4:], "wrong magic")
    refuses(good[:28] + struct.pack("<I", 0) + good[32:], "zero chunk count")
    refuses(good[:28] + struct.pack("<I", 1 << 20) + good[32:], "chunk count larger than the file")
    refuses(_dxbc_container([(b"DXIL", b"")])[:-4], "chunk payload past the end")
    refuses(_dxbc_container([(b"DXIL", _xbch_payload(fssm)),
                             (b"DXIL", _xbch_payload(fssm))]), "duplicate chunk tag")
    refuses(_dxbc_container([(b"HASH", b"xxxx")]), "no DXIL chunk")
    refuses(_dxbc_container([(b"DXIL", b"HASH" + b"\0" * 32)]), "no XBCH section")
    # a stream that inflates past what it declares is cut off, not trusted
    refuses(_dxbc_container([(b"DXIL", _xbch_payload(fssm, declare=16))]),
            "inflates past the declared size")
    # and a payload that is not FSSM must be named, not asserted (assert is
    # stripped under python -O)
    refuses(_dxbc_container([(b"DXIL", _xbch_payload(b"NOPE" + b"\0" * 60))]),
            "decompresses to something that is not FSSM")


def test_notimpl_census_matches_this_doc():
    """G5: the refusal census and docs/notimpl-census.md agree.

    The point of the doc is that it cannot overstate coverage. If a refusal is
    implemented (or a new one added) and the table is not regenerated, this fails
    -- a hand-typed count is exactly the thing that drifts.
    """
    import notimpl_census

    c = notimpl_census.census()
    con = c["console"]
    mods = c["modules"]

    # Never vacuous: every interface and every module that has refusals must be
    # seen, so a scanner that silently stops matching fails here.
    assert con["total"] == 115, con["total"]
    assert con["refused"] == 102, con["refused"]
    for iface in con["interfaces"]:
        assert iface["refused"] > 0, iface["struct"]
        assert len(iface["names"]) == iface["refused"]
    # Every module that refuses something must be seen. audio-shim is no longer in
    # this list on purpose: chad, xapu, the APU heap, and now the ACP command
    # channel answer for themselves, so the module has no refusals left to count.
    for comp in ("components/memory-adapter",
                 "components/game-input", "components/game-runtime",
                 "components/runtime-bridge", "components/xcrdapi"):
        m = mods[comp]
        assert m["exports"] or m["direct"] or m["named"], comp

    total = (con["refused"]
             + sum(len(m["exports"]) + len(m["direct"]) + len(m["named"])
                   for m in mods.values()))
    assert total == 170, total

    doc = open(os.path.join(ROOT, "docs", "notimpl-census.md")).read()
    for line in notimpl_census.render(c).splitlines():
        if line.startswith("|"):
            assert line in doc, "census row not in docs/notimpl-census.md: " + line


def test_console_slot_layout_matches_the_header_record():
    """G5: the committed slot order is the console header's order, and the
    absolute positions agree with a retail title's measured call sites.

    This is the check that would have caught the missing
    CreateComponentPlacedResourceX1: with it absent, every slot after 77 was one
    position early and the measured 78/79/80 matched nothing.
    """
    import json
    tsv = os.path.join(ROOT, "docs", "console-vtable-layout.tsv")
    text = open(tsv).read()
    # the column line is itself a comment (it starts with '#'), so it is not data
    assert "# interface\tabs_slot\tblock_index\tname\tret" in text
    rows = [ln.rstrip("\n").split("\t") for ln in text.splitlines()
            if ln.strip() and not ln.startswith("#")]
    data = json.load(open(os.path.join(ROOT, "components", "extension-wrapper",
                                       "console_slots.json")))
    cat = ("ID3D12Device", "ID3D12GraphicsCommandList", "ID3D12XboxDmaCommandList")

    seen = {}
    for iface, catname in zip(data["interfaces"], cat):
        base = iface["abs_base"]
        # columns: interface, abs_slot, block_index, name, ret
        mine = [r for r in rows if r[0] == catname]
        assert len(mine) == len(iface["slots"]), (catname, len(mine), len(iface["slots"]))
        for i, s in enumerate(iface["slots"]):
            r = mine[i]
            assert r[3] == s["name"], (catname, i, r[3], s["name"])
            assert int(r[1]) == base + i, (catname, i, r[1], base + i)
            assert int(r[2]) == i
            seen[s["name"]] = int(r[1])

    # the three a retail title was measured calling, from its own dispatch
    assert seen["SetFrameIntervalX"] == 78, seen["SetFrameIntervalX"]
    assert seen["ScheduleFrameEventX"] == 79, seen["ScheduleFrameEventX"]
    assert seen["WaitFrameEventX"] == 80, seen["WaitFrameEventX"]
    # and the one that was missing from the committed data
    assert seen["CreateComponentPlacedResourceX1"] == 77
    assert seen["CreatePlacedResourceX"] == 44


def main():
    tests = [(n, f) for n, f in sorted(globals().items())
             if n.startswith("test_") and callable(f)]
    failed = 0
    for name, fn in tests:
        try:
            fn()
            print("  ok   %s" % name)
        except Exception as ex:
            failed += 1
            print("  FAIL %s: %s" % (name, ex))
    print("%d tests, %d failures" % (len(tests), failed))
    return failed


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
