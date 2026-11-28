/* SPDX-License-Identifier: MIT
 * Copyright (C) 2026 Pedro Portela
 * Portions adapted from Microsoft's ACO container helpers (also MIT).
 * ============================================================================
 *  cooked_pso.h -- the console's *cooked* pipeline-state container.
 * ============================================================================
 * On the console a pipeline state can be serialised to a self-contained blob
 * pair (a "packet" plus metadata, and per-stage GPU-instruction + metadata
 * blobs). That is the *cooked* PSO: the driver-facing artifact produced after
 * the runtime/offline compiler lowered each stage from DXIL to console GPU
 * machine code. It is NOT raw custom microcode (that is a separate upload path)
 * and it is NOT a DXIL container -- but the compute form is *framed like one*.
 *
 * This header implements the container layout only. It is deliberately
 * dependency-free and host-independent: it touches bytes, never a driver, a
 * compiler, or a GPU, so it runs natively anywhere and needs no vendor binary.
 *
 * TWO CONTAINER SHAPES, ONE PARSER
 *
 *   1. A DXBC-shaped container (32-byte header: 'DXBC', digest, total size at
 *      +0x18, part count at +0x1c, part offsets at +0x20). The console's own
 *      shader libraries use exactly this framing, and so does the cooked PSO:
 *      the cooked compute packet lives in an 'ACCC' part, the cooked graphics
 *      stage data in an 'ACGS' part. This is the same skeleton the emitter test
 *      already walks for 'DXIL'/'DXBC' parts.
 *
 *   2. Inside 'ACCC' is an 'XPSF' directory: a 16-byte header (magic == 0x58505346,
 *      entry count at +0x08, total size at +0x0c), then `count` 16-byte entries
 *      {type, offset, size, reserved}, then the payloads. The entry types that
 *      matter here are the command packet, the PSO metadata, the compute-shader
 *      GPU ISA, and the compute metadata.
 *
 * The 'ACCC'/'ACGS' four-character codes and the 'XPSF' framing are format
 * constants, not vendor API identifiers; they appear in container bytes.
 *
 * WHAT THIS DOES NOT DO: it does not translate the ISA payload. As with the
 * FSSM shader container, turning console GPU machine code back into DXIL is a
 * recompilation job (see docs/shader-pso-aco.md and
 * docs/shader-container-prior-art.md). Parsing the container and translating
 * the program inside it are different problems.
 */
#ifndef SCARAB_COOKED_PSO_H
#define SCARAB_COOKED_PSO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- container vocabulary ------------------------------------------------- */

#define SCARAB_COOKED_PSO_DXBC_HEADER_SIZE 32u
#define SCARAB_COOKED_PSO_XPSF_MAGIC       0x58505346u  /* 'FSPX' little-endian */
#define SCARAB_COOKED_PSO_XPSF_HEADER_SIZE 16u
#define SCARAB_COOKED_PSO_XPSF_ENTRY_SIZE  16u
#define SCARAB_COOKED_PSO_CS_ISA_ALIGN     256u

#define SCARAB_CSO_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define SCARAB_COOKED_PSO_FOURCC_DXBC SCARAB_CSO_FOURCC('D', 'X', 'B', 'C')
#define SCARAB_COOKED_PSO_FOURCC_DXIL SCARAB_CSO_FOURCC('D', 'X', 'I', 'L')
#define SCARAB_COOKED_PSO_FOURCC_HASH SCARAB_CSO_FOURCC('H', 'A', 'S', 'H')
#define SCARAB_COOKED_PSO_FOURCC_RTS0 SCARAB_CSO_FOURCC('R', 'T', 'S', '0')
#define SCARAB_COOKED_PSO_FOURCC_PSV0 SCARAB_CSO_FOURCC('P', 'S', 'V', '0')
#define SCARAB_COOKED_PSO_FOURCC_STAT SCARAB_CSO_FOURCC('S', 'T', 'A', 'T')
/* the two cooked-PSO parts */
#define SCARAB_COOKED_PSO_FOURCC_ACGS SCARAB_CSO_FOURCC('A', 'C', 'G', 'S')  /* graphics stage */
#define SCARAB_COOKED_PSO_FOURCC_ACCC SCARAB_CSO_FOURCC('A', 'C', 'C', 'C')  /* compute PSO    */

/* XPSF directory entry types */
#define SCARAB_XPSF_PACKET   0u
#define SCARAB_XPSF_METADATA 1u
#define SCARAB_XPSF_CS_ISA   6u
#define SCARAB_XPSF_CS_META  7u

/* --- result codes --------------------------------------------------------- */

typedef enum XtlCookedPsoResult {
    XTL_CSO_OK = 0,
    XTL_CSO_E_NULL,           /* null or undersized input */
    XTL_CSO_E_NOT_CONTAINER,  /* not a DXBC-shaped container and not an XPSF blob */
    XTL_CSO_E_NO_ACCC,        /* no 'ACCC' part in the container */
    XTL_CSO_E_BAD_XPSF,       /* malformed XPSF (directory runs past the blob) */
    XTL_CSO_E_MISSING_ENTRY   /* XPSF is missing a required compute entry */
} XtlCookedPsoResult;

typedef struct XtlBlobSpan {
    const void *data;
    uint32_t    size;
} XtlBlobSpan;

/* The parts a cooked compute PSO resolves to. All spans alias the input blob. */
typedef struct XtlCookedPsoView {
    XtlBlobSpan packet;        /* the command packet (always present) */
    XtlBlobSpan pso_metadata;  /* PSO-level metadata */
    XtlBlobSpan cs_isa;        /* the compute shader's console GPU ISA */
    XtlBlobSpan cs_meta;       /* compute-shader metadata */
} XtlCookedPsoView;

/* --- implementation ------------------------------------------------------- */

static inline uint32_t scarab_cso__rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void scarab_cooked_pso_clear_view(XtlCookedPsoView *v)
{
    if (!v) return;
    v->packet.data = NULL;       v->packet.size = 0;
    v->pso_metadata.data = NULL; v->pso_metadata.size = 0;
    v->cs_isa.data = NULL;       v->cs_isa.size = 0;
    v->cs_meta.data = NULL;      v->cs_meta.size = 0;
}

/* Locate a four-character-code part inside a DXBC-shaped container. */
static inline XtlCookedPsoResult scarab_cooked_pso_find_dxbc_part(
    const void *blob, uint32_t size, uint32_t fourcc,
    const void **out_body, uint32_t *out_body_size)
{
    const uint8_t *p;
    uint32_t total, part_count, i;

    if (out_body) *out_body = NULL;
    if (out_body_size) *out_body_size = 0;
    if (!blob || size < SCARAB_COOKED_PSO_DXBC_HEADER_SIZE)
        return XTL_CSO_E_NOT_CONTAINER;

    p = (const uint8_t *)blob;
    if (scarab_cso__rd_u32(p) != SCARAB_COOKED_PSO_FOURCC_DXBC)
        return XTL_CSO_E_NOT_CONTAINER;

    total      = scarab_cso__rd_u32(p + 24);
    part_count = scarab_cso__rd_u32(p + 28);
    if (total > size) total = size;

    if ((uint64_t)SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (uint64_t)part_count * 4u >
        (uint64_t)total)
        return XTL_CSO_E_NOT_CONTAINER;

    for (i = 0; i < part_count; i++) {
        uint32_t off = scarab_cso__rd_u32(p + SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + i * 4u);
        uint32_t pf, ps;
        if ((uint64_t)off + 8u > (uint64_t)total)
            continue;
        pf = scarab_cso__rd_u32(p + off);
        ps = scarab_cso__rd_u32(p + off + 4u);
        if ((uint64_t)off + 8u + (uint64_t)ps > (uint64_t)total)
            continue;
        if (pf != fourcc)
            continue;
        if (out_body) *out_body = p + off + 8u;
        if (out_body_size) *out_body_size = ps;
        return XTL_CSO_OK;
    }
    return XTL_CSO_E_NO_ACCC;
}

/* Parse an XPSF directory into its spans. */
static inline XtlCookedPsoResult scarab_cooked_pso_view_from_xpsf(
    const void *xpsf, uint32_t size, XtlCookedPsoView *out)
{
    const uint8_t *p;
    uint32_t num_entries, total, i;

    scarab_cooked_pso_clear_view(out);
    if (!out) return XTL_CSO_E_NULL;
    if (!xpsf || size < SCARAB_COOKED_PSO_XPSF_HEADER_SIZE)
        return XTL_CSO_E_NULL;

    p = (const uint8_t *)xpsf;
    if (scarab_cso__rd_u32(p) != SCARAB_COOKED_PSO_XPSF_MAGIC)
        return XTL_CSO_E_NOT_CONTAINER;

    num_entries = scarab_cso__rd_u32(p + 8);
    total       = scarab_cso__rd_u32(p + 12);
    if (total > size) total = size;

    {
        uint64_t payload_base = (uint64_t)SCARAB_COOKED_PSO_XPSF_HEADER_SIZE +
                                (uint64_t)num_entries * SCARAB_COOKED_PSO_XPSF_ENTRY_SIZE;
        if (payload_base > (uint64_t)total)
            return XTL_CSO_E_BAD_XPSF;

        for (i = 0; i < num_entries; i++) {
            const uint8_t *e = p + SCARAB_COOKED_PSO_XPSF_HEADER_SIZE +
                               (uint64_t)i * SCARAB_COOKED_PSO_XPSF_ENTRY_SIZE;
            uint32_t type = scarab_cso__rd_u32(e);
            uint32_t off  = scarab_cso__rd_u32(e + 4);
            uint32_t esz  = scarab_cso__rd_u32(e + 8);
            XtlBlobSpan span;

            if ((uint64_t)off < payload_base ||
                (uint64_t)off + (uint64_t)esz > (uint64_t)total)
                continue;

            span.data = p + off;
            span.size = esz;

            switch (type) {
            case SCARAB_XPSF_PACKET:   out->packet = span;       break;
            case SCARAB_XPSF_METADATA: out->pso_metadata = span; break;
            case SCARAB_XPSF_CS_ISA:   out->cs_isa = span;       break;
            case SCARAB_XPSF_CS_META:  out->cs_meta = span;      break;
            default:                    break;
            }
        }
    }

    if (!out->packet.data || out->packet.size == 0 ||
        !out->cs_isa.data || out->cs_isa.size == 0)
        return XTL_CSO_E_MISSING_ENTRY;
    return XTL_CSO_OK;
}

/* Top level: accept either an XPSF blob or a DXBC container carrying 'ACCC'. */
static inline XtlCookedPsoResult scarab_cooked_pso_view_from_container(
    const void *blob, uint32_t size, XtlCookedPsoView *out)
{
    uint32_t magic;

    scarab_cooked_pso_clear_view(out);
    if (!out) return XTL_CSO_E_NULL;
    if (!blob || size < SCARAB_COOKED_PSO_XPSF_HEADER_SIZE)
        return XTL_CSO_E_NULL;

    magic = scarab_cso__rd_u32((const uint8_t *)blob);

    if (magic == SCARAB_COOKED_PSO_XPSF_MAGIC)
        return scarab_cooked_pso_view_from_xpsf(blob, size, out);

    if (magic == SCARAB_COOKED_PSO_FOURCC_DXBC) {
        const void *xpsf = NULL;
        uint32_t xpsf_size = 0;
        XtlCookedPsoResult r = scarab_cooked_pso_find_dxbc_part(
            blob, size, SCARAB_COOKED_PSO_FOURCC_ACCC, &xpsf, &xpsf_size);
        if (r != XTL_CSO_OK)
            return r;
        return scarab_cooked_pso_view_from_xpsf(xpsf, xpsf_size, out);
    }

    return XTL_CSO_E_NOT_CONTAINER;
}

/* Enumerate every part in a DXBC-shaped container. Returns the count written
 * (capped at max_parts); offsets/sizes are relative to the container start. */
typedef struct XtlDxbcPartInfo {
    uint32_t fourcc;
    uint32_t offset;
    uint32_t size;
} XtlDxbcPartInfo;

static inline uint32_t scarab_cooked_pso_enum_parts(
    const void *blob, uint32_t size, XtlDxbcPartInfo *parts, uint32_t max_parts)
{
    const uint8_t *p = (const uint8_t *)blob;
    uint32_t total, part_count, i, n = 0;

    if (!blob || size < SCARAB_COOKED_PSO_DXBC_HEADER_SIZE) return 0;
    if (scarab_cso__rd_u32(p) != SCARAB_COOKED_PSO_FOURCC_DXBC) return 0;

    total      = scarab_cso__rd_u32(p + 24);
    part_count = scarab_cso__rd_u32(p + 28);
    if (total > size) total = size;
    if ((uint64_t)SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + (uint64_t)part_count * 4u >
        (uint64_t)total)
        return 0;

    for (i = 0; i < part_count && n < max_parts; i++) {
        uint32_t off = scarab_cso__rd_u32(p + SCARAB_COOKED_PSO_DXBC_HEADER_SIZE + i * 4u);
        uint32_t ps;
        if ((uint64_t)off + 8u > (uint64_t)total) continue;
        ps = scarab_cso__rd_u32(p + off + 4u);
        if ((uint64_t)off + 8u + (uint64_t)ps > (uint64_t)total) continue;
        if (parts) {
            parts[n].fourcc = scarab_cso__rd_u32(p + off);
            parts[n].offset = off;
            parts[n].size   = ps;
        }
        n++;
    }
    return n;
}

static inline const char *scarab_cooked_pso_result_str(XtlCookedPsoResult r)
{
    switch (r) {
    case XTL_CSO_OK:              return "ok";
    case XTL_CSO_E_NULL:          return "null or undersized input";
    case XTL_CSO_E_NOT_CONTAINER: return "not a DXBC container or XPSF blob";
    case XTL_CSO_E_NO_ACCC:       return "no 'ACCC' compute cook part in container";
    case XTL_CSO_E_BAD_XPSF:      return "malformed XPSF (out-of-bounds directory)";
    case XTL_CSO_E_MISSING_ENTRY: return "XPSF missing a required compute entry";
    default:                      return "unknown";
    }
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SCARAB_COOKED_PSO_H */
