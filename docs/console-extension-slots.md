# Console extension slot table

The console runtime does not define `ID3D12DeviceX`-style interfaces: it **appends**
its extension methods to the existing interface vtables. The slot index of each
extension method is therefore part of the ABI. This table is generated from
Microsoft's own console header by `tools/dump_console_interfaces.py` and replaces
the ordering assumption recorded in `console_extensions.h` ("assumption #1").

The PC part of each vtable is compiler-verified (the wrapper derives from the real
Agility interfaces and marks every forwarded method `override`). Only the appended
block is listed here: `X-slot` is the index **within the appended block**, which is
also the offset past the end of the PC vtable.

## ID3D12Device (Device)

PC vtable `45` slots; `38` appended extension methods; total `83`.

| X-slot | method | implemented in wrapper |
|---:|---|---|
| 0 | `CreatePlacedResourceX` | - |
| 1 | `CreateComponentPlacedResourceX` | - |
| 2 | `CreatePlacedShaderResourceViewX` | - |
| 3 | `CreatePlacedUnorderedAccessViewX` | - |
| 4 | `CreateCommandQueueX` | yes |
| 5 | `SetDriverHintX` | - |
| 6 | `SetHangCallbacksX` | - |
| 7 | `ReportGpuHangX` | - |
| 8 | `SetDebugFlagsX` | - |
| 9 | `GetDebugFlagsX` | - |
| 10 | `SetDebugCallbackX` | - |
| 11 | `CreateDerivedGraphicsPipelineStateX` | - |
| 12 | `SerializeGraphicsPipelineStateX` | - |
| 13 | `DeserializeGraphicsPipelineStateX` | - |
| 14 | `EnableManualGraphicsTLBInvalidationX` | - |
| 15 | `GetDefaultMSAAParametersX` | - |
| 16 | `CreateGraphicsPipelineStateX` | - |
| 17 | `CreateSamplerX` | - |
| 18 | `CreateComputePipelineStateX` | - |
| 19 | `CreateDerivedComputePipelineStateX` | - |
| 20 | `RegisterCustomFenceLocationX` | - |
| 21 | `UnregisterCustomFenceLocationX` | - |
| 22 | `SerializeComputePipelineStateX` | - |
| 23 | `DeserializeComputePipelineStateX` | - |
| 24 | `GetGpuHardwareConfigurationX` | - |
| 25 | `SetDebugErrorFilterX` | yes |
| 26 | `CreatePlacedRawShaderResourceViewX` | - |
| 27 | `CreatePlacedRawUnorderedAccessViewX` | - |
| 28 | `SetGpuMemoryPriorityX` | - |
| 29 | `CreateCommandListX` | - |
| 30 | `RegisterPagePoolX` | - |
| 31 | `UnregisterPagePoolX` | - |
| 32 | `CreateCommittedResourceX` | - |
| 33 | `SetFrameIntervalX` | yes |
| 34 | `ScheduleFrameEventX` | yes |
| 35 | `WaitFrameEventX` | - |
| 36 | `GetFrameStatisticsX` | yes |
| 37 | `CreateCounterSetX` | - |

Declared by the wrapper but absent from the header: `XSlot_Device` — these are repo-invented helpers or inherited PC methods, not console extensions.

## ID3D12GraphicsCommandList (CommandList)

PC vtable `62` slots; `45` appended extension methods; total `107`.

| X-slot | method | implemented in wrapper |
|---:|---|---|
| 0 | `CopyMemoryToMemoryX` | - |
| 1 | `FillMemoryWith32BitValueX` | - |
| 2 | `FillMemoryWith64BitValueX` | - |
| 3 | `FillMemoryWith128BitValueX` | - |
| 4 | `SetOcclusionQueryControlX` | - |
| 5 | `SetPerfectOcclusionQueriesX` | - |
| 6 | `SetHiStencilControlX` | - |
| 7 | `FlushPipelineX` | - |
| 8 | `OMSetDepthBoundsX` | - |
| 9 | `Write32BitValueBottomOfPipeX` | - |
| 10 | `Write64BitValueBottomOfPipeX` | - |
| 11 | `Wait32BitValueX` | - |
| 12 | `Wait64BitValueX` | - |
| 13 | `SetPixelShaderDepthForceZOrderX` | - |
| 14 | `ExecuteIndirectBundleX` | - |
| 15 | `SetupOrderedAppendCounterX` | - |
| 16 | `WriteGDSX` | - |
| 17 | `ReadGDSX` | - |
| 18 | `DispatchX` | - |
| 19 | `SetHiStencilStateX` | - |
| 20 | `RSSetMSAAParametersX` | - |
| 21 | `DrawIndexedX` | - |
| 22 | `NopX` | - |
| 23 | `CopyTextureRegionX` | - |
| 24 | `CopyResourceX` | - |
| 25 | `Deprecated_SetPredicationBufferX` | - |
| 26 | `Deprecated_AdvancePredicationX` | - |
| 27 | `ExecuteCommandListsX` | - |
| 28 | `Write32BitValueTopOfPipeX` | - |
| 29 | `Write64BitValueTopOfPipeX` | - |
| 30 | `Write32BitValueBottomOfShaderX` | - |
| 31 | `GetExecutionCommandSizeX` | - |
| 32 | `CloseBundleX` | - |
| 33 | `KickoffX` | - |
| 34 | `RSSetDepthBiasX` | yes |
| 35 | `SetGraphicsShaderLimitsX` | - |
| 36 | `SetComputeShaderLimitsX` | - |
| 37 | `SetResourceCompressionStateX` | - |
| 38 | `DispatchMeshX` | - |
| 39 | `DriverHintX` | - |
| 40 | `StartCountersX` | - |
| 41 | `SampleCountersX` | - |
| 42 | `StopCountersX` | - |
| 43 | `SetDeferredPrimitiveBatchBinningX` | - |
| 44 | `DeferredPrimitiveBreakBatchX` | - |

Declared by the wrapper but absent from the header: `FillMemoryWithPattern`, `OMSetSampleMaskX`, `OMSetFrontAndBackStencilRef`, `XSlot_CommandList` — these are repo-invented helpers or inherited PC methods, not console extensions.

## Known structural gaps

Two are visible in the table and are **not** fixed by it:

1. **Appended-block misalignment.** `wrap.cpp` declares its extension methods in
   its own order, so the five device methods it implements sit at X-slots 0-4
   instead of 4, 25, 33, 34, 36. The PC part of the vtable is compiler-verified
   (`override` against the real interfaces); only this appended block is
   assumed. Aligning it means declaring all 38 / 45 / 10 methods in header order
   and refusing the unimplemented ones by name, which is mechanical but touches
   the whole wrapper surface and its self-test.
2. **DMA list base interface.** The console DMA command list derives from
   `ID3D12CommandList` (24 PC slots + 10 = 34). The wrapper's
   `ID3D12ConsDmaCommandList` derives from `ID3D12GraphicsCommandListX`
   instead, so the vtable served for `IID_ID3D12ConsDmaCommandList` is far
   longer than the real one. It has zero implemented extension methods today, so
   nothing is lost yet, but serving that IID from the graphics-list object is
   wrong in principle and needs its own wrapper class.

## ID3D12XboxDmaCommandList (DmaCommandList)

PC vtable `24` slots; `10` appended extension methods; total `34`.

| X-slot | method | implemented in wrapper |
|---:|---|---|
| 0 | `CopyMemoryToMemoryX` | - |
| 1 | `FillMemoryWith32BitValueX` | - |
| 2 | `Write64BitValueBottomOfPipeX` | - |
| 3 | `Wait64BitValueX` | - |
| 4 | `CopyLastErrorCodeToMemoryX` | - |
| 5 | `LZDecompressMemoryX` | - |
| 6 | `LZCompressMemoryX` | - |
| 7 | `JPEGDecodeMemoryX` | - |
| 8 | `EnqueueDwordsX` | - |
| 9 | `KickoffX` | - |

Declared by the wrapper but absent from the header: `FillRawBuffer`, `CopyResource` — these are repo-invented helpers or inherited PC methods, not console extensions.

