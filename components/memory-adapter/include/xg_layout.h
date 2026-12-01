// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  xg_layout.h -- XG_RESOURCE_LAYOUT and its parts, ported from the vendor's
//  own declaration (xbox/include/gen9/xg_xs.h, GDK 261000).
// ===========================================================================
//  Milestone v0.6.0 criterion 2 asks for this struct "ported and
//  oracle-verified". This is the ported half, and it is checkable without
//  running anything, because the vendor's declarations add up to the size the
//  decompiled 2D constructor and the console ABI use:
//
//      8  SizeBytes + 8 BaseAlignmentBytes + 4 MipLevels + 4 Planes
//    + 4 * 1736 Plane[4] + 4 Dimension            = 6972, padded to 8 = 6976
//                                                 = 0x1B40
//
//  The static_asserts at the bottom are the point of the file: a wrong member,
//  width or array length breaks the build instead of handing the title a
//  mis-sized out-parameter.
//
//  What is *not* here is the layout math -- what those fields should be filled
//  with. That is still blocked on the descriptor/table semantics and is refused
//  by name. See docs/xg_xs-decompiled.md ("Known unresolved").

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <assert.h>

// The vendor declares both of these as enums. Only their width matters to the
// ABI ported here; the enumerators live where they are used (the swizzle modes
// in memory_adapter.h, the plane usages below, which the struct's meaning needs).
typedef uint32_t XG_SWIZZLE_MODE;

typedef enum XG_PLANE_USAGE {
    XG_PLANE_USAGE_UNUSED                  = 0,
    XG_PLANE_USAGE_DEFAULT                 = 1,
    XG_PLANE_USAGE_COLOR_MASK              = 2,
    XG_PLANE_USAGE_FRAGMENT_MASK           = 3,
    XG_PLANE_USAGE_HTILE                   = 4,
    XG_PLANE_USAGE_LUMA                    = 5,
    XG_PLANE_USAGE_CHROMA                  = 6,
    XG_PLANE_USAGE_DEPTH                   = 7,
    XG_PLANE_USAGE_STENCIL                 = 8,
    XG_PLANE_USAGE_DELTA_COLOR_COMPRESSION = 9
} XG_PLANE_USAGE;

// XG_RESOURCE_DIMENSION is D3D11_RESOURCE_DIMENSION's numbering, as the vendor says.
typedef enum XG_RESOURCE_DIMENSION {
    XG_RESOURCE_DIMENSION_UNKNOWN   = 0,
    XG_RESOURCE_DIMENSION_BUFFER    = 1,
    XG_RESOURCE_DIMENSION_TEXTURE1D = 2,
    XG_RESOURCE_DIMENSION_TEXTURE2D = 3,
    XG_RESOURCE_DIMENSION_TEXTURE3D = 4
} XG_RESOURCE_DIMENSION;

// One mip level of one plane. Member order is the vendor header's; the trailing
// three fields are a bitfield triple (11 + 11 + 10 = 32 bits), which is why the
// struct is 108 bytes before alignment and 112 after.
typedef struct XG_MIPLEVEL_LAYOUT {
    uint64_t SizeBytes;
    uint64_t OffsetBytes;
    uint64_t Slice2DSizeBytes;
    uint32_t PitchPixels;
    uint32_t PitchBytes;
    uint32_t AlignmentBytes;
    uint32_t PaddedWidthElements;
    uint32_t PaddedHeightElements;
    uint32_t PaddedDepthOrArraySize;
    uint32_t WidthElements;
    uint32_t HeightElements;
    uint32_t WidthPixels;
    uint32_t HeightPixels;
    uint32_t DepthOrArraySize;
    uint32_t SampleCount;
    XG_SWIZZLE_MODE SwizzleMode;
    uint64_t BankRotationAddressBitMask;
    uint64_t BankRotationBytesPerSlice;
    uint32_t SliceDepthElements;
    uint32_t IsMipTail;

    // Only meaningful for a mip tail with OffsetBytes == 0.
    uint32_t MipTailOffsetElementsX : 11;
    uint32_t MipTailOffsetElementsY : 11;
    uint32_t MipTailOffsetElementsZ : 10;
} XG_MIPLEVEL_LAYOUT;

// A plane is one mip chain; a resource has up to four (colour, and the metadata
// planes the console keeps beside it).
typedef struct XG_PLANE_LAYOUT {
    XG_PLANE_USAGE Usage;
    // 4 bytes of padding here: SizeBytes is 8-byte aligned.
    uint64_t SizeBytes;
    uint64_t SliceSizeBytes;
    uint64_t BaseOffsetBytes;
    uint64_t BaseAlignmentBytes;
    uint32_t BytesPerElement;
    uint32_t StandardMipCount;
    uint32_t MipTailMipCount;
    XG_MIPLEVEL_LAYOUT MipLayout[15];
} XG_PLANE_LAYOUT;

typedef struct XG_RESOURCE_LAYOUT {
    uint64_t SizeBytes;
    uint64_t BaseAlignmentBytes;
    uint32_t MipLevels;
    uint32_t Planes;
    XG_PLANE_LAYOUT Plane[4];
    XG_RESOURCE_DIMENSION Dimension;
} XG_RESOURCE_LAYOUT;

static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 112,
              "XG_MIPLEVEL_LAYOUT is 0x70 in the console ABI");
static_assert(sizeof(XG_PLANE_LAYOUT) == 1736,
              "XG_PLANE_LAYOUT is 0x6c8 in the console ABI");
static_assert(offsetof(XG_RESOURCE_LAYOUT, Plane) == 24,
              "Plane[4] follows 8+8+4+4");
static_assert(offsetof(XG_RESOURCE_LAYOUT, Dimension) == 6968,
              "Dimension follows the four planes");
static_assert(sizeof(XG_RESOURCE_LAYOUT) == 0x1B40,
              "XG_RESOURCE_LAYOUT is 0x1B40 in the console ABI");
