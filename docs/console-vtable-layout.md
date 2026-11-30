# Console vtable layout: the header settles it, and the wrapper is not laid out that way

**Status: the device is fixed; the command lists, the queue and the DMA list are
not.** `DeviceWrapper` installs a permuted copy of its own vtable in its
constructor, so the 39 extension methods sit at absolute 44-82 and the
ID3D12Device1..4 methods at 83-95: the console order, with the same functions
behind it. No signature is restated and nothing is re-implemented -- only the
order changes.

G3 now calls the console indices directly: 78 is `SetFrameIntervalX`, 81
`GetFrameStatisticsX`, 69 `SetDebugErrorFilterX`, 48 `CreateCommandQueueX`, and
44/82 refuse by index. The graphics list and the queue still inherit the PC
layout; the DMA list has a second defect (see the end of this file).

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

## The object shape is part of the contract too

The header does not only order the methods; it changes what is *in* the object
(`IGraphicsUnknown` in `gen9/d3d12_xs.h`):

    struct IGraphicsUnknown {
        GraphicsUnknown_Function_Table* m_pFunction;   // offset 0
        ULONG m_PrivateDataPresent : 1;                // offset 8
        ULONG m_DisableCollectiveRefCount : 1;
        ULONG m_Internal : 30;
        ULONG m_RefCount;                              // offset 12
    };

and every call is `m_pFunction->Method(this, ...)` — a table lookup, not a C++
vtable dispatch. Two consequences for this wrapper:

1. Offset 0 is still a pointer to our table, and every entry takes `this` first,
   so a permuted vtable *is* the console function table: the index is the ABI, and
   the permutation above is what makes it correct.
2. Offsets 8 and 12 belong to the console's flag word and refcount. Our device
   keeps `m_pc` at 8 (a console refcount or flag write would land in the pointer),
   and the console's per-device `m_OutOfLineFlags` byte at 0x18 is being placed
   by the object-shape work in progress. `docs/notimpl-census.md` counts neither;
   they are a shape defect, not a refused call.

## How the device was done, and what the lists still need

The device did not need a table of regenerated forwarders after all. The two
orders are permutations of the *same* function set, so `DeviceWrapper` builds one
permuted copy of its own vtable at construction (`console_device_vtable` in
`src/wrap.cpp`) and swaps the object's vptr to it. The class keeps inheriting, the
generated stubs keep their signatures, and the destructor entries stay at their own
indices because `delete this` reaches them through the vtable.

The same trick applies to `ID3D12GraphicsCommandListX` and `QueueWrapper` and is
what they still need:

1. Their own tables must be permuted the same way, from the console base counts
   (62 for the graphics list, 24 for the queue) and their extension blocks in
   `docs/console-vtable-layout.tsv`.
2. Entries for a console method the PC header does not have at all (for example
   `DispatchMesh`, `PrefetchMemoryX`, `SyncTopOfPipeX` on the list) need a
   generated refusal thunk: there is no function to permute into that slot.
3. `ID3D12XboxDmaCommandList` cannot be fixed by permutation. The console's DMA
   list is its own 34-slot interface (24 base + 10 extensions); the wrapper's
   `ID3D12ConsDmaCommandList` derives from `ID3D12GraphicsCommandListX`, so its
   table has the graphics methods where the console has `Close`, `Reset`,
   `CopyBufferRegion` and the rest. It needs a class of its own whose base
   entries forward to the PC graphics-list method of the same name.
4. A gate per interface: the device's is in place (G3 calls slots 44/48/69/78/81/82
   directly); the lists need the same, at 62/24 and at the middle of each block.

## The original plan (kept: it is what the lists will use)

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