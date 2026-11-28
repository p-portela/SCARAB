// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  console_extensions.h -- the recovered console (Scarlett) D3D12 extension ABI
// ===========================================================================
// The console extends D3D12 by *appending* methods to the PC interfaces and by
// adding console-only command-list types. The full recovered name set lives in
// docs/console-extension-catalogue.tsv (104 method names, 108 D3D12CONS_* enums),
// mined from the console UMD's own validation strings
// (vendor/x64_dx12/xgs12_pc_xs.dll, self-identified as
//  "[console user-mode driver for Direct3D 12, offline Scarlett build]").
//
// PROVENANCE - read this before trusting a slot:
//   * Method NAMES and the D3D12CONS_* symbol names: recovered, high confidence
//     (they appear verbatim in the UMD's validation messages).
//   * Which CLASS a method belongs to: recovered where the UMD message names it,
//     e.g. "ID3D12Device::CreateCommandQueueX cannot be called while the device
//     is suspended" ties CreateCommandQueueX to the device.
//   * METHOD ORDER within the appended block: **NOT recovered**. Assumed here,
//     and assumption #1 of the whole wrapper. Getting the order wrong is the one
//     failure mode that can corrupt state, so every appended slot logs its own
//     name and its raw arguments. If the order is wrong, the log shows a method
//     name that does not match the call the title made -- which turns the
//     assumption into a diagnosable symptom instead of silent corruption.
//   * SIGNATURES: inferred from the validation messages and from the closest PC
//     method. Marked per method.
//
// MEASURED SLOT ORDINALS (2026-11-23, tools/device_slot_usage.py, data in
// docs/device-slot-measurements.tsv): a retail Series title's own code calls
// SetFrameIntervalX at slot 78, ScheduleFrameEventX at 79 and WaitFrameEventX at
// 80 -- measured from its vtable dispatch, which is the ABI, and consistent with
// the receivers the vendor samples show for those three names. Two consequences
// for the layout below:
//   1. those three ordinals are now evidence, not assumption;
//   2. a console block that begins immediately after ID3D12Device4 would put them
//      at 55-57, so either this block does not start there or the console's base
//      device interface is larger than the PC one. Until that is settled the
//      wrapper cannot be trusted for calls past slot 54, which is exactly what
//      the per-slot logging below exists to expose.
// The same measurement found console-range calls with no name yet at slots 86,
// 101, 108, 119, 132 and 133 (call sites in the TSV); they are recorded here as
// unknown rather than guessed into place.
//
// The trailing `XSlot_*` methods exist to absorb calls into appended slots whose
// identity we have not yet established: they log (slot index + register
// arguments) and return E_NOTIMPL, so an unknown console call is *recorded* rather
// than landing in an unrelated PC method.
// ===========================================================================
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

// ---------------------------------------------------------------------------
// Console-only command-list type. Evidence, verbatim from the UMD:
//   "CreateCommandList: An riid of __uuidof(ID3D12ConsDmaCommandList) is
//    required for D3D12CONS_COMMAND_LIST_TYPE_DMA."
//   "@Flags must be set to D3D12CONS_COMMAND_LIST_FLAG_NONE for shader command
//    queues"
// ---------------------------------------------------------------------------
enum D3D12CONS_COMMAND_LIST_TYPE : UINT {
    D3D12CONS_COMMAND_LIST_TYPE_DMA = 6,   // appends to D3D12_COMMAND_LIST_TYPE (0..5)
};

enum D3D12CONS_COMMAND_LIST_FLAGS : UINT {
    D3D12CONS_COMMAND_LIST_FLAG_NONE            = 0x0,
    D3D12CONS_COMMAND_LIST_FLAG_ENABLE_IB_CHAINING = 0x1,
};

enum D3D12CONS_FLUSH_FLAGS : UINT {
    D3D12CONS_FLUSH_NONE                       = 0x0,
    D3D12CONS_FLUSH_IDLE                       = 0x1,
    D3D12CONS_FLUSH_RANGE_ALL                  = 0x2,
    D3D12CONS_FLUSH_TOP_SELECT_ENGINE_PFP      = 0x4,
    D3D12CONS_FLUSH_BOP_TEXTURE_L2_WRITEBACK   = 0x8,
};

// Evidence: "D3D12CONS_PRESENT_FLAG_*" set, including
// "ID3D12CommandQueue::PresentX - pPlaneParameters[%d].ResourceCount must
//  currently be less than or equal to 2."
enum D3D12CONS_PRESENT_FLAGS : UINT {
    D3D12CONS_PRESENT_FLAG_NONE                 = 0x0,
    D3D12CONS_PRESENT_FLAG_IMMEDIATE            = 0x1,
    D3D12CONS_PRESENT_FLAG_PERSIST              = 0x2,
    D3D12CONS_PRESENT_FLAG_UNIQUE_VIEW_RESOURCES = 0x4,
    D3D12CONS_PRESENT_PLANES_MAX                = 2,
};
#define D3D12CONS_PRESENT_VIEWS_MAX 8

// Evidence: "Cannot use D3D12CONS_PREFETCH_MEMORY_FLAG_USE_PFP on a compute
// command list."
enum D3D12CONS_PREFETCH_MEMORY_FLAGS : UINT {
    D3D12CONS_PREFETCH_MEMORY_FLAG_NONE    = 0x0,
    D3D12CONS_PREFETCH_MEMORY_FLAG_USE_PFP = 0x1,
};

// ===========================================================================
//  Device extension: appended after ID3D12Device4
// ===========================================================================
// The console runtime does not declare an ID3D12DeviceX interface: it APPENDS
// these methods to the ID3D12Device vtable, so their position is the ABI. The
// order comes from console_slots.json, recovered from Microsoft's console
// header (see docs/console-extension-slots.md). Generated - do not reorder.
struct ID3D12DeviceX : public ID3D12Device4 {
#include "gen_id3d12devicex_decl.inc"
};

// ===========================================================================
//  Graphics command list extension: appended after ID3D12GraphicsCommandList6
// ===========================================================================
struct ID3D12GraphicsCommandListX : public ID3D12GraphicsCommandList6 {
#include "gen_id3d12graphicscommandlistx_decl.inc"

    // --- repo-side helpers, NOT console extensions -------------------------
    // Attested by UMD validation strings but absent from the console header's
    // function tables, so they are declared AFTER the ordered block and cannot
    // claim a slot the ABI defines.
    virtual void STDMETHODCALLTYPE FillMemoryWithPattern(
        _In_ ID3D12Resource* pResource, _In_ UINT64 Offset, _In_ UINT64 SizeBytes,
        _In_ UINT Pattern) = 0;
    virtual void STDMETHODCALLTYPE OMSetSampleMaskX(_In_ UINT SampleMask) = 0;
    virtual void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(_In_ UINT Front,
                                                               _In_ UINT Back) = 0;
};

// ===========================================================================
//  DMA command list:  ID3D12ConsDmaCommandList
// ===========================================================================
// This one has a REAL exported IID (IID_ID3D12ConsDmaCommandList, exported by
// the console runtime), so the wrapper can answer QI for it without guessing.
// Known structural gap: the console's ID3D12XboxDmaCommandList derives from
// ID3D12CommandList (24 slots + 10 appended = 34), while this wrapper serves it
// from the graphics-list object, so the vtable handed out for that IID is
// longer than the real one. Nothing implements those slots yet, so nothing is
// lost today; closing it needs a separate wrapper class.
struct ID3D12ConsDmaCommandList : public ID3D12GraphicsCommandListX {
#include "gen_id3d12consdmacommandlist_decl.inc"

    // UMD-attested, absent from the console function table: declared after the
    // ordered block, for the same reason as the helpers above.
    virtual void STDMETHODCALLTYPE FillRawBuffer(_In_ ID3D12Resource* pResource,
                                                 _In_ UINT64 Offset,
                                                 _In_ UINT64 SizeBytes,
                                                 _In_ UINT Value) = 0;
};
