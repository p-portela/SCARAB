# Runtime surface audit

Every export the console-runtime shims provide, checked against the GDK headers,
so a "recovered" signature is never confused with a "declared" one. Three
categories:

- **Declared** — the GDK header states the signature; the shim must match it
  argument-for-argument.
- **Recovered** — no declaration exists in any shipped header (console-runtime
  internals a title imports by ordinal). The signature is inferred from call
  sites; it is a best effort, not a contract.
- **Refused** — the shim declines the call with an honest error rather than
  faking success.

## game-runtime (`xgameruntime.def`)

| Export | Header | Category | Signature status |
|---|---|---|---|
| `XGameRuntimeInitialize` | `XGameRuntimeInit.h` | Declared | matches `STDAPI XGameRuntimeInitialize()` |
| `XGameUiShowPlayerProfileCardAsync` | `XGameUI.h` | Declared | fixed: was `(void)`, now `(void*, void*, uint64_t)` |
| `XGameUiShowTextEntryAsync` | `XGameUI.h` | Declared | fixed: was `(void)`, now 6 args per header |
| `XGameUiShowPlayerProfileCardResult` | `XGameUI.h` | Declared | present in header; not currently exported |
| `XErrorReport` | — | Recovered | name appears only in a comment in `XError.h`; no declaration exists |
| `QueryApiImpl` | — | Recovered | not declared in console or PC headers |
| `InitializeApiImpl` / `Ex` / `Ex2` | — | Recovered | not declared in console or PC headers |
| `UninitializeApiImpl` | — | Recovered | not declared in console or PC headers |

The `XGameUi*` pair took zero arguments before this audit, on the reasoning that
x64 passes arguments in registers so a refusing stub touches nothing. That is
true, but it is not a contract — the declared arity is 3 and 6 respectively, and
a future title that inspects the block expects the call to look real. Both now
match the header. The `XGameUiTextEntryInputScope` enum is held as `uint32_t`
because the GDK header cannot be shipped here; the declared enum is
`enum class ... : uint32_t`, so width and ABI agree.

## xcrdapi (`xcrdapi.def`)

| Export | Header | Category | Signature status |
|---|---|---|---|
| `DStorageGetFactory` | `gen9/dstorage_xs.h` | Declared | matches `HRESULT WINAPI DStorageGetFactory(REFIID, void**)` |

## game-input (`gameinput.def`)

| Export | Header | Category | Signature status |
|---|---|---|---|
| `GameInputCreate` | `GameInput.h` | Declared | matches `STDAPI GameInputCreate(IGameInput**)` |

`STDAPI` is `__stdcall`, which is ignored on x64 (one calling convention), so the
shim's `extern "C" HRESULT` declaration is ABI-identical. The parameter is typed
as the shim's own opaque `Input*` rather than `IGameInput*`; the pointer is
opaque to the caller, so this is a naming difference, not a layout one.

## Method

`grep -rn "<symbol>" <gdk>/xbox/include` for each export, then compare the
declaration against the shim. A symbol that appears only inside a comment is
recorded as recovered, not declared — a comment is not a contract.
