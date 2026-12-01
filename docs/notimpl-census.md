# E_NOTIMPL census

Every place this layer refuses a call, counted from the tree rather than typed by
hand. AGENTS.md §4 grades each shim call real / recorded / **refused**, and §10
says a refusal that names its blocker is finished work while a half-implementation
is not; this file is the receipt for both. Regenerate with:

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
| extension-wrapper: ID3D12DeviceX | 32 | generated slot stubs (39 slots) |
| extension-wrapper: ID3D12GraphicsCommandListX | 44 | generated slot stubs (45 slots) |
| extension-wrapper: ID3D12ConsDmaCommandList | 5 | generated slot stubs (10 slots) |
| extension-wrapper: ID3D12GraphicsCommandListX (console-only slots) | 21 | generated slot stubs (21 slots) |
| components/extension-wrapper | 21 | 21 return, 4 log-only, 4 gate assertion |
| components/game-input | 22 | 22 return, 2 log-only |
| components/game-runtime | 4 | 4 return, 1 log-only |
| components/memory-adapter | 16 | 16 exported stub, 1 log-only |
| components/runtime-bridge | 3 | 3 return, 1 log-only |
| components/xcrdapi | 2 | 2 return, 2 log-only |
| tests | 0 | 9 gate assertion |
| **total** | **170** | 102 slots, 16 exports, 52 returns, 0 named refusals |

Not entry points: 11 log-only refusals (void methods), 13 gate assertions that *require* a refusal.

Reading the units:

- **102 slots** — 81 of the 94 console extension positions are emitted as
  `refuse_slot(n)` stubs; 13 are implemented (hand-written overrides in the
  wrapper plus the DMA-list methods covered by a base override). The other 21 are console
  graphics-list positions the PC header has no method for at all (`DispatchRaysX`,
  `SyncTopOfPipeX`, `PrefetchMemoryX`, ...), emitted as generated refusal thunks
  from `docs/console-graphics-list.tsv`.
- **16 exports** — all 16 are `xg_xs`, which implements 11 of its 27 exports. The
  audio shim contributes none: `chad` (XDSP), `xapu` (XAPU), the `AcpHal` APU heap
  and, since 2026-11-30, the `AcpHalCreate` command channel answer for themselves,
  with the DSP transform and the Opus decode recorded (silence / no frames) rather
  than faked. See class C.
- **52 returns** — 22 `IGameInput*`, 21 in the extension wrapper, 4 game-runtime,
  3 runtime-bridge, 2 `xcrdapi`.

## The slots are not yet a work queue

The console puts its extension block at absolute 44 (device) and 62 (graphics
list), between the base interface's methods and the ones the later versions add;
the PC header puts the later versions there and can only append. The device and
the graphics list now install a permuted copy of their own table so the block is
where a title looks for it; the **DMA list** still does not, and it cannot be fixed
by permutation at all: the console's DMA list is a different 34-slot interface, so
it needs a class of its own. `docs/console-vtable-layout.md` has the header
evidence, the title's measured call sites, and what is left. Fix the
layout first; then the slot list becomes a work queue.

Not in this census, same grading: `shader-bridge` refuses the whole RDNA2 → DXIL
chain with internal codes 10 (no decoder for native VOP3 modifiers) and 11 (no
synthesised binding record), not with `E_NOTIMPL`.

## Three kinds of blocker, which need three different responses

### A. No PC counterpart — the refusal is the product

Keep refusing, keep naming. This is `CreateCommandQueueX` (shader-based command
queue), `GetFrameStatisticsX` (no console frame-pipeline statistics; returning
zeros with `S_OK` was a fabricated success and is now `E_NOTIMPL`),
`InternalDriverCallX` (private runtime↔UMD channel), 20 of the 23 game-input
methods (raw device reports/IOCTL, aggregate devices, dispatcher),
`XGameUiShowPlayerProfileCardAsync` / `XGameUiShowTextEntryAsync` (no platform
UI), and the console
tiling/DCC/BVH layout math in `xg_xs`, which depends on descriptor tables not
recoverable from the artifacts in hand.

The 23 audio refusals used to be filed here, and they were never really refusals:
there is no PC hardware counterpart, but the calls are implementable in software —
the GDK ships their headers and a sibling GPL-3.0 project implements the same
object models (with silence where the hardware's transforms would be). That is
`recorded`, not `refused`. All 23 have since moved to class C: `chad` (XDSP),
`xapu` (`XApu*`), the `AcpHal` APU heap (`Apu*`) and, since 2026-11-30, the
`AcpHal` SHAPE/XMA command channel itself. See `docs/reference-coverage.md`.

### B. Knowledge, not capability — unblockable

`XGComputeBufferLayout`, the three `XGComputeTexture*Layout`, `XGEncode/DecodeDCC`,
`XGShuffleTextureBufferForDirectStorage`, `XGValidateDescriptor`,
`XGCreateTextureComputer`/`FromDescriptor` and the per-dimension computer
creators refuse because their signatures or table semantics are not recovered.
`XGCreateTextureComputer` is the milestone v0.6.0 blocker. These are not
"impossible", they are "not yet known"; each needs the same evidence the
implemented `xg_xs` entries got (vendor DLL + oracle, or the shipped header).

**Cheapest item in the whole census:** the five game-input reading methods
(`GetCurrentReading`, `GetNextReading`, `GetPreviousReading`,
`GetTemporalReading`, `RegisterReadingCallback`). The header *is* available: the
GDK ships `xbox/include/GameInput.h`, byte-identical to the PC
`windows/include/GameInput.h`, and it carries one `IGameInput_<Method>(This, …)`
macro per method in vtable order plus the input-state structs. What it does not
carry is the C interface structs themselves, so the three vtables
(`IGameInput`, `IGameInputDevice`, `IGameInputReading`) have to be rebuilt from
the macro order before a reading object can be handed out. With that done the
readings are real: the title's pad state comes from XInput, and the phantom pad
stops being dead. It is **not implemented here** because rebuilding three vtables
is a milestone, and a partially populated one is exactly the half-implementation
`AGENTS.md` §10 forbids.

### C. Implemented, and what it took

- **chad (XDSP), the whole session surface** — `real` for everything a caller can
  observe except the transform. `XDspConnect` (+
  `XDspConnectWithMaximumStreamLimit`) validates and holds the registered memory
  block; `XDspActivate` enforces the documented limits (process type, block size
  per type, mono/stereo and FFT-is-mono, impulse response required for
  convolution) and hands back a live status block; `XDspSubmitCommand` (+
  `...WithEnvelope`) enforces the buffer rules the header states — inside the
  memory registered at connect, 16-byte aligned — then advances the sequence
  numbers and completion status; `XDspDeactivate` and `XDspDisconnect` enforce
  the pending-results and "no active streams" rules. Handles are checked against
  a registry, so a stale one is refused instead of dereferenced.
  **Recorded divergence:** the DSP transform is not modelled, so the output block
  is written as silence and the log says so once per stream.

- **xapu (XAPU), the whole session surface** — `real` for everything except the
  decode. `XApuConnect` validates every documented parameter (process type, 1..500
  streams, 1..16 queued per stream, the per-type frame counts), allocates the base
  data block the title partitions, and creates the result-ready event when asked;
  `XApuEnqueueCommand` runs the documented state machine (activate on a live stream
  is `XAPU_E_ALREADY_ACTIVE`, process/reset on a dead one is
  `XAPU_E_INVALID_STREAM_INDEX`) and the per-stream queue depth
  (`XAPU_E_QUEUE_FULL`); `XApuDequeueResult` / `XApuGetResultCount` are the FIFO
  and its counters; `XApuGetUtilization` reports this layer's pool. Disconnect with
  results uncollected reports `XAPU_E_PENDING_RESULTS` and releases the block and
  event, as the header says it must.
  **Recorded divergence:** there is no Opus decoder here, so a Process result
  carries no frames (`NeedMoreInput`, zero lengths) instead of invented PCM.
  G19 covers all three surfaces and every refusal path in them.

- **`AcpHal`'s APU heap** — `real`. `ApuCreateHeap` makes the two documented heaps
  (cached and non-cached, with the documented default sizes and the "one heap per
  process" rule), `ApuAlloc` is a first-fit allocator honouring the documented
  alignment rules (power of two, at least 4) and returning both views,
  `ApuFree` coalesces, `ApuMapVirtualAddress`/`ApuMapApuAddress` translate between
  them, `ApuIsVirtualAddressValid` answers the alignment question, and
  `ApuHeapGetState` reports free/allocated/lost/largest/count. The APU address is
  this layer's own offset space, distinct from the host pointer, so the two views
  really are two views. Every APU entry point creates the default heaps on first
  use, which is what `apu.h` documents.

- **`FillRawBuffer`, `FillMemoryWithPattern`** — `real`. A 64 KiB mapped UPLOAD
  buffer holds the value once; `CopyBufferRegion` writes it across the range with
  `COMMON → COPY_DEST → COMMON` barriers. Verified end to end in gate G4: 49 152
  words filled on the GPU through the wrapper and read back through a READBACK
  buffer, including a partial range at a 4-byte offset and a pattern write.
  `FillMemoryWithPattern` refuses a size that is not a multiple of 4 (a 32-bit
  pattern cannot fill a partial word); `FillRawBuffer` keeps the UMD's own
  DWORD-alignment rule.
- **The queue wrapper** (`QueueWrapper`) — the fill work surfaced a defect that
  had nothing to do with fills: `ExecuteCommandLists` only accepts objects the
  runtime created, and a wrapper list is not one. Before this, a console list
  could be created, filled and closed and **never executed** (vkd3d: "unsafe
  `impl_from_ID3D12CommandList` Failed assertion"). `CreateCommandQueue` is now
  hand-written (removed from the generated set in `tools/gen_wrappers.py`) and
  returns a queue that swaps each wrapper list for the PC list behind it, asking
  through a private `IScarabPcObject` interface rather than guessing from
  pointers.
- **`XTaskQueueCreateComposite`** — `real`. The queue's ports are their own
  refcounted objects now, so a composite is a queue over two existing ports, not
  a copy: work submitted through either handle lands on the same FIFO, and the
  ports outlive the queue that created them. G12 asserts both directions, the
  survival after the original handle closes, and that a handle which is not a
  port is refused instead of dereferenced.
- **XGInitializeLibrary, XGTerminateLibrary, XGEnableExclusiveLocking,
  XGEnterExclusiveLock, XGLeaveExclusiveLock, XGSetHardwareVersion** —
  `real`, from the declarations in the XG header. S_OK/S_FALSE on repeat calls,
  locking off by default with Enter returning FALSE, and a real critical section
  once enabled. Gated in G9, including the `E_NOTIMPL` that `XGValidateDescriptor`
  still returns.
- **Game input readings** — `real`, from the `IGameInputReading` vtable in
  `GameInput.h`, backed by XInput: `GetCurrentReading`, `GetNextReading`,
  `GetPreviousReading` and `GetTemporalReading` read a 64-sample history, so
  "next" and "previous" mean what the API says; `RegisterReadingCallback` runs a
  poll thread that delivers on a state change (and stops on `StopCallback`).
  `GetGamepadState`, `GetControllerAxisState` (6 axes) and
  `GetControllerButtonState` (14 buttons) report the host pad; with none
  connected the reading is the documented virtual-family stand-in rather than a
  refusal, because a title with no reading cannot run. Device status, battery and
  `SetRumbleState` are XInput facts. G18 drives all of it through the published
  vtable positions with a test seam the shipped DLL does not have.

  Still refused in that module, with the reason: raw device reports and IOCTL
  (no raw HID surface), haptic motors beyond rumble, force-feedback *effects*,
  dispatchers and aggregate devices, and system-button/keyboard-layout
  callbacks.

### D. Still the same shape, not yet done

1. **The DMA-list hands** (`CopyMemoryToMemoryX`, `FillMemoryWith32BitValueX`,
   `Write64BitValueBottomOfPipeX`, `Wait64BitValueX`, `KickoffX`) are already
   implemented and are the model the graphics-list equivalents should copy.
   `CopyResourceX` and `CopyTextureRegionX` are 1:1 PC operations whose declared
   console signatures are in the header (`D3D12XBOX_COPY_FLAGS` last), so they are
   the next two slots that can be closed with evidence — not done here because
   each also needs its `console_slots.json` entry promoted to a real signature and
   a GPU-side verification like the fill one.
2. **`CopyMemoryToMemoryX` on the graphics list** is *not* implementable as a
   copy: it takes `D3D12_GPU_VIRTUAL_ADDRESS` pairs, and PC `CopyBufferRegion`
   needs resources. It needs a VA→resource registry, which this layer does not
   have. Refused, and it should stay refused until the registry exists.
3. **`xcrdapi` queues — done (2026-11-30).** `DStorageGetFactory`, `OpenFile`,
   `CreateQueue`/`CreateQueue1`, `CreateStatusArray` and the queue's own methods
   are real, on the header's `pack(16)` layout measured by compiling it: a request
   runs as an overlapped read and its completion lands in the status array the
   title polls, and the fence/event/notification paths are honoured. What stays
   refused is what has no PC equivalent at all — a request needing the console's
   zlib/BCPACK decompression or a swizzle, or one naming physical pages.

## The block origin, and what is left of it

The console slot block's **origin is settled**. It was the project's stated
assumption #1 ("ordering not recovered"), and it is now measured evidence:
`tools/dump_console_interfaces.py` reads the console header's own function table
into `docs/console-vtable-layout.tsv` / `console-graphics-list.tsv` /
`console-command-queue.tsv`, the tables in the wrapper are *generated* from those
files, and G5's slot-layout test fails if the two ever disagree — including the
absolute positions, which it cross-checks against a retail title's measured call
sites (`SetFrameIntervalX`/`ScheduleFrameEventX`/`WaitFrameEventX` at 78-80;
`Signal` at 16 and `PresentX` at 32 on the queue). The earlier note here said the
origin was "unsettled past slot 54" and that implementing more slots was a hazard;
that was true before the header was read, and it is not true now.

What is still assumed is narrower and contained: the methods the header does **not**
declare (`FillRawBuffer`, `FillMemoryWithPattern`, and the "-" rows in
`docs/console-extension-slots.md`) have *inferred* signatures, attested only by the
UMD's validation strings. Those are either implemented against the inference or
refused by name — never served silently — so a wrong inference there shows up as a
refusal, not as a method answering at the wrong index.

The slot list beyond that can now be worked as a queue rather than a hazard: the
positions are pinned, so implementing a slot is a local change plus its gate.

## When a refusal becomes real: the gate changes too

These gates currently assert that a call **must** refuse. Implementing the
method means rewriting the assertion to check the new behaviour — never deleting
it:

| Gate | Asserts |
|---|---|
| G3 `wrapper_selftest` (in `wrap.cpp`) | `CreateCommandQueueX` and the last device slot (82, `CreateCounterSetX`) return `E_NOTIMPL`; a fill without a PC list is refused without crashing |
| G4 `integration_test` | the fill path writes the right bytes (READBACK, GPU-side), and misaligned calls change nothing |
| G9 `xg_oracle_test` | the library-state contract above, and that `XGValidateDescriptor` still refuses |
| G12 `game_runtime_selftest` | the composite queue over shared ports (both directions, and after the original handle closes); unmapped XASYNC slots still refuse |
| G13 `xcrdapi_selftest` | `CreateQueue`, `CreateQueue1` and `CreateStatusArray` return real objects (a queue, a status array) and an unknown factory IID is refused with `E_NOINTERFACE`, out nulled; a compressed request is refused *by the queue* and signals its error event |
| G18 `gameinput_selftest` | the reading vtables by index: shape, state round-trip, history direction, callback delivery and stop, and a non-gamepad kind refusing |
| G19 `audio_selftest` | chad/XDSP, xapu/XAPU and the AcpHal APU heap: every documented invalid parameter refused, chad's buffer rules (inside the registered memory, 16-byte aligned), sequence/status advancing, xapu's rings/state machine/counters and result event, the heap's alignment/mapping/coalescing/state and double-free safety, the recorded silence and zero-frame divergences, stale handles refused. **Gap:** the `AcpHalCreate` command channel added 2026-11-30 (connect/disconnect, submit, notification through the APU mapping, messages, context arrays) is not yet covered here — it was verified ad-hoc, and this gate owes it a section |