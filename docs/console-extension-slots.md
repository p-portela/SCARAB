# Console extension slot table

The console runtime does not define `ID3D12DeviceX`-style interfaces: it **appends**
its extension methods to the existing interface vtables. The slot index of each
extension method is therefore part of the ABI. This table is generated from
Microsoft's own console header by `tools/dump_console_interfaces.py` and replaces
the ordering assumption recorded in `console_extensions.h` ("assumption #1").

**The block is appended to the *base* interface version, not to the last PC
version.** That is why `abs slot` is the number that matters: on the console, the
extension methods sit between `ID3D12Device`'s own methods and the ones
`ID3D12Device1`.. add. `docs/console-vtable-layout.md` has the evidence and what it
means for the wrapper's inheritance; `docs/console-vtable-layout.tsv` is the
machine-readable copy of this table.

The PC part of each vtable is compiler-verified (the wrapper derives from the real
Agility interfaces and marks every forwarded method `override`). Only the appended
block is listed here: `X-slot` is the index within the appended block, `abs slot`
its position in the interface's own vtable.

## ID3D12Device (ID3D12DeviceX)

PC methods before the block `44`; appended extension methods `39`; interface vtable `83` slots.

| X-slot | abs slot | method | implemented in wrapper |
|---:|---:|---|---|
| 0 | 44 | `CreatePlacedResourceX` | - |
| 1 | 45 | `CreateComponentPlacedResourceX` | - |
| 2 | 46 | `CreatePlacedShaderResourceViewX` | - |
| 3 | 47 | `CreatePlacedUnorderedAccessViewX` | - |
| 4 | 48 | `CreateCommandQueueX` | yes |
| 5 | 49 | `SetDriverHintX` | - |
| 6 | 50 | `SetHangCallbacksX` | - |
| 7 | 51 | `ReportGpuHangX` | - |
| 8 | 52 | `SetDebugFlagsX` | - |
| 9 | 53 | `GetDebugFlagsX` | - |
| 10 | 54 | `SetDebugCallbackX` | - |
| 11 | 55 | `CreateDerivedGraphicsPipelineStateX` | - |
| 12 | 56 | `SerializeGraphicsPipelineStateX` | - |
| 13 | 57 | `DeserializeGraphicsPipelineStateX` | - |
| 14 | 58 | `EnableManualGraphicsTLBInvalidationX` | - |
| 15 | 59 | `GetDefaultMSAAParametersX` | - |
| 16 | 60 | `CreateGraphicsPipelineStateX` | - |
| 17 | 61 | `CreateSamplerX` | - |
| 18 | 62 | `CreateComputePipelineStateX` | - |
| 19 | 63 | `CreateDerivedComputePipelineStateX` | - |
| 20 | 64 | `RegisterCustomFenceLocationX` | - |
| 21 | 65 | `UnregisterCustomFenceLocationX` | - |
| 22 | 66 | `SerializeComputePipelineStateX` | - |
| 23 | 67 | `DeserializeComputePipelineStateX` | - |
| 24 | 68 | `GetGpuHardwareConfigurationX` | - |
| 25 | 69 | `SetDebugErrorFilterX` | yes |
| 26 | 70 | `CreatePlacedRawShaderResourceViewX` | - |
| 27 | 71 | `CreatePlacedRawUnorderedAccessViewX` | - |
| 28 | 72 | `SetGpuMemoryPriorityX` | - |
| 29 | 73 | `CreateCommandListX` | - |
| 30 | 74 | `RegisterPagePoolX` | - |
| 31 | 75 | `UnregisterPagePoolX` | - |
| 32 | 76 | `CreateCommittedResourceX` | - |
| 33 | 77 | `CreateComponentPlacedResourceX1` | - |
| 34 | 78 | `SetFrameIntervalX` | yes |
| 35 | 79 | `ScheduleFrameEventX` | yes |
| 36 | 80 | `WaitFrameEventX` | - |
| 37 | 81 | `GetFrameStatisticsX` | yes |
| 38 | 82 | `CreateCounterSetX` | - |

## ID3D12GraphicsCommandList (ID3D12GraphicsCommandListX)

PC methods before the block `62`; appended extension methods `45`; interface vtable `107` slots.

| X-slot | abs slot | method | implemented in wrapper |
|---:|---:|---|---|
| 0 | 62 | `CopyMemoryToMemoryX` | - |
| 1 | 63 | `FillMemoryWith32BitValueX` | - |
| 2 | 64 | `FillMemoryWith64BitValueX` | - |
| 3 | 65 | `FillMemoryWith128BitValueX` | - |
| 4 | 66 | `SetOcclusionQueryControlX` | - |
| 5 | 67 | `SetPerfectOcclusionQueriesX` | - |
| 6 | 68 | `SetHiStencilControlX` | - |
| 7 | 69 | `FlushPipelineX` | - |
| 8 | 70 | `OMSetDepthBoundsX` | - |
| 9 | 71 | `Write32BitValueBottomOfPipeX` | - |
| 10 | 72 | `Write64BitValueBottomOfPipeX` | - |
| 11 | 73 | `Wait32BitValueX` | - |
| 12 | 74 | `Wait64BitValueX` | - |
| 13 | 75 | `SetPixelShaderDepthForceZOrderX` | - |
| 14 | 76 | `ExecuteIndirectBundleX` | - |
| 15 | 77 | `SetupOrderedAppendCounterX` | - |
| 16 | 78 | `WriteGDSX` | - |
| 17 | 79 | `ReadGDSX` | - |
| 18 | 80 | `DispatchX` | - |
| 19 | 81 | `SetHiStencilStateX` | - |
| 20 | 82 | `RSSetMSAAParametersX` | - |
| 21 | 83 | `DrawIndexedX` | - |
| 22 | 84 | `NopX` | - |
| 23 | 85 | `CopyTextureRegionX` | - |
| 24 | 86 | `CopyResourceX` | - |
| 25 | 87 | `Deprecated_SetPredicationBufferX` | - |
| 26 | 88 | `Deprecated_AdvancePredicationX` | - |
| 27 | 89 | `ExecuteCommandListsX` | - |
| 28 | 90 | `Write32BitValueTopOfPipeX` | - |
| 29 | 91 | `Write64BitValueTopOfPipeX` | - |
| 30 | 92 | `Write32BitValueBottomOfShaderX` | - |
| 31 | 93 | `GetExecutionCommandSizeX` | - |
| 32 | 94 | `CloseBundleX` | - |
| 33 | 95 | `KickoffX` | - |
| 34 | 96 | `RSSetDepthBiasX` | yes |
| 35 | 97 | `SetGraphicsShaderLimitsX` | - |
| 36 | 98 | `SetComputeShaderLimitsX` | - |
| 37 | 99 | `SetResourceCompressionStateX` | - |
| 38 | 100 | `DispatchMeshX` | - |
| 39 | 101 | `DriverHintX` | - |
| 40 | 102 | `StartCountersX` | - |
| 41 | 103 | `SampleCountersX` | - |
| 42 | 104 | `StopCountersX` | - |
| 43 | 105 | `SetDeferredPrimitiveBatchBinningX` | - |
| 44 | 106 | `DeferredPrimitiveBreakBatchX` | - |

## ID3D12XboxDmaCommandList (ID3D12ConsDmaCommandList)

PC methods before the block `24`; appended extension methods `10`; interface vtable `34` slots.

| X-slot | abs slot | method | implemented in wrapper |
|---:|---:|---|---|
| 0 | 24 | `CopyMemoryToMemoryX` | - |
| 1 | 25 | `FillMemoryWith32BitValueX` | - |
| 2 | 26 | `Write64BitValueBottomOfPipeX` | - |
| 3 | 27 | `Wait64BitValueX` | - |
| 4 | 28 | `CopyLastErrorCodeToMemoryX` | - |
| 5 | 29 | `LZDecompressMemoryX` | - |
| 6 | 30 | `LZCompressMemoryX` | - |
| 7 | 31 | `JPEGDecodeMemoryX` | - |
| 8 | 32 | `EnqueueDwordsX` | - |
| 9 | 33 | `KickoffX` | - |

`FillRawBuffer` and `FillMemoryWithPattern` are declared by the wrapper but are
absent from the console header's function table: they are attested only by the UMD's
validation strings, so their signatures are inferred (see `console_extensions.h`).
`CopyResource` is an inherited PC method, not a console extension.
