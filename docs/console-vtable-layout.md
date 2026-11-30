# Console vtable layout: the header settles it, and the wrapper is not laid out that way

**Status: the finding is recorded, the layout is not yet fixed.** The wrapper still
inherits the PC interfaces and appends the extension block after them. The header
says that is not the console's layout. This file records the evidence and what the
fix requires, so the next change starts from facts instead of another assumption.

## What the console header says

The console D3D12 header (`xbox/include/gen9/d3d12_xs.h`, parsed by
`tools/dump_console_interfaces.py`) declares its methods in vtable order. For each
interface the extension block is appended to the **base** version, and the later PC
versions' methods come *after* the block:

| interface | PC methods before the block | extension block | absolute positions | vtable |
|---|---:|---:|---|---:|
| `ID3D12Device` | 44 | 39 | 44–82 | 83 |
| `ID3D12GraphicsCommandList` | 62 | 45 | 62–106 | 107 |
| `ID3D12XboxDmaCommandList` | 24 | 10 | 24–33 | 34 |

`docs/console-vtable-layout.tsv` is the machine-readable form: interface, absolute
slot, block index, method, return type — 94 rows, all matching the header entry for
entry (`tests/test_tools.py::test_console_slot_layout_matches_the_header_record`).

## The cross-check that makes this evidence rather than a reading

A retail Series title's own code calls, measured from its vtable dispatch
(`components/extension-wrapper/docs/device-slot-measurements.tsv`):

    SetFrameIntervalX    slot 78
    ScheduleFrameEventX  slot 79
    WaitFrameEventX      slot 80

With the header's numbers those are block indices 34, 35 and 36 of the device
block — position 44 + 34 = 78. They line up exactly, and nothing else does:
neither the PC-Device4 base (54) nor the previously committed block (38 methods,
one short) puts them there.

**The one missing method was the whole discrepancy.** The committed
`console_slots.json` had 38 device slots; the header has 39. The missing entry is
`CreateComponentPlacedResourceX1` at absolute 77, between
`CreateCommittedResourceX` and `SetFrameIntervalX`. Every slot from that point on
was one position early in the data, which is why the earlier docs could describe a
"block after `ID3D12Device4`" that landed at 55–57 and a measurement at 78–80 and
not reconcile them. The method is now in the table.

## What the wrapper does instead

`CommandListWrapper` derives from `ID3D12GraphicsCommandList6`;
`DeviceWrapper` derives from `ID3D12Device4`. Inheriting puts every PC method of
every version first, and the generated stubs append the block after them:

| | console | wrapper |
|---|---|---|
| slot 44 | `CreatePlacedResourceX` | `ID3D12Device1::CreateCommandQueue1` |
| slot 54 | `SetDebugCallbackX` | block index 0 |
| slot 78 | `SetFrameIntervalX` | block index 24 |

So from slot 44 onward the device vtable is misaligned by a growing amount, and a
title calling a console method reaches an unrelated PC method — the failure mode
`AGENTS.md` §3 calls worse than a refusal. `ID3D12Device1`..`4` methods are
mispositioned too, because on the console they live *after* the block. The same
shape applies to the command list (block at 62, before the `GraphicsCommandList1`..
`6` additions) and the DMA list (block at 24).

The gates do not catch it: G3 and G4 call the wrapper through C++, not through a
console binary's slot arithmetic, so the misalignment is invisible until a title
executes.

## Signature corrections taken from the header (done)

The hand-written extensions had been inferred from UMD validation messages. Five
were wrong, and are now the header's:

| method | was | is |
|---|---|---|
| `CreateCommandQueueX` | `(desc, params, riid, ppQueue)` | `(pDesc, riid, ppCommandQueue)` |
| `SetFrameIntervalX` | `(interval, flags)` | `(pOutputSyncTarget, LengthInMicroseconds, PeriodInIntervals, Flags)` |
| `ScheduleFrameEventX` | `(id, flags)` | `(Type, IntervalOffsetInMicroseconds, pAncillarySignalList, Flags)` |
| `GetFrameStatisticsX` | `(void* pStatistics)` | `(Token, TypeSet, UINT* pCount, pStatistics)` |
| `RSSetDepthBiasX` | `(depthBias, clamp, slope)` | `+ BOOL DepthClipEnable` |

`GetFrameStatisticsX` also stopped lying: it zeroed 64 bytes and returned `S_OK`,
which is a fabricated success for a call the PC runtime cannot serve. It now
returns `E_NOTIMPL` with `*pCount = 0` and says why. G3 asserts both.

## What the fix requires (not done here)

Replacing inheritance with a generated, console-ordered vtable per interface:

1. Emit one dispatcher table per interface from `docs/console-vtable-layout.tsv`:
   44/62/24 slots of PC-forwarding entries in PC order, then the block in console
   order, then the later versions' entries.
2. Implement it as a hand-built vtable (or a class per interface with an explicit
   function-pointer table), not as C++ inheritance: the console order cannot be
   expressed by inheriting any single PC version, because the block sits *between*
   version blocks.
3. Each entry forwards to the PC method of the same name when one exists, and
   refuses with the absolute slot when it does not — the grading in
   `docs/notimpl-census.md` then becomes true per position.
4. `QueryInterface` answers the console IIDs and the PC ones with the same object,
   which the current wrapper already does; the IID set does not change.
5. New gate: assert that a call through absolute slot 78 reaches
   `SetFrameIntervalX`, 79 reaches `ScheduleFrameEventX`, 80 reaches
   `WaitFrameEventX`, and that slot 44 does not reach a PC method. That is the
   check that would have caught this.

Until that lands, the 83 refused slots are **not** a work queue in the sense the
census implies: adding an implementation at a position the title never reads buys
nothing. Fix the layout first, then implement into it.