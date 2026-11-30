# E_NOTIMPL census

Every place this layer refuses a call, counted from the tree rather than typed by
hand. AGENTS.md §4 grades each shim call real / recorded / **refused**; this file
is the receipt for the third word. Regenerate with:

    tools/notimpl_census.py            # the table below
    tools/notimpl_census.py --list     # plus every refused name
    tools/notimpl_census.py --json     # machine-readable

The console-slot numbers come from `tools/gen_console_slots.py::classify`, the
same function that generates the stubs — the rule is imported, not copied. The
gate `tests/test_tools.py::test_notimpl_census_matches_this_doc` fails when the
code and this table disagree, so implementing a refusal forces this file to be
updated in the same commit.

## The count

| Module | Refused entry points | Form |
|---|---:|---|
| extension-wrapper: ID3D12DeviceX | 33 | generated slot stubs (38 slots) |
| extension-wrapper: ID3D12GraphicsCommandListX | 44 | generated slot stubs (45 slots) |
| extension-wrapper: ID3D12ConsDmaCommandList | 5 | generated slot stubs (10 slots) |
| components/audio-shim | 23 | 23 exported stub, 1 log-only |
| components/extension-wrapper | 1 | 1 return, 4 log-only, 2 gate assertion |
| components/game-input | 23 | 23 return |
| components/game-runtime | 5 | 5 return, 2 log-only |
| components/memory-adapter | 22 | 22 exported stub, 1 log-only |
| components/runtime-bridge | 3 | 3 return, 1 log-only |
| components/xcrdapi | 3 | 3 named refusal, 1 log-only |
| tests | 0 | 12 gate assertion |
| **total** | **162** | 82 slots, 45 exports, 32 returns, 3 named refusals |

Not entry points: 10 log-only refusals (void methods — the log *is* the only
signal), 14 gate assertions that **require** a refusal.

Reading the units:

- **82 slots** — of the 93 console extension positions in `console_slots.json`,
  82 are emitted as `refuse_slot(n)` stubs. 11 are implemented (5 device
  methods, `RSSetDepthBiasX`, and 5 DMA-list methods whose declarations are
  covered by a base override). The share of the console surface this layer
  actually serves is therefore **11/93**, not "most of it".
- **45 exports** — 23 audio (`chad`/`xapu`/`AcpHal`) and 22 `xg_xs`. `xg_xs`
  implements 5 of its 27 exports; audio implements none, by construction.
- **32 returns** — 23 `IGameInput*`, 5 game-runtime, 3 d3d12_xs free functions,
  1 `CreateCommandQueueX`.
- **3 named** — `xcrdapi`'s `CreateQueue`, `CreateQueue1`, `CreateStatusArray`
  through the shared `refused()` helper.

Not in this census, same grading: `shader-bridge` refuses the whole RDNA2 → DXIL
chain with internal codes 10 (no decoder for native VOP3 modifiers) and 11 (no
synthesised binding record), not with `E_NOTIMPL`.

## Three kinds of blocker, which need three different responses

### A. No PC counterpart — the refusal is the product

Keep refusing, keep naming. This is 23 audio exports (SHAPE unit, XMA decoder,
XDSP: hardware that has no PC equivalent), `CreateCommandQueueX` (shader-based
command queue), `InternalDriverCallX` (private runtime↔UMD channel), 20 of the
23 game-input methods (raw device reports/IOCTL, aggregate devices, dispatcher),
`XGameUiShowPlayerProfileCardAsync` / `XGameUiShowTextEntryAsync` (no platform
UI), and the console tiling/DCC/BVH layout math in `xg_xs`, which depends on
descriptor tables not recoverable from the artifacts in hand.

### B. Knowledge, not capability — unblockable

`XGComputeBufferLayout`, the three `XGComputeTexture*Layout`, `XGEncode/DecodeDCC`,
`XGShuffleTextureBufferForDirectStorage`, `XGValidateDescriptor`,
`XGSetHardwareVersion` and the two computer creators refuse because their
signatures are not recovered. `XGCreateTextureComputer` is the milestone v0.6.0
blocker. These are not "impossible", they are "not yet known"; each needs the
same evidence the five implemented `xg_xs` entries got (vendor DLL + oracle).

**Cheapest item in the whole census:** the five game-input reading methods
(`GetCurrentReading`, `GetNextReading`, `GetPreviousReading`,
`GetTemporalReading`, `RegisterReadingCallback`). Their blocker is only the
`IGameInputReading` layout, and that interface is not console-specific —
Microsoft ships GameInput on PC as a redistributable using the same header. An
XInput-backed reading would replace a dead phantom pad with live input, which is
the largest gameplay-visible gap in this list.

### C. Implementable with what is already here — work items

1. **`FillRawBuffer` / `FillMemoryWithPattern`** (2 sites, both `void`, so the
   title currently gets *no* signal at all). The destination is a uniform 4-byte
   value: a mapped UPLOAD-heap buffer pre-filled once, then `CopyBufferRegion`
   in chunks under a `COPY_DEST` transition. No compute shader, no shader
   compiler — `shader-bridge` is not on the critical path for this.
2. **The DMA-list hands** (`CopyMemoryToMemoryX`, `FillMemoryWith32BitValueX`,
   `Write64BitValueBottomOfPipeX`, `Wait64BitValueX`, `KickoffX`) are already
   implemented and are the model the graphics-list equivalents should copy:
   `CopyMemoryToMemoryX`, `CopyTextureRegionX`, `CopyResourceX`,
   `ExecuteCommandListsX`, `CloseBundleX` are 1:1 PC operations refused only
   because their console signatures are declared `(...)`. Each one needs a call
   site measured (the same `tools/device_slot_usage.py` route used for slots
   78–80), not a guess.
3. **`xcrdapi` queues** — `DStorageGetFactory` is real; `CreateQueue`/
   `CreateQueue1`/`CreateStatusArray` could map onto a DirectStorage queue.
   Blocked on the same header knowledge as B, so it belongs after the queue
   descriptor is recovered.

## The item that gates everything else

The console slot block's **origin is unsettled past slot 54**: a retail title
calls `SetFrameIntervalX`/`ScheduleFrameEventX`/`WaitFrameEventX` at slots
78–80, which is not where an appended block after `ID3D12Device4` would put them
(see `console_extensions.h`). Implementing more of the 82 refused slots before
that is settled risks serving a method at the wrong index — the one failure mode
worse than refusing. Settle the block origin first; then the slot list becomes a
work queue instead of a hazard.

## When a refusal becomes real: the gate changes too

These gates currently assert that a call **must** refuse. Implementing the
method means rewriting the assertion to check the new behaviour — never deleting
it:

| Gate | Asserts |
|---|---|
| G3 `wrapper_selftest` (in `wrap.cpp`) | `CreateCommandQueueX` and device slot 37 `CreateCounterSetX` return `E_NOTIMPL` |
| G12 `game_runtime_selftest` | unmapped XASYNC slots (3, 20) and unnamed slots (3, 30) refuse |
| G13 `xcrdapi_selftest` | `CreateQueue`, `CreateQueue1`, `CreateStatusArray` refuse and null the out pointer |

Also worth a decision rather than a patch: `XGInitializeLibrary`,
`XGTerminateLibrary`, `XGEnterExclusiveLock`, `XGLeaveExclusiveLock`,
`XGEnableExclusiveLocking` are refused with `E_NOTIMPL`, but this shim has no
library state to initialise and no lock to take. A title that tests the HRESULT
reads that as "the tiling library failed to start". §4 calls that *recorded*
(understood, not honoured, divergence stated), not *refused* — but the exported
prototype is `(void)`, so the change needs signature evidence first. Do not flip
them to `S_OK` on the strength of this note alone.