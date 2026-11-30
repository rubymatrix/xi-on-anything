// SPDX-License-Identifier: MIT
// psqfetch (wave fps11): the vertex types converted on the console by quantized paired-single loads (vertex.c's psq_*
// functions over wl/platform/wii/psq_wii.h: D3DCOLOR, PBYTE1-4, SHORT1-4, NORMSHORT1-4) give the floats C gives, to the
// bit. For every D3DVSDT type d3d8_fetch_draw runs with the switch d3d8psqold off and on: every byte and every int16
// in every lane, rows a stride apart and by indices (shuffled), odd and even counts, the element at an odd place in its
// vertex; the two give the same bytes in every register of every vertex, and C's floats are element()'s
// (d3d8_fetch, a vertex at a time). On the console (tests/console's runner) the first compare is the quantized code
// against C; on the host and ppc-be, where C is the only way, both check C. No device is made: the fetch reads
// dev->stream and dev->cfg.mem alone.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tests/platform/check.h"
#include "wl/base/endian.h"
#include "xbox/d3d8/device/d3d8_internal.h"

void wlt_suite_d3d8_psq(void);

enum { PSQ_BASE = 0x10000u, PSQ_ROWS = 4096u, PSQ_STRIDE = 21u, PSQ_FIRST = 5u, PSQ_REG = 3u, PSQ_OFFSET = 3u,
       PSQ_SPAN = PSQ_ROWS - PSQ_FIRST, PSQ_PASSES16 = (65536u + PSQ_SPAN - 1u) / PSQ_SPAN };

static uint8_t *g_psq_mem;
static uint32_t g_psq_rng = 0x5eed1234u;
static float (*g_psq_a)[D3D8_REGS][4], (*g_psq_b)[D3D8_REGS][4];
static uint32_t g_psq_idx[PSQ_ROWS];

static void *psq_mem_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < PSQ_BASE || va - PSQ_BASE > PSQ_ROWS * PSQ_STRIDE || bytes > PSQ_ROWS * PSQ_STRIDE - (va - PSQ_BASE)) {
        return NULL;
    }
    return g_psq_mem + (va - PSQ_BASE);
}

static uint32_t psq_rnd(void) {
    g_psq_rng = g_psq_rng * 1664525u + 1013904223u;
    return g_psq_rng >> 8 ^ g_psq_rng << 13;
}

static uint32_t psq_type_bytes(uint32_t type) {
    switch (type) {
    case D3D8_VSDT_FLOAT1: return 4;
    case D3D8_VSDT_FLOAT2: return 8;
    case D3D8_VSDT_FLOAT3: case D3D8_VSDT_FLOAT2H: return 12;
    case D3D8_VSDT_FLOAT4: return 16;
    case D3D8_VSDT_PBYTE1: return 1;
    case D3D8_VSDT_PBYTE2: case D3D8_VSDT_SHORT1: case D3D8_VSDT_NORMSHORT1: return 2;
    case D3D8_VSDT_PBYTE3: return 3;
    case D3D8_VSDT_SHORT3: case D3D8_VSDT_NORMSHORT3: return 6;
    case D3D8_VSDT_SHORT4: case D3D8_VSDT_NORMSHORT4: return 8;
    default: return 4; // D3DCOLOR, PBYTE4, SHORT2, NORMSHORT2, NORMPACKED3
    }
}

static bool psq_int16(uint32_t type) {
    switch (type) {
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_SHORT2: case D3D8_VSDT_SHORT3: case D3D8_VSDT_SHORT4:
    case D3D8_VSDT_NORMSHORT1: case D3D8_VSDT_NORMSHORT2: case D3D8_VSDT_NORMSHORT3: case D3D8_VSDT_NORMSHORT4:
        return true;
    default:
        return false;
    }
}

static bool psq_float(uint32_t type) {
    return type == D3D8_VSDT_FLOAT1 || type == D3D8_VSDT_FLOAT2 || type == D3D8_VSDT_FLOAT3 ||
           type == D3D8_VSDT_FLOAT4 || type == D3D8_VSDT_FLOAT2H;
}

// the rows for pass `pass` (random bytes at pass 0): the element's lanes take every value over the passes in the rows
// from PSQ_FIRST on (a byte lane j of row i (i + 67 j) & 255; an int16 lane j (pass * PSQ_SPAN + i - PSQ_FIRST +
// 16411 j) & 65535 over PSQ_PASSES16), floats finite, NORMPACKED3 any word
static void psq_fill(uint32_t type, uint32_t pass) {
    uint32_t i, j, n = psq_type_bytes(type);

    if (pass == 0) {
        for (i = 0; i < PSQ_ROWS * PSQ_STRIDE; i++) {
            g_psq_mem[i] = (uint8_t)psq_rnd();
        }
    }
    for (i = PSQ_FIRST; i < PSQ_ROWS; i++) {
        uint8_t *e = g_psq_mem + i * PSQ_STRIDE + PSQ_OFFSET;

        if (psq_int16(type)) {
            for (j = 0; j < n / 2u; j++) {
                wl_wr_le16(e + 2u * j, (uint16_t)(pass * PSQ_SPAN + i - PSQ_FIRST + 16411u * j));
            }
        } else if (psq_float(type)) {
            for (j = 0; j < n / 4u; j++) {
                float f = (float)(int32_t)(psq_rnd() & 0xFFFFu) * (8.0f / 65536.0f) - 4.0f;
                uint32_t u;

                memcpy(&u, &f, sizeof u);
                wl_wr_le32(e + 4u * j, u);
            }
        } else if (type != D3D8_VSDT_NORMPACKED3) {
            for (j = 0; j < n; j++) {
                e[j] = (uint8_t)(i + 67u * j);
            }
        }
    }
}

// m rows (from PSQ_FIRST on, or the first m of g_psq_idx) into out, every byte of it and of the vertex after set to
// `fill` first
static bool psq_fetch(WlD3d8Device *dev, const D3d8Decl *decl, bool idx, uint32_t m, bool old,
                      float (*out)[D3D8_REGS][4], uint8_t fill) {
    memset(out, fill, (size_t)(m + 1u) * sizeof *out);
    wl_d3d8_set_psq_old(old);
    return d3d8_fetch_draw(dev, decl, PSQ_FIRST, PSQ_SPAN, idx ? g_psq_idx : NULL, m, 0, 0, 1u << PSQ_REG, out);
}

// one type: the quantized way (switch off) against C (switch on) for every vertex's whole registers, and C's register
// against element()'s; *mismatches counted, the first described in detail
static void psq_type(WlD3d8Device *dev, uint32_t type, const char *name) {
    static char detail[160];
    D3d8Decl decl;
    uint32_t pass, passes = psq_int16(type) ? PSQ_PASSES16 : 1u, bad = 0, compared = 0;
    // (rows a stride apart, then by indices: odd and even counts, one and two, all)
    static const struct { bool idx; uint32_t m; } runs[] = {
        {false, PSQ_SPAN}, {false, 1}, {false, 2}, {false, 3}, {true, PSQ_SPAN - 1u}, {true, 1}, {true, 2}, {true, 5},
    };

    memset(&decl, 0, sizeof decl);
    decl.el[0].stream = 0;
    decl.el[0].reg = PSQ_REG;
    decl.el[0].type = (uint8_t)type;
    decl.el[0].offset = PSQ_OFFSET;
    decl.count = 1;
    decl.regs = 1u << PSQ_REG;
    decl.streams = 1;
    detail[0] = 0;
    for (pass = 0; pass < passes; pass++) {
        uint32_t r, i;

        psq_fill(type, pass);
        // (indices: the rows from PSQ_FIRST on, shuffled)
        for (i = 0; i < PSQ_SPAN; i++) {
            g_psq_idx[i] = PSQ_FIRST + i;
        }
        for (i = PSQ_SPAN - 1u; i > 0; i--) {
            uint32_t k = psq_rnd() % (i + 1u), t = g_psq_idx[i];

            g_psq_idx[i] = g_psq_idx[k];
            g_psq_idx[k] = t;
        }
        for (r = 0; r < sizeof runs / sizeof runs[0]; r++) {
            uint32_t m = runs[r].m;

            if (!psq_fetch(dev, &decl, runs[r].idx, m, false, g_psq_a, 0xA5) ||
                !psq_fetch(dev, &decl, runs[r].idx, m, true, g_psq_b, 0xA5)) {
                if (bad++ == 0) {
                    snprintf(detail, sizeof detail, "%s: the fetch failed (run %u)", name, (unsigned)r);
                }
                continue;
            }
            for (i = 0; i < m; i++) {
                uint32_t row = runs[r].idx ? g_psq_idx[i] : PSQ_FIRST + i;
                float want[D3D8_REGS][4];

                compared++;
                if (memcmp(g_psq_a[i], g_psq_b[i], sizeof g_psq_a[i]) != 0) {
                    if (bad++ == 0) {
                        snprintf(detail, sizeof detail, "%s %s m=%u vertex %u: (%g %g %g %g) where C (%g %g %g %g)",
                                 name, runs[r].idx ? "idx" : "seq", (unsigned)m, (unsigned)i,
                                 (double)g_psq_a[i][PSQ_REG][0], (double)g_psq_a[i][PSQ_REG][1],
                                 (double)g_psq_a[i][PSQ_REG][2], (double)g_psq_a[i][PSQ_REG][3],
                                 (double)g_psq_b[i][PSQ_REG][0], (double)g_psq_b[i][PSQ_REG][1],
                                 (double)g_psq_b[i][PSQ_REG][2], (double)g_psq_b[i][PSQ_REG][3]);
                    }
                    continue;
                }
                if (!d3d8_fetch(dev, &decl, row, 0, 0, want) ||
                    memcmp(want[PSQ_REG], g_psq_b[i][PSQ_REG], sizeof want[PSQ_REG]) != 0) {
                    if (bad++ == 0) {
                        snprintf(detail, sizeof detail, "%s vertex %u: C (%g %g %g %g) where element() (%g %g %g %g)",
                                 name, (unsigned)row, (double)g_psq_b[i][PSQ_REG][0], (double)g_psq_b[i][PSQ_REG][1],
                                 (double)g_psq_b[i][PSQ_REG][2], (double)g_psq_b[i][PSQ_REG][3],
                                 (double)want[PSQ_REG][0], (double)want[PSQ_REG][1], (double)want[PSQ_REG][2],
                                 (double)want[PSQ_REG][3]);
                    }
                }
            }
            // (nothing past the last vertex written)
            if (m < PSQ_ROWS && (((const uint8_t *)g_psq_a[m])[0] != 0xA5u || ((const uint8_t *)g_psq_b[m])[0] != 0xA5u)) {
                if (bad++ == 0) {
                    snprintf(detail, sizeof detail, "%s m=%u: written past the last vertex", name, (unsigned)m);
                }
            }
        }
    }
    wl_d3d8_set_psq_old(false);
    {
        char check_name[48];

        snprintf(check_name, sizeof check_name, "d3d8_psq_%s", name);
        if (bad != 0) {
            wlt_report("INFO %s: %u of %u vertices differ", name, (unsigned)bad, (unsigned)compared);
        }
        wlt_check(check_name, bad == 0 && compared != 0, detail);
    }
}

void wlt_suite_d3d8_psq(void) {
    static const struct { uint32_t type; const char *name; } types[] = {
        {D3D8_VSDT_D3DCOLOR, "D3DCOLOR"},     {D3D8_VSDT_PBYTE1, "PBYTE1"},         {D3D8_VSDT_PBYTE2, "PBYTE2"},
        {D3D8_VSDT_PBYTE3, "PBYTE3"},         {D3D8_VSDT_PBYTE4, "PBYTE4"},         {D3D8_VSDT_SHORT1, "SHORT1"},
        {D3D8_VSDT_SHORT2, "SHORT2"},         {D3D8_VSDT_SHORT3, "SHORT3"},         {D3D8_VSDT_SHORT4, "SHORT4"},
        {D3D8_VSDT_NORMSHORT1, "NORMSHORT1"}, {D3D8_VSDT_NORMSHORT2, "NORMSHORT2"}, {D3D8_VSDT_NORMSHORT3, "NORMSHORT3"},
        {D3D8_VSDT_NORMSHORT4, "NORMSHORT4"}, {D3D8_VSDT_FLOAT1, "FLOAT1"},         {D3D8_VSDT_FLOAT2, "FLOAT2"},
        {D3D8_VSDT_FLOAT3, "FLOAT3"},         {D3D8_VSDT_FLOAT4, "FLOAT4"},         {D3D8_VSDT_FLOAT2H, "FLOAT2H"},
        {D3D8_VSDT_NORMPACKED3, "NORMPACKED3"},
    };
    WlD3d8Device *dev = calloc(1, sizeof *dev);
    size_t i;

    g_psq_mem = malloc(PSQ_ROWS * PSQ_STRIDE);
    g_psq_a = malloc(PSQ_ROWS * sizeof *g_psq_a);
    g_psq_b = malloc(PSQ_ROWS * sizeof *g_psq_b);
    if (dev == NULL || g_psq_mem == NULL || g_psq_a == NULL || g_psq_b == NULL) {
        wlt_check("d3d8_psq_memory", false, "no memory for the rows");
    } else {
        dev->cfg.mem.ptr = psq_mem_ptr;
        dev->stream[0].va = PSQ_BASE;
        dev->stream[0].stride = PSQ_STRIDE;
        for (i = 0; i < sizeof types / sizeof types[0]; i++) {
            psq_type(dev, types[i].type, types[i].name);
        }
    }
    free(g_psq_b);
    free(g_psq_a);
    free(g_psq_mem);
    free(dev);
    g_psq_a = g_psq_b = NULL;
    g_psq_mem = NULL;
}
