#!/usr/bin/env python3
"""Offline index + search over the GDK's shipped HTML help archive (GDK.chm).

The GDK kit ships its entire reference as a single compressed HTML-help archive
(``Documentation/GDK.chm``, ~644 MB, ~5,800 HTML pages).  That archive is a
durable, licence-bound offline copy of the same content served at
learn.microsoft.com/gaming/gdk -- so behaviour questions about ``XMem*`` /
``D3D12Xbox*`` / ``DXGIX*`` can be answered from disk instead of the web.

This tool is deliberately dependency-light: Python 3 standard library plus the
``7z`` command-line tool used only to unpack the CHM.  Nothing here bakes in a
machine-local path; the CHM location and cache directory come from argv or the
environment.

Usage
-----
    # Unpack the CHM and build the flat JSON index (idempotent; --force to redo)
    python3 tools/gdkdocs.py extract
    python3 tools/gdkdocs.py extract --chm /path/to/GDK.chm --cache /tmp/gdkcache

    # Search the index offline (case-insensitive regular expression)
    python3 tools/gdkdocs.py search 'GetCurrentTimestamp'
    python3 tools/gdkdocs.py search 'working set' -C 3
    python3 tools/gdkdocs.py search 'PrefetchMemory' --limit 5

Inputs (all overridable; no absolute paths are compiled in)
    --chm PATH    path to GDK.chm.  Default: $SCARAB_GDK_CHM if set, else
                  $SCARAB_GDK_ROOT/Documentation/GDK.chm (or $GDKX/...).
    --cache DIR   cache directory.  Default: $SCARAB_GDK_CACHE if set, else
                  <repo>/artifacts/gdkdocs-cache (gitignored).

Outputs
    <cache>/pages/index.json   flat list of {page_path, title, url, text}
    <cache>/chm/               the 7z extraction (gitignored; never committed)
"""

from __future__ import annotations

import argparse
import html
import json
import os
import re
import shutil
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEX_NAME = "index.json"
SEVEN_ZIP = os.environ.get("SCARAB_7Z", "7z")

# Boilerplate lines that the CHM templates repeat on every page; dropped so a
# search hit is real prose rather than the site chrome.
BOILERPLATE = re.compile(
    r"^(Table of contents|Feedback|Was this page helpful\??|Ask Learn|"
    r"Exit editor mode|Reading mode|Add to Plans|Edit|Copy Markdown|Print|"
    r"View this topic online:.*)$",
    re.IGNORECASE,
)
URL_RE = re.compile(r'href="(https?://learn\.microsoft\.com[^"]+)"', re.IGNORECASE)
TITLE_RE = re.compile(r"(?is)<title[^>]*>(.*?)</title>")
H1_RE = re.compile(r"(?is)<h1[^>]*>(.*?)</h1>")


def resolve_chm(explicit: str | None) -> str:
    """Locate GDK.chm from argv, then env, never from a hardcoded path."""
    if explicit:
        return explicit
    env_file = os.environ.get("SCARAB_GDK_CHM")
    if env_file:
        return env_file
    for var in ("SCARAB_GDK_ROOT", "GDKX", "GDK_ROOT"):
        root = os.environ.get(var)
        if root:
            return os.path.join(root, "Documentation", "GDK.chm")
    sys.exit(
        "error: no CHM path. Pass --chm PATH or set SCARAB_GDK_ROOT "
        "(e.g. SCARAB_GDK_ROOT='/path/to/Microsoft GDK')."
    )


def resolve_cache(explicit: str | None) -> str:
    """Cache dir from argv, then env, else a gitignored repo-local default."""
    if explicit:
        return explicit
    env_cache = os.environ.get("SCARAB_GDK_CACHE")
    if env_cache:
        return env_cache
    return os.path.join(REPO_ROOT, "artifacts", "gdkdocs-cache")


def html_to_text(raw: str) -> str:
    """HTML -> readable plain text.

    Strips script/style/head wholesale, turns block-closing tags into newlines,
    drops remaining tags, unescapes entities and collapses runs of whitespace.
    """
    t = re.sub(r"(?is)<(script|style|head)[^>]*>.*?</\1>", " ", raw)
    t = re.sub(r"(?is)<!--.*?-->", " ", t)
    # Block-level closers become line breaks so paragraphs stay separable.
    t = re.sub(r"(?i)</(p|div|tr|li|h[1-6]|pre|table|blockquote)>", "\n", t)
    t = re.sub(r"(?i)<br\s*/?>", "\n", t)
    # Keep table cells on one line but visually separated.
    t = re.sub(r"(?i)</t[dh]>", " | ", t)
    t = re.sub(r"(?is)<[^>]+>", "", t)
    t = html.unescape(t)
    t = t.replace("\xa0", " ")
    t = re.sub(r"[ \t]+", " ", t)
    t = re.sub(r"\n\s*\n+", "\n", t)
    lines = [ln.strip() for ln in t.splitlines()]
    out = [ln for ln in lines if ln and not BOILERPLATE.match(ln)]
    return "\n".join(out).strip()


def page_title(raw: str, text: str) -> str:
    m = TITLE_RE.search(raw) or H1_RE.search(raw)
    if m:
        title = re.sub(r"(?is)<[^>]+>", "", m.group(1))
        title = html.unescape(title).strip()
        if title:
            return re.sub(r"\s+", " ", title)
    return text.splitlines()[0] if text else ""


def canonical_url(raw: str) -> str:
    m = URL_RE.search(raw)
    return m.group(1) if m else ""


def cmd_extract(args: argparse.Namespace) -> int:
    chm = resolve_chm(args.chm)
    cache = resolve_cache(args.cache)
    if not os.path.isfile(chm):
        sys.exit(f"error: CHM not found: {chm}")

    chm_dir = os.path.join(cache, "chm")
    pages_dir = os.path.join(cache, "pages")
    index_path = os.path.join(pages_dir, INDEX_NAME)

    if os.path.isfile(index_path) and not args.force:
        print(f"index already present: {index_path} (use --force to rebuild)")
        return 0

    if shutil.which(SEVEN_ZIP) is None:
        sys.exit(f"error: '{SEVEN_ZIP}' not found on PATH (required to unpack the CHM)")

    if args.force and os.path.isdir(chm_dir):
        shutil.rmtree(chm_dir)
    os.makedirs(chm_dir, exist_ok=True)

    print(f"unpacking {chm}\n     -> {chm_dir} ...")
    subprocess.run(
        [SEVEN_ZIP, "x", chm, f"-o{chm_dir}", "-y"],
        check=True,
        stdout=subprocess.DEVNULL,
    )

    html_files = []
    for root, _dirs, files in os.walk(chm_dir):
        for name in files:
            if name.lower().endswith((".htm", ".html")):
                html_files.append(os.path.join(root, name))
    html_files.sort()
    print(f"found {len(html_files)} HTML pages; building index ...")

    os.makedirs(pages_dir, exist_ok=True)
    records = []
    for i, path in enumerate(html_files, 1):
        rel = os.path.relpath(path, chm_dir)
        with open(path, encoding="utf-8", errors="replace") as fh:
            raw = fh.read()
        text = html_to_text(raw)
        records.append(
            {
                "page_path": rel,
                "title": page_title(raw, text),
                "url": canonical_url(raw),
                "text": text,
            }
        )
        if i % 1000 == 0:
            print(f"  indexed {i}/{len(html_files)}")

    with open(index_path, "w", encoding="utf-8") as fh:
        json.dump(records, fh, ensure_ascii=False)

    print(f"indexed {len(records)} pages -> {index_path}")
    return 0


def cmd_search(args: argparse.Namespace) -> int:
    cache = resolve_cache(args.cache)
    index_path = os.path.join(cache, "pages", INDEX_NAME)
    if not os.path.isfile(index_path):
        sys.exit(f"error: no index at {index_path}; run `gdkdocs.py extract` first")

    try:
        pattern = re.compile(args.regex, re.IGNORECASE)
    except re.error as exc:
        sys.exit(f"error: bad regex {args.regex!r}: {exc}")

    with open(index_path, encoding="utf-8") as fh:
        pages = json.load(fh)

    ctx = args.context
    shown = 0
    for page in pages:
        lines = page["text"].splitlines()
        hits = [n for n, ln in enumerate(lines) if pattern.search(ln)]
        if not hits:
            continue
        shown += 1
        print("=" * 78)
        print(f"{page['page_path']}  ::  {page['title']}")
        if page.get("url"):
            print(f"  {page['url']}")
        print("-" * 78)
        # Merge overlapping context windows into one set of line numbers.
        wanted = set()
        for n in hits:
            wanted.update(range(max(0, n - ctx), min(len(lines), n + ctx + 1)))
        prev = None
        for n in sorted(wanted):
            if prev is not None and n != prev + 1:
                print("  ...")
            marker = ">" if n in hits else " "
            print(f"{marker} {lines[n]}")
            prev = n
        print()
        if args.limit and shown >= args.limit:
            break

    if shown == 0:
        print(f"no pages matched {args.regex!r}")
        return 1
    print(f"[{shown} page(s) matched {args.regex!r}]")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="gdkdocs.py",
        description="Offline index and search over the GDK's GDK.chm documentation.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_ext = sub.add_parser("extract", help="unpack the CHM and build the JSON index")
    p_ext.add_argument("--chm", help="path to GDK.chm (default: $SCARAB_GDK_ROOT/Documentation/GDK.chm)")
    p_ext.add_argument("--cache", help="cache directory (default: <repo>/artifacts/gdkdocs-cache)")
    p_ext.add_argument("--force", action="store_true", help="rebuild even if an index exists")
    p_ext.set_defaults(func=cmd_extract)

    p_search = sub.add_parser("search", help="search the offline index (case-insensitive regex)")
    p_search.add_argument("regex", help="regular expression to search for")
    p_search.add_argument("--cache", help="cache directory holding the index")
    p_search.add_argument("-C", "--context", type=int, default=2, help="context lines around each match (default 2)")
    p_search.add_argument("--limit", type=int, default=0, help="stop after N matching pages (0 = all)")
    p_search.set_defaults(func=cmd_search)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
