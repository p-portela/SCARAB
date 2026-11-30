# Reference coverage: what the GDK headers settle, and what VIctory has already done

Two reference sets exist for this layer, and neither was being used:

1. **The GDK headers** (`xbox/include`, installed outside this repository) declare
   the console API surface: signatures, vtable order, and the state structs. Any
   claim in this tree that a signature "is not recovered" is now out of date.
2. **VIctory** (a sibling GPL-3.0 project, also outside this repo) already
   implements most of what this layer refuses, as host-side emulation.

Neither replaces verification: a ported behaviour still has to pass the oracle
(G9, against the vendor DLL) or a GPU end-to-end gate. Prior art says "this is
what the call has to do to keep a title happy", not "this is what the console
hardware did".

## Per area

| area | refusals | GDK header | VIctory prior art | grade now | next action |
|---|---:|---|---|---|---|
| console device/list slots | 83 | `gen9/d3d12_xs.h` — order and signatures, see `docs/console-vtable-layout.md` | `victory-gpu` implements `CreateCommandQueueX` (queue desc → PC queue) and `CreatePlacedResourceX` (address-backed resource); `d3d12x.rs` for the interface | **blocked on layout**, then per-method | generate the console-ordered vtable first |
| `xg_xs` | 16 | `gen9/xg_xs.h` — every signature | `modules/xg.rs`: a full texture address computer (`XGCreateTextureComputer`: layout, copy in/out, tiling, element offsets) plus `XGSuggestSwizzleMode` | port with G9 | milestone v0.6.0 |
| audio (`chad`/`xapu`/`AcpHal`) | 16 | `xdsp.h`, `mf_x/xdspaudio.h`, `mf_x/xapu.h`, `acphal.h` | `modules/dsp.rs`, `modules/apu.rs`, `modules/audio.rs`: object models, stream/command flow, **outputs are silence** (block transforms not computed) | **`chad` done** — session/streams/commands/status real, transform recorded as silence, G19; `xapu` and `AcpHal` still refuse | port the XAPU ring and the HAL next |
| `xcrdapi` | 3 | `gen9/dstorage_xs.h` | `modules/dstorage.rs`: factory + queue objects | needs reading | map queue creation onto DirectStorage |
| game input | 22 | `GameInput.h` (console and PC copies are identical): one `IGameInput_<Method>` macro per slot, in order, plus the state structs | `modules/gameinput.rs`: XInput-backed readings, history, callbacks | **readings and callbacks ported** — G18; raw device / haptics / effects still refused | raw HID surface, effect objects |
| game runtime | 5 | `XTaskQueue.h`, `XGameUI.h` | `modules/xasync.rs` implements `XTaskQueueCreateComposite`; `modules/xgameui.rs` the UI surface | one of the two is implementable now | port `XTaskQueueCreateComposite`; re-check the UI pair |
| shader bridge | — | `d3d12shader_xs.h`, `dxcapi_xs.h`, `pix3_xbox.h` | — | unchanged | out of scope here |

## Corrections this forces in `docs/notimpl-census.md`

- The 23 audio refusals were filed under "no PC counterpart — the refusal is the
  product". That is wrong as a *classification*: there is no PC **hardware**
  counterpart, but VIctory implements the calls in software and a title runs. The
  honest grade is "emulable, with the divergence (silence instead of DSP output)
  stated", which is `recorded` in the §4 sense, not `refused`.
- "Signatures are not recovered in this repository" appears in `xg_xs.def`,
  `xg_xs_shim.cpp` and the audio shim. Every one of those signatures is in the GDK
  headers. What is missing is *behaviour* (tile tables, DCC block layout, DSP
  transforms), and the comments now say that instead.
- The `xg_xs` milestone blocker (`XGCreateTextureComputer`) is no longer "layout
  math that cannot be recovered": it is a table-driven address computer with prior
  art, which needs the oracle to confirm the table values.

## What prior art does not settle

`XGEncodeDCC` / `XGDecodeDCC` / `XGDecodeDCCSurface`,
`XGShuffleTextureBufferForDirectStorage`, `XGValidateDescriptor`, the BVH computer
factories, and the console DCC/HTILE metadata in general have no VIctory
implementation. Those stay refused until the vendor DLL is probed with the oracle
per input.

## Licensing

VIctory is GPL-3.0 and this repository is GPL-3.0, so reading it for behaviour and
porting code is compatible. Cite the file and the crate in the commit that ports
something, so the provenance is visible.