# AGENTS.md — read this before touching the tree

This repository has rules that were learned by breaking them. Read this file, then
the docs it points at, before writing code. Most of what follows is not style
preference: each item is a mistake that cost a real debugging session.

## 1. Read these first, in this order

| Doc | Why |
|---|---|
| [`docs/MILESTONES.md`](docs/MILESTONES.md) | the version ladder. Tagging rules live here. |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | what each component is for and why it exists. |
| [`docs/ROADMAP.md`](docs/ROADMAP.md) | phase order and what is deliberately not started. |
| [`docs/BUILDING.md`](docs/BUILDING.md) | build/test commands, per-platform gotchas. |
| [`docs/dll-surface.md`](docs/dll-surface.md) | the console export surface and what is verified. |

## 2. Versioning: a tag is a milestone, not a checkpoint

`docs/MILESTONES.md` defines each version by **exit criteria**. A tag may be placed
only when every criterion for that version is met.

- Do **not** tag for "a subsystem landed", "a big commit", or "work feels done".
- Do **not** bump the minor version to signal progress. While pre-milestone, stay put.
- The tags `v0.1.0`–`v0.3.0` predate the ladder. They mark commits, not milestones,
  and must not be read as milestones.
- Never move or delete a tag without saying so explicitly in the commit/message.

Check the ladder before tagging. If the criteria are unmet, the honest action is no
tag, and a line in the report saying which criteria are still open.

## 3. ABI discipline: order is behaviour

Vtable position *is* the ABI. A method at the wrong index is worse than a method
that refuses, because it silently jumps into unrelated code.

- Recover slot orders from evidence — the vendor header, the public static
  libraries, a sibling project that already mapped it (VIctory, GPL-3.0).
- Never invent an order, and never guess a signature to fill a gap.
- Commit the recovered table as data (`components/extension-wrapper/console_slots.json`)
  and **generate** the code from it, so hand-editing cannot reorder it.

## 4. Grade every call: real, recorded, or refused

Every shim call resolves to exactly one of three outcomes, and the log must say which:

- **real** — actually translated to PC behaviour;
- **recorded** — understood but not honoured, with the divergence stated;
- **refused** — returns a real failure HRESULT, naming the method and ABI offset.

A silent success is a bug. "It returned S_OK" is only acceptable if it really worked.

A refusal is the **last** resort, not the default. `E_NOTIMPL` on a whole method the
layer could implement is a bug with extra steps: implement it, or refuse with the
blocker named *and* the work item that closes it. The same reason given twice, two
releases apart, is a document that was never written — not a state of the world.

## 5. Gates must assert something real

`cmake -S . -B build && cmake --build build --parallel && ctest --test-dir build`

- A gate that passes when its input is missing is worse than no gate. Use skip code
  **77**, never `return 0`, for "could not run".
- Assert **what** resolved, not just **that** something resolved. A name that binds
  to the vendor's own DLL looks identical to a correct bind unless the path is checked.
- An ad-hoc probe is not the suite. It is evidence for one behaviour; say so.

## 6. This repository is public

- No vendor binaries, no game data, no absolute paths, no GDK install paths, no
  acquisition notes, no internal hostnames.
- `artifacts/` is gitignored working state. If a claim needs to be true for a reader,
  the tooling behind it belongs in `tools/`, and the conclusion in `docs/`.

## 7. Working alongside other agents

- Commit small and often; a long-running uncommitted tree is a merge conflict waiting.
- **Never** `git pull --rebase`, `--autostash` or `git stash` while another agent is
  working in the same tree: the stash window reverts their edits to HEAD and anything
  they write in it is lost or conflicted. Push your own commits and let the other
  session integrate. Never force-push, never rewrite shared history.
- Stage only your own paths. Do not `git add -A` in a shared tree.
- If a file you did not write appears modified, it belongs to someone else — leave it.

## 8. Evidence, not narration

- Run the thing before claiming it works, and paste the real output.
- If blocked, name the blocker and the next possible action; do not substitute a
  plausible description for a result.
- When you fix a defect, add the check that would have caught it.

## 9. Layout

    components/   one directory per shim/DLL; each owns its interface
    tools/        generators, parsers, oracles (stdlib Python where possible)
    tests/        the CTest gates; each maps to a G-number in docs
    docs/         committed conclusions; `artifacts/` holds scratch notes

Generated code is never edited by hand. If a generator exists, change the generator
and its committed input, then regenerate.

## 10. No half-assed implementation: the full way, or no way

A refusal that names its blocker is finished work. A half-implementation is not.

- **Either implement the whole call, or leave it refused.** Do not forward the easy
  half of a method, do not accept a signature "for now", do not wire a path that
  only works when the caller happens to pass what you assumed. Partial behaviour
  that looks like success is the silent-success bug of §4 with a longer fuse.
- "Full" means: the real behaviour, the ABI the header or the evidence states, the
  failure paths handled, a gate that exercises it, and the census in
  `docs/notimpl-census.md` updated in the same commit.
- If the full implementation is not possible today, the deliverable is **no code
  change plus a documented blocker**: what is missing (a header, a measurement, a
  PC primitive), what would close it, and where it is recorded. That is a result.
  A stub that pretends, or a partial path that is only correct for one caller, is
  not — revert it.
- The same rule applies to docs: never write that something is implemented when
  only a path through it is. "Not yet implemented, because X" is always an
  acceptable sentence; "implemented" followed by an exception is not.
