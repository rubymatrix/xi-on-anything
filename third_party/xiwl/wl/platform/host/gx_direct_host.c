// SPDX-License-Identifier: MIT
// Host stub of the direct GX layer (gx_direct_host.h).
#include <math.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#include "wl/platform/gx_direct_list.h"
#include "wl/platform/gx_fallback.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/host/gx_host.h"

#include "wl/platform/gx_ledger.h"
#include "wl/platform/host/gx_ledger_host.h" /* (xi zone Z3: the normal matrix alone told) */
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_renderer_host.h"
#include "wl/platform/host/tev_host.h"

// The count-only mode's pipe (gx_direct_host.h): one word of memory taking the stores the Wii's layer
// makes into the write-gather pipe (wii/gx_direct_wii.c), through the same loops, so that a ppc-be count
// has the Wii's writes in it
typedef union {
    volatile uint8_t U8;
    volatile uint16_t U16;
    volatile uint32_t U32;
    volatile double F64;
} WlHostPipe;
#define WL_PIPE_T WlHostPipe *
#define WL_PIPE_W32(pipe, v) ((pipe)->U32 = (v))
#define WL_PIPE_W16(pipe, v) ((pipe)->U16 = (v))
#define WL_PIPE_W8(pipe, v) ((pipe)->U8 = (v))
#if defined(__powerpc__) && !defined(__powerpc64__)
#define WL_PIPE_PPC_FP64 // (lfd and stfd, as the Wii)
// refs: the Wii's lis in the loop's body (wii/gx_direct_wii.c's wl_pipe_local), one instruction here too
static inline __attribute__((always_inline)) WlHostPipe *wl_pipe_local(WlHostPipe *pipe) {
    WlHostPipe *made;

    __asm__ volatile("mr %0,%1" : "=b"(made) : "r"(pipe));
    return made;
}
#define WL_PIPE_LOCAL(pipe) wl_pipe_local(pipe)
#endif
#include "wl/platform/gx_pipe_words.h"
#include "wl/platform/tex_trace.h"
static WlHostPipe g_pipe_word;
static WlHostPipe *volatile g_pipe = &g_pipe_word; // (read once a call, as the Wii's wgPipe)

static WlHostGxDirect s;
static bool g_flush_due, g_flush_off, g_flush_safe, g_layout_known;
// (wl_gx_direct_tlut_reload_old: the switch tlutreloadold, the console's reloads after a TLUT not counted)
static bool g_tlut_reload_old;
// the console's commands counted alike (gx_shadow.h): the position matrix as loaded (identity or not),
// a vertex's bytes in the layout
static bool g_position_identity = true;
// (xi crowdtex, wl_gx_direct_forget_matrices) what the position matrix holds not known; the palette's, normal and sphere
// matrices not known (bit k), their next loads counted sent (the set bits left alone: the host's drawing reads them)
static bool g_position_forgot;
static uint16_t g_palette_forgot, g_normals_forgot, g_sphere_forgot;
static uint32_t g_vertex_bytes;
// the channels' material registers (wl_gx_direct_material), the colours a layout takes from them
static uint8_t g_material[2][4], g_material_known;
// the lighting the console's direct layer holds (counted alike: gx_shadow.h)
static WlGxDirectLighting g_lighting;
static bool g_lighting_known;
// (xi palskin) the beliefs above the transform unit's matrix 0 as the console's layer keeps them, apart from what GX
// holds (s.position_matrix, s.lighting.normal_matrix: a list's indexed loads write those behind the layer's back): the
// position matrix last sent, and the lighting's normal matrix not known (wl_gx_direct_matrices_forget)
static float g_position_belief[3][4];
static bool g_lighting_nrm_lost;
// (xi palskin, wl_gx_direct_matrix_arrays) the arrays GX's indexed matrix loads read (CP arrays 12, 13)
static const void *g_mtx_array[2];
static bool g_current_lost; // (xi P3 step 3: wl_gx_direct_current_lost_get, the console layout's belief)
static uint32_t g_mtx_stride[2];
static uint32_t g_lighting_loads; // (dynarms: wl_gx_direct_load_counts)
// a renderer's own vertex formats: the sizes set, and the descriptor a test gives
static uint8_t g_format_bytes[8][WL_GX_VA_ATTRIBUTES];
static WlGxVtxDesc g_descriptor[WL_GX_VA_ATTRIBUTES + 1];
static unsigned g_descriptor_count;
static void (*g_hook)(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count);
static void *g_hook_user;
// bit n: array n's elements are the processor's words (wl_gx_direct_array_words), not GX's bytes
static uint16_t g_array_words;
// the count-only mode (gx_direct_host.h): -1 until the environment is read; the primitive's (at its
// start), and its layout's wire as wire_bytes gives it, worked out once a primitive in that mode
static int g_count_mode = -1;
static bool g_counting, g_wire_describable, g_wire_stale = true;
static uint32_t g_wire_read, g_wire_indexes;
// ...and the order of an indexed vertex's stores, as the Wii's layer notes it (input_of): 0 an index,
// else that many words
static uint8_t g_order[WL_GX_VA_ATTRIBUTES];
static unsigned g_order_count;
// the FIFO checker (gx_fifo_check_host.h): a batch's stores recorded whole, not vertex by vertex
static bool g_batch_recorded;
// the layout's descriptor as the Wii's gives GX, and the coordinates whose arrays are due in their slots
// (gx_direct_wii.c's send_tex_arrays)
static WlGxDirectDescriptor g_desc;
static uint8_t g_tex_arrays_due;
static void send_tex_arrays(void);

const WlHostGxDirect *wl_host_gx_direct(void) {
    return &s;
}

void wl_host_gx_direct_set(const WlHostGxDirect *state) {
    s = *state;
    g_layout_known = true;
    // (GX's state given whole, not through the setters: the layer's beliefs about the matrices are not GX's)
    g_position_forgot = true;
    g_lighting_known = false;
}

void wl_host_gx_direct_reset(void) {
    memset(&s, 0, sizeof s);
    memset(g_format_bytes, 0, sizeof g_format_bytes);
    g_array_words = 0;
    g_flush_due = g_layout_known = false;
    g_descriptor_count = 0;
}

void wl_host_gx_direct_hook(void (*hook)(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices,
                                         uint32_t count),
                            void *user) {
    g_hook = hook;
    g_hook_user = user;
}

void wl_gx_direct_begin(void) {
    unsigned n;

    // (as the console's: the maps' textures kept with the maps as a cache, gx_shadow.h)
    wl_host_gx_invalidate_shadow_maps(wl_gx_shadow_maps_cache_on() ? 0u : 0xFFu);
    wl_gx_shadow_maps_begin();
    s.begins++;
    s.position_matrix_set = false;
    s.palette_set = 0;
    s.normals_set = 0;
    s.sphere_set = 0;
    g_position_identity = true;
    g_position_forgot = false;
    g_lighting_nrm_lost = false;
    g_palette_forgot = g_normals_forgot = g_sphere_forgot = 0;
    g_current_lost = false; // (xi P3 step 3: the console's begin sets GX_PNMTX0 current)
    for (n = 0; n < 8; n++) {
        s.texgen[n].set = false;
    }
    s.frame_set = 0;
    g_flush_due = true;
    g_layout_known = false;
    g_material_known = 0;
    g_lighting_known = false;
}

void wl_gx_direct_flush_after(void) {
    g_flush_due = true;
}

void wl_gx_direct_set_xf_flush_safe(bool on) {
    g_flush_safe = on;
}

void wl_gx_direct_set_xf_flush(bool on) {
    g_flush_off = !on;
}

void wl_gx_direct_fifo_verify(uint32_t every) {
    (void)every; // (the console's: gx_direct.h)
}

// (the Wii's bisection switches: kept, and nothing on the host left out for them)
static WlGxBisect g_bisect;

static bool g_tlut512; // (wl_gx_direct_tlut512)

void wl_gx_bisect_set(const WlGxBisect *bisect) {
    g_bisect = *bisect;
    wl_gx_shadow_maps_cache(!bisect->maps_fixed);
    // (the TLUT slots' regions as the console's wl_gx_wii_regions_apply lays them)
    wl_gx_shadow_tlut_layout(wl_gx_shadow_tmem_layout(bisect->tmem_shared, bisect->tmem_b, bisect->tmem_apart),
                             g_tlut512);
}

void wl_gx_direct_tlut512(bool packed) {
    g_tlut512 = packed;
    wl_gx_bisect_set(&g_bisect);
}

const WlGxBisect *wl_gx_bisect(void) {
    return &g_bisect;
}

void wl_gx_direct_layout(const WlGxDirectLayout *layout) {
    unsigned n;

    if (g_layout_known && memcmp(&s.layout, layout, sizeof s.layout) == 0) {
        return;
    }
    s.layout = *layout;
    g_current_lost = layout->matrix_index; // (xi P3 step 3: the console's rule, its GX_SetCurrentMtx where one was lost)
    for (n = 0; n < 8; n++) {
        s.texgen[n].set = false;
    }
    s.frame_set = 0;
    g_wire_stale = true;
    g_layout_known = true;
    s.stats.layouts++;
    wl_gx_direct_descriptor(layout, g_bisect.texcoord_gaps, &g_desc);
    g_tex_arrays_due = 0xFF;
    wl_gx_fifo_check_layout(layout, g_bisect.texcoord_gaps);
    {
        uint32_t chans, texgens;

        wl_gx_direct_layout_outputs(layout, &chans, &texgens);
        g_vertex_bytes = wl_gx_shadow_layout_vertex_bytes(layout);
        wl_gx_shadow_fifo(WL_GX_FIFO_LAYOUT, wl_gx_shadow_layout_bytes(texgens, chans, layout->lit != 0));
    }
}

void wl_platform_heap_exempt(bool on) __attribute__((weak));

static WlGxDirectVertex *g_vertices;
static uint32_t g_capacity, g_expected, g_received;
static bool g_in_primitive;
static uint32_t wire_bytes(const WlGxDirectLayout *layout, bool *describable, uint32_t *indexes);

static void order_note(const WlGxDirectLayout *layout, unsigned attribute, uint8_t words) {
    if (g_order_count >= WL_GX_VA_ATTRIBUTES) {
        return;
    }
    if (layout->indexed & (1u << attribute)) {
        g_order[g_order_count++] = 0;
    } else if (g_order_count != 0 && g_order[g_order_count - 1] != 0) {
        g_order[g_order_count - 1] = (uint8_t)(g_order[g_order_count - 1] + words);
    } else {
        g_order[g_order_count++] = words;
    }
}

// the order of the layout's attributes as the Wii's layer describes them (wl_gx_direct_layout there)
static void wire_order(const WlGxDirectLayout *layout) {
    unsigned n, projected = layout->lit ? 1u : 0u;

    g_order_count = 0;
    order_note(layout, WL_GX_DIRECT_ARRAY_POSITION, 3);
    for (n = 0; n < 8; n++) {
        projected += (layout->texcoords_projected >> n) & 1u;
    }
    if (projected == 1u) {
        order_note(layout, WL_GX_DIRECT_ARRAY_NORMAL, 3);
    } else if (projected > 1u) {
        order_note(layout, WL_GX_DIRECT_ARRAY_NORMAL, 9);
    }
    for (n = 0; n < 2u; n++) {
        if (layout->colors > n && !(layout->colors_register & (1u << n))) {
            order_note(layout, WL_GX_DIRECT_ARRAY_COLOR0 + n, 1);
        }
    }
    for (n = 0; n < 8; n++) {
        if (layout->texcoords & (1u << n)) {
            order_note(layout, WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, (layout->texcoord_s & (1u << n)) ? 1 : 2);
        }
    }
}

void wl_host_gx_direct_count_only(bool on) {
    g_count_mode = on ? 1 : 0;
}

bool wl_host_gx_direct_counting(void) {
    if (g_count_mode < 0) {
        const char *mode = getenv("WL_XB_GXSTUB");

        g_count_mode = mode != NULL && strcmp(mode, "count") == 0 ? 1 : 0;
    }
    return g_count_mode != 0;
}

// dlist: the recording under way (gx_direct_list.h: wl_gx_direct_list_begin to _end; off: the primitives drawn)
static WlGxListRec rec;

// room for a primitive's `count` vertices: false when none
static bool vertices_room(uint32_t count) {
    if (count > g_capacity) {
        // (the recorder is the host's alone: kept out of the host heap's count, mem_census.h)
        if (wl_platform_heap_exempt != NULL) {
            wl_platform_heap_exempt(true);
        }
        WlGxDirectVertex *grown = realloc(g_vertices, count * sizeof *grown);
        if (wl_platform_heap_exempt != NULL) {
            wl_platform_heap_exempt(false);
        }
        if (grown == NULL) {
            return false;
        }
        g_vertices = grown;
        g_capacity = count;
    }
    return true;
}

// The state a primitive is sent after, a primitive's and a list call's (dlist), as the console's (gx_direct_wii.c
// primitive_state): a coordinate's array, the maps, the ledger's check, a token put off, the flush. true: the flush
static bool primitive_state(void) {
    bool flush;

    if (g_tex_arrays_due != 0) {
        send_tex_arrays();
    }
    wl_tev_maps_follow(); // (the stages read the maps their textures went to, as the console's: gx_shadow.h)
    if (wl_gx_ledger_active) {
        wl_gx_ledger_host_primitive(); // (the GX state ledger's check: gx_ledger.h)
    }
    if (wl_gx_shadow_token_due()) {
        // (the console's token put off, counted where it sends it, and the flush after it: gx_direct_wii.c)
        wl_gx_shadow_token();
        g_flush_due = true;
    }
    if (g_flush_safe && wl_gx_shadow_raster_written()) {
        g_flush_due = true; // (raster state since the last primitive: the flush's safe mode, as the console's)
    }
    wl_gpu_buffer_sync(); // (the sync a NoSync commit owes, counted where the console pays it: gx_flush_wii.c)
    flush = g_flush_due && !g_flush_off;
    s.stats.flushes += flush ? 1u : 0u;
    g_flush_due = false;
    return flush;
}

static void primitive_checks(void);

void wl_gx_direct_primitive_begin(WlGxDirectPrim prim, uint32_t count) {
    bool flush;

    if (__builtin_expect(rec.on, 0)) {
        wl_gx_list_rec_primitive(&rec, prim, count); // (dlist: into the list, nothing drawn)
        return;
    }
    g_in_primitive = false;
    if (count == 0 || count > 65535u || !g_layout_known) {
        wl_gx_fb(WL_GX_FB_DIRECT_DRAW_REFUSED); // (gx_fallback.h: as the console's)
        return;
    }
    if (!vertices_room(count)) {
        return;
    }
    flush = primitive_state();
    g_in_primitive = true;
    g_counting = wl_host_gx_direct_counting();
    if (!g_counting) {
        wl_gx_fifo_check_begin(s.stats.draws + 1u, count);
    }
    if (g_counting && g_wire_stale) {
        g_wire_read = wire_bytes(&s.layout, &g_wire_describable, &g_wire_indexes);
        wire_order(&s.layout);
        g_wire_stale = false;
    }
    // (the console's flush strip counted with the primitive: of its state, in its batch, gx_direct_wii.c)
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u + count * g_vertex_bytes + (flush ? 3u + 8u * g_vertex_bytes : 0u));
    g_expected = count;
    g_received = 0;
    s.prim = prim;
    s.count = count;
    s.stats.draws++;
    s.stats.vertices += count;
    primitive_checks();
}

// a primitive's checks (wl_gx_check_draw's findings by the draw; the maps the FIFO checker's texture unit reads)
static void primitive_checks(void) {
    {
        uint32_t chans, texgens, maps = 0, found, bit;

        wl_gx_direct_layout_outputs(&s.layout, &chans, &texgens);
        for (bit = 0; bit < 8; bit++) {
            maps |= s.map_kind[bit] != WL_HOST_GX_MAP_NONE ? 1u << bit : 0u;
        }
        found = wl_gx_check_draw(chans, texgens, maps, wl_host_tev_last());
        for (bit = 0; found != 0 && bit < WL_GX_CHECKS; bit++) {
            if ((found & (1u << bit)) && s.check_draws[bit]++ == 0) {
                s.check_first_draw[bit] = s.stats.draws;
            }
        }
        if (wl_host_gx_fifo_checking()) {
            // (the maps the stages read, as the console's texture unit fetches them: gx_fifo_check_host.h)
            const WlTevProgram *tev = wl_host_tev_last();
            WlGxFifoCheckMap held[8];
            uint32_t read = 0;

            memset(held, 0, sizeof held);
            for (bit = 0; tev != NULL && bit < tev->stage_count && bit < WL_TEV_MAX_STAGES; bit++) {
                uint8_t m = tev->stages[bit].texmap;

                read |= m < 8u && s.map_kind[m] != WL_HOST_GX_MAP_NONE ? 1u << m : 0u;
            }
            for (bit = 0; bit < 8u; bit++) {
                if (s.map_kind[bit] == WL_HOST_GX_MAP_TEXTURE) {
                    const WlGxTexObj *t = &s.map_objects[bit];

                    held[bit].address = (uintptr_t)wl_host_gx_tex_image(t);
                    held[bit].format = t->format;
                    held[bit].width = t->width;
                    held[bit].height = t->height;
                    held[bit].mips = t->mips != 0 ? t->mips : 1u;
                    held[bit].set = wl_gx_shadow_texture_region(t->format, t->mips, g_bisect.regions_libogc);
                    held[bit].min_filter = wl_gx_min_filter_legal(t->sampler.min_filter, t->format, t->mips);
                    held[bit].tlut = t->tlut;
                } else if (s.map_kind[bit] == WL_HOST_GX_MAP_RAMP) {
                    held[bit].format = WL_GX_TEX_I8;
                    held[bit].width = WL_GX_RAMP_WIDTH;
                    held[bit].height = WL_GX_RAMP_HEIGHT;
                    held[bit].mips = 1;
                }
            }
            wl_gx_fifo_check_maps(s.stats.draws, held, read,
                                  (uint32_t)wl_gx_shadow_tmem_layout(g_bisect.tmem_shared, g_bisect.tmem_b, g_bisect.tmem_apart),
                                  g_tlut512, g_bisect.regions_libogc);
        }
    }
}

// a lit channel's component as GX's lighting makes it: the ambient plus the signed dot product of the
// normal (through the normal matrix) and the light's direction, times the light's colour, clamped
// WL_GX_LITOLD in the environment: the lit channel in floats and rounded, as before card 40
static bool lit_old(void) {
    static int old = -1;

    if (old < 0) {
        old = getenv("WL_GX_LITOLD") != NULL;
    }
    return old != 0;
}

// skinrest: the vertex's position as the position matrix makes it (GX's eye space: a matrix_index layout's own matrix
// of the palette, as gxsoft's vertex_transform takes it), where a point light reads it
static void eye_position(const WlGxDirectVertex *v, float eye[3]) {
    const float (*m)[4] = NULL;
    unsigned r;

    if (s.layout.matrix_index && v->matrix >= 3u && v->matrix / 3u < WL_GX_DIRECT_MATRICES) {
        m = (const float (*)[4])s.palette[v->matrix / 3u];
    } else if (s.position_matrix_set) {
        m = (const float (*)[4])s.position_matrix;
    }
    for (r = 0; r < 3; r++) {
        eye[r] = m == NULL ? v->position[r]
                           : m[r][0] * v->position[0] + m[r][1] * v->position[1] + m[r][2] * v->position[2] + m[r][3];
    }
}

// (vcolit: `material` the channel's material component, 255 for the register's white, the vertex's for lit_vertex)
static uint8_t lit_component(const float normal[3], uint8_t matrix, const float eye[3], unsigned channel,
                             unsigned component, uint8_t material) {
    const WlGxDirectLighting *l = &s.lighting;
    float value = (float)l->ambient[channel / 2u][component] / 255.0f, sum = 0.0f, n[3];
    // (a matrix_index layout's vertex lit through its matrix's normal matrix, wl_gx_direct_normal_matrices; matrix 0's,
    // or one not loaded since wl_gx_direct_begin, the lighting's)
    const unsigned k0 = s.layout.matrix_index ? matrix / 3u : 0u;
    const float (*nm)[3] = k0 != 0u && k0 < WL_GX_DIRECT_MATRICES && (s.normals_set & (1u << k0))
                               ? (const float (*)[3])s.normals[k0]
                               : (const float (*)[3])l->normal_matrix;
    unsigned r, k;
    int32_t illum;

    float length;

    for (r = 0; r < 3; r++) {
        n[r] = nm[r][0] * normal[0] + nm[r][1] * normal[1] + nm[r][2] * normal[2];
    }
    // (made of unit length, as the console's transform unit does before it lights: RVL SDK GX.pdf 5.1 p34, 6.3 p44)
    length = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (length > 0.0f) {
        n[0] /= length;
        n[1] /= length;
        n[2] /= length;
    }
    // (its own light, then its extras: light 4 + k; vcolit: then the shared ones, light k - 5 of 0..3)
    for (k = 0; k < 9u; k++) {
        const unsigned light = k == 0 ? channel : k < 5u ? 3u + k : k - 5u; // (GX's light: GX_LIGHT0 << light)
        const float *direction = light < 4u ? l->direction[light] : l->extra_direction[light - 4u];
        const uint8_t *color = light < 4u ? l->color[light] : l->extra_color[light - 4u];
        float dot, ld[3];

        if (k != 0 && k < 5u && !(l->extra[channel] & (1u << (k - 1u)))) {
            continue;
        }
        if (k >= 5u && (light == channel || !(l->shared[channel] & (1u << light)))) {
            continue;
        }
        if (l->point & (1u << light)) {
            // (skinrest: a point light: its direction from the vertex's eye-space position, its distance's
            // attenuation 1 / (k0 + k1 d + k2 d^2), as GX_AF_SPOT with the angle's attenuation 1: GX.pdf 6.3)
            const float *pp = l->position[light], *ka = l->attenuation[light];
            float d, den;

            ld[0] = pp[0] - eye[0];
            ld[1] = pp[1] - eye[1];
            ld[2] = pp[2] - eye[2];
            d = sqrtf(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
            dot = d > 0.0f ? (n[0] * ld[0] + n[1] * ld[1] + n[2] * ld[2]) / d : 0.0f;
            if ((l->clamped & (1u << channel)) && !(dot > 0.0f)) {
                dot = 0.0f;
            }
            den = ka[0] + ka[1] * d + ka[2] * d * d;
            dot = den > 0.0f ? dot / den : 0.0f;
        } else {
            dot = n[0] * direction[0] + n[1] * direction[1] + n[2] * direction[2];
            if ((l->clamped & (1u << channel)) && !(dot > 0.0f)) {
                dot = 0.0f;
            }
        }
        value += dot * ((float)color[component] / 255.0f);
        sum += dot * (float)color[component];
    }
    if (lit_old()) {
        value = value > 1.0f ? 1.0f : value > 0.0f ? value : 0.0f;
        return (uint8_t)(value * (float)material + 0.5f);
    }
    // (as card 40's console lights (gxxf.bin's lit_diffuse, lit_production): the lights' sum in 256ths of a
    // colour's 255, cut toward 0 (GX.pdf Eq. 6-6's SignedInt), the illumination clamped to 0..255 (Eq. 6-4) and
    // the white register material times it as (m (i + (i >> 7))) >> 8 (Eq. 6-3; lit_matamb exact); vcolit: the
    // vertex's material the same way)
    illum = (int32_t)l->ambient[channel / 2u][component];
    sum = sum * (256.0f / 255.0f);
    illum += sum >= 256.0f ? 256 : sum <= -256.0f ? -256 : sum == sum ? (int32_t)sum : 0;
    illum = illum < 0 ? 0 : illum > 255 ? 255 : illum;
    return (uint8_t)(((uint32_t)material * (uint32_t)(illum + (illum >> 7))) >> 8);
}

static void vertex_take(const WlGxDirectVertex *vertex);

void wl_gx_direct_vertex(const WlGxDirectVertex *vertex) {
    rec.failed |= rec.on; // (dlist: a list takes indexed vertices alone)
    if (g_in_primitive && !g_counting) {
        wl_gx_fifo_check_struct_vertex(); // (libogc's calls on the Wii: not checked)
    }
    vertex_take(vertex);
}

// The colours a vertex's channels read as the console's GX takes them: its transform unit is told how many
// colours a vertex sends, not which (XF 0x1008, as for the texture coordinates), so the colours sent are its
// inputs 0 and 1 in order, and a channel that reads the vertex reads the input of its own number. Colour 1
// sent alone (colour 0 the register's) is input 0, which channel 0 does not read, and channel 1 reads an input
// no vertex sends: drawn 0, as gxsoft draws any channel the layout does not send (the SDK's GXSetChanCtrl and
// GXSetVtxDesc pages; the verifier's warning 070). Dolphin files the colours by their names.
static bool colors_by_count(WlGxDirectVertex *v) {
    if ((s.layout.colors_register & 3u) != 1u || s.layout.colors < 2u) {
        return false;
    }
    memset(v->color[1], 0, sizeof v->color[1]);
    return true;
}

// a vertex made: kept for the primitive, its channels' colours as the console reads them, its lit channels'
// colours made
static void vertex_take(const WlGxDirectVertex *vertex) {
    if (g_counting) {
        g_received += g_in_primitive && g_received < g_expected ? 1u : 0u;
        return;
    }
    if (g_in_primitive && g_received < g_expected) {
        g_vertices[g_received] = *vertex;
        if (colors_by_count(&g_vertices[g_received])) {
            s.color1_unsent++;
            vertex = &g_vertices[g_received];
        }
        if (s.layout.lit) {
            WlGxDirectVertex *v = &g_vertices[g_received];
            unsigned channel, c;
            float eye[3] = {0.0f, 0.0f, 0.0f};

            if (s.lighting.point != 0) {
                eye_position(v, eye); // (skinrest: a point light reads it)
            }

            for (channel = 0; channel < 4u; channel++) {
                // (vcolit: the material the vertex's colour as it came, else the register's white)
                const bool vtx = (s.layout.lit_vertex & (1u << channel)) != 0;

                if (!(s.layout.lit & (1u << channel))) {
                    continue;
                }
                if (channel & 1u) {
                    v->color[channel / 2u][3] = lit_component(v->normal, v->matrix, eye, channel, 3,
                                                              vtx ? v->color[channel / 2u][3] : 255u);
                } else {
                    for (c = 0; c < 3u; c++) {
                        v->color[channel / 2u][c] = lit_component(v->normal, v->matrix, eye, channel, c,
                                                                  vtx ? v->color[channel / 2u][c] : 255u);
                    }
                }
            }
            vertex = v;
        }
        if (g_received < WL_HOST_GX_DIRECT_KEPT) {
            s.vertices[g_received] = *vertex;
        }
        g_received++;
    }
}

// the bytes of a vertex GX reads in a layout, as the Wii's direct layer describes it
// (wii/gx_direct_wii.c: a 16-bit index for an indexed attribute; floats; colours RGBA8), and
// whether the layout is one that layer can describe at all
static uint32_t wire_bytes(const WlGxDirectLayout *layout, bool *describable, uint32_t *indexes) {
    uint32_t bytes = 0;
    unsigned n, projected = 0;

#define WL_WIRE_INDEXED(attribute) ((layout->indexed & (1u << (attribute))) ? ((*indexes)++, true) : false)
    *indexes = 0;
    bytes += layout->matrix_index ? 1u : 0u; // (the matrix palette's index: one byte)
    bytes += layout->matrix_index && layout->texcoords_normal_sphere ? 1u : 0u; // (approxskin: a texture matrix's)
    bytes += WL_WIRE_INDEXED(WL_GX_DIRECT_ARRAY_POSITION) ? 2u : 12u;

    for (n = 0; n < 8; n++) {
        projected += (layout->texcoords_projected >> n) & 1u;
    }
    // (a lit layout's normal and the projected coordinates: no more than the normal, binormal and
    // tangent hold, at one index when indexed; a sphere map's a projected one)
    *describable = (layout->texcoords_sphere & (uint8_t)~layout->texcoords_projected) == 0 &&
                   projected + (layout->lit ? 1u : 0u) <= WL_GX_DIRECT_PROJECTED;
    projected += layout->lit && projected != 0 ? 1u : 0u;
    if (projected != 0u && WL_WIRE_INDEXED(WL_GX_DIRECT_ARRAY_NORMAL)) {
        bytes += 2u;
    } else if (projected == 1u) {
        bytes += 12u;
    } else if (projected > 1u) {
        bytes += 36u;
    } else if (layout->lit) {
        bytes += WL_WIRE_INDEXED(WL_GX_DIRECT_ARRAY_NORMAL) ? 2u : 12u;
    }
    for (n = 0; n < layout->colors && n < 2u; n++) {
        bytes += (layout->colors_register & (1u << n)) ? 0u : WL_WIRE_INDEXED(WL_GX_DIRECT_ARRAY_COLOR0 + n) ? 2u : 4u;
    }
    for (n = 0; n < 8; n++) {
        if (layout->texcoords & (1u << n)) {
            bytes += WL_WIRE_INDEXED(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n) ? 2u
                     : (layout->texcoord_s & (1u << n))                             ? 4u
                                                                                    : 8u;
        }
    }
#undef WL_WIRE_INDEXED
    return bytes;
}

// n vertices of `sent` bytes each against the `read` GX would take for each
static void wire_note(uint32_t sent, uint32_t read, bool describable, uint32_t n) {
    s.wire_bytes += (uint64_t)sent * n;
    if ((sent == read && describable) || n == 0) {
        return;
    }
    if (s.wire_mismatches == 0) {
        s.wire_first_draw = s.stats.draws;
        s.wire_first_sent = sent;
        s.wire_first_read = describable ? read : 0;
        s.wire_first_layout = s.layout;
    }
    s.wire_mismatches += n;
}

static void wire_check(uint32_t sent) {
    bool describable;
    uint32_t indexes, read = wire_bytes(&s.layout, &describable, &indexes);

    wire_note(sent, read, describable, 1);
}

// the count-only mode's n vertices of `count` words each, sent as words (indexed: through indices, an
// index for each indexed attribute and then the words while they last), counted and checked as the
// decoding does vertex by vertex
// (skinarrays, mb: the matrix bytes an indexed vertex sends first: wl_gx_direct_vertices_matrix_index's)
static void count_vertices_mb(uint32_t n, uint32_t count, bool indexed, uint32_t mb) {
    uint32_t sent, room;

    if (!g_in_primitive || n == 0) {
        return;
    }
    if (indexed) {
        uint32_t at = g_wire_indexes * 2u + mb;
        uint32_t direct = g_wire_read > at ? (g_wire_read - at) / 4u : 0;

        sent = at + 4u * (count < direct ? count : direct);
        s.indexed_vertices += n;
    } else {
        // (a matrix_index layout's first word a byte on the wire; approxskin: two with a sphere map's texture matrix)
        sent = s.layout.matrix_index && count != 0 ? count * 4u - (s.layout.texcoords_normal_sphere ? 2u : 3u)
                                                   : count * 4u;
    }
    wire_note(sent, g_wire_read, g_wire_describable, n);
    if (!indexed && count < (s.layout.matrix_index ? 4u : 3u)) {
        return; // (no vertex made of fewer than a position's words)
    }
    room = g_expected - g_received;
    g_received += n < room ? n : room;
}

static void count_vertices(uint32_t n, uint32_t count, bool indexed) {
    count_vertices_mb(n, count, indexed, 0);
}

void wl_gx_direct_vertex_words(const uint32_t *words, uint32_t count) {
    WlGxDirectVertex v;
    uint32_t i = 3, n;
    const bool matrix = s.layout.matrix_index != 0 && count != 0;

    rec.failed |= rec.on; // (dlist: a list takes indexed vertices alone)

    if (g_counting) {
        if (g_in_primitive) {
            if (matrix && s.layout.texcoords_normal_sphere) {
                // (approxskin: and the sphere map's texture matrix's)
                if (g_bisect.pipe32) {
                    wl_gx_pipe_vertices_matrix2(g_pipe, &words, 1, count);
                } else {
                    wl_gx_pipe_vertices_matrix2_64(g_pipe, &words, 1, count);
                }
            } else if (matrix) {
                // (the matrix palette's index a byte, as the console's)
                if (g_bisect.pipe32) {
                    wl_gx_pipe_vertices_matrix(g_pipe, &words, 1, count);
                } else {
                    wl_gx_pipe_vertices_matrix64(g_pipe, &words, 1, count);
                }
            } else if (g_bisect.pipe32) {
                wl_gx_pipe_words(g_pipe, words, count);
            } else {
                wl_gx_pipe_words64(g_pipe, words, count);
            }
        }
        count_vertices(1, count, false);
        return;
    }
    // (the words back into a vertex, by the layout, as the FIFO would read them)
    memset(&v, 0, sizeof v);
    if (g_in_primitive) {
        wire_check(matrix ? count * 4u - (s.layout.texcoords_normal_sphere ? 2u : 3u) : count * 4u);
        if (!g_batch_recorded) {
            wl_gx_fifo_check_words(words, count, g_bisect.pipe32);
        }
    }
    if (matrix) {
        v.matrix = (uint8_t)words[0]; // (its low byte, as the FIFO takes it)
        v.texmatrix = (uint8_t)(words[0] >> 8); // (approxskin: a texcoords_normal_sphere layout's second byte)
        words++;
        count--;
    }
    if (count < 3) {
        return;
    }
    memcpy(v.position, words, sizeof v.position);
    if (s.layout.lit && i + 3u <= count) {
        memcpy(v.normal, &words[i], sizeof v.normal);
        i += 3u;
    }
    if (s.layout.texcoords_projected) {
        unsigned projected = s.layout.lit ? 1u : 0u, k;

        // (the projected coordinates' (s, t, q), as the normal or normal, binormal and tangent)
        for (n = 0; n < 8; n++) {
            if ((s.layout.texcoords_projected & (1u << n)) && i + 3u <= count) {
                memcpy(&v.texcoord[n][0], &words[i], sizeof(float));
                memcpy(&v.texcoord[n][1], &words[i + 1u], sizeof(float));
                memcpy(&v.texcoord_q[n], &words[i + 2u], sizeof(float));
                i += 3u;
                projected++;
            }
        }
        for (k = projected; projected > 1u && k < 3u; k++) {
            i += 3u;
        }
    }
    for (n = 0; n < s.layout.colors && n < 2; n++) {
        if (s.layout.colors_register & (1u << n)) {
            // (GX's channel reads the register: the colour every vertex would have sent)
            memcpy(v.color[n], g_material[n], 4);
        } else if (i < count) {
            v.color[n][0] = (uint8_t)(words[i] >> 24);
            v.color[n][1] = (uint8_t)(words[i] >> 16);
            v.color[n][2] = (uint8_t)(words[i] >> 8);
            v.color[n][3] = (uint8_t)words[i];
            i++;
        }
    }
    for (n = 0; n < 8; n++) {
        if (!(s.layout.texcoords & (1u << n))) {
            continue;
        }
        if (i < count) {
            memcpy(&v.texcoord[n][0], &words[i++], sizeof(float));
        }
        if (!(s.layout.texcoord_s & (1u << n)) && i < count) {
            memcpy(&v.texcoord[n][1], &words[i++], sizeof(float));
        }
    }
    vertex_take(&v);
}

void wl_gx_direct_vertices_words(const uint32_t *const *vertices, uint32_t n, uint32_t count) {
    uint32_t v;

    rec.failed |= rec.on; // (dlist: a list takes indexed vertices alone)
    if (g_counting) {
        if (g_in_primitive) {
            if (s.layout.matrix_index && s.layout.texcoords_normal_sphere) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_vertices_matrix2(g_pipe, vertices, n, count);
                } else {
                    wl_gx_pipe_vertices_matrix2_64(g_pipe, vertices, n, count);
                }
            } else if (s.layout.matrix_index) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_vertices_matrix(g_pipe, vertices, n, count);
                } else {
                    wl_gx_pipe_vertices_matrix64(g_pipe, vertices, n, count);
                }
            } else if (g_bisect.pipe32) {
                wl_gx_pipe_vertices(g_pipe, vertices, n, count);
            } else {
                wl_gx_pipe_vertices64(g_pipe, vertices, n, count);
            }
        }
        count_vertices(n, count, false);
        return;
    }
    if (g_in_primitive) {
        wl_gx_fifo_check_vertices(vertices, n, count, g_bisect.pipe32);
    }
    g_batch_recorded = true;
    for (v = 0; v < n; v++) {
        wl_gx_direct_vertex_words(vertices[v], count);
    }
    g_batch_recorded = false;
}

void wl_gx_direct_vertices_refs(const uint32_t *words, const uint32_t *refs, uint32_t base, uint32_t n,
                                uint32_t count) {
    const uint32_t *at[256];
    uint32_t v, k;

    rec.failed |= rec.on; // (dlist: a list takes indexed vertices alone)

    if (g_counting) {
        // (the console's loops by reference, gx_direct_wii.c's: counted as wl_gx_direct_vertices_words counts)
        if (g_in_primitive && !g_bisect.refs_old) {
            // (refs: two vertices an iteration, the pipe made in the loop: WL_PIPE_LOCAL above)
            if (s.layout.matrix_index && s.layout.texcoords_normal_sphere) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_refs2_matrix2(g_pipe, words, refs, base, n, count);
                } else if (!wl_gx_shadow_gxmat_old) {
                    wl_gx_pipe_refs3_matrix2_64(g_pipe, words, refs, base, n, count); // (gxmat: to 24 words)
                } else {
                    wl_gx_pipe_refs2_matrix2_64(g_pipe, words, refs, base, n, count);
                }
            } else if (s.layout.matrix_index) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_refs2_matrix(g_pipe, words, refs, base, n, count);
                } else if (!wl_gx_shadow_gxmat_old) {
                    wl_gx_pipe_refs3_matrix64(g_pipe, words, refs, base, n, count); // (gxmat: to 24 words)
                } else {
                    wl_gx_pipe_refs2_matrix64(g_pipe, words, refs, base, n, count);
                }
            } else if (g_bisect.pipe32) {
                wl_gx_pipe_refs2(g_pipe, words, refs, base, n, count);
            } else if (!wl_gx_shadow_gxmat_old) {
                wl_gx_pipe_refs3_64(g_pipe, words, refs, base, n, count); // (gxmat: to 24 words)
            } else {
                wl_gx_pipe_refs2_64(g_pipe, words, refs, base, n, count);
            }
        } else if (g_in_primitive) {
            if (s.layout.matrix_index && s.layout.texcoords_normal_sphere) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_refs_matrix2(g_pipe, words, refs, base, n, count);
                } else {
                    wl_gx_pipe_refs_matrix2_64(g_pipe, words, refs, base, n, count);
                }
            } else if (s.layout.matrix_index) {
                if (g_bisect.pipe32) {
                    wl_gx_pipe_refs_matrix(g_pipe, words, refs, base, n, count);
                } else {
                    wl_gx_pipe_refs_matrix64(g_pipe, words, refs, base, n, count);
                }
            } else if (g_bisect.pipe32) {
                wl_gx_pipe_refs(g_pipe, words, refs, base, n, count);
            } else {
                wl_gx_pipe_refs64(g_pipe, words, refs, base, n, count);
            }
        }
        count_vertices(n, count, false);
        return;
    }
    // (the vertices' addresses, a chunk at a time, as wl_gx_direct_vertices_words takes them)
    for (; n != 0; n -= k, refs += k) {
        k = n < 256u ? n : 256u;
        for (v = 0; v < k; v++) {
            at[v] = words + (size_t)(refs[v] - base) * count;
        }
        wl_gx_direct_vertices_words(at, k, count);
    }
}

void wl_gx_direct_vertices_index(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *words,
                                 uint32_t count) {
    uint32_t v;

    if (__builtin_expect(rec.on, 0)) {
        // (dlist: into the list, as the console's loops write them: gx_direct_wii.c)
        wl_gx_list_rec_index(&rec, g_desc.order, g_desc.order_count, indices, base, n, words, count);
        return;
    }

    if (g_in_primitive) {
        wl_gpu_buffer_sync(); // (as the console's: a batch's slots made inside the primitive, gx_direct_wii.c)
    }
    if (g_counting) {
        if (g_in_primitive) {
            if (g_bisect.pipe32) {
                wl_gx_pipe_vertices_index(g_pipe, g_order, g_order_count, indices, base, n, words, count);
            } else {
                wl_gx_pipe_vertices_index64(g_pipe, g_order, g_order_count, indices, base, n, words, count);
            }
        }
        count_vertices(n, count, true);
        return;
    }
    if (g_in_primitive) {
        wl_gx_fifo_check_vertices_index(indices, base, n, words, count, g_bisect.pipe32);
    }
    g_batch_recorded = true;
    for (v = 0; v < n; v++) {
        wl_gx_direct_vertex_index((uint16_t)(indices != NULL ? indices[v] - base : v), words, count);
    }
    g_batch_recorded = false;
}

void wl_gx_direct_vertices_gather(const uint32_t *indices, uint32_t base, uint32_t n, const WlGxDirectGather *from,
                                  uint32_t from_count) {
    const uint32_t *src[WL_GX_DIRECT_GATHER_MAX];
    uint32_t stride[WL_GX_DIRECT_GATHER_MAX], cnt[WL_GX_DIRECT_GATHER_MAX], w[WL_GX_DIRECT_GATHER_WORDS];
    uint32_t k, v, words = 0;
    bool indexed = false;

    if (__builtin_expect(rec.on, 0)) {
        // (xi gxzone: a layout with no indexed item records each vertex's own words; else failed: gx_direct_wii.c's)
        if (s.layout.matrix_index) {
            rec.failed = true;
        } else {
            wl_gx_list_rec_gather(&rec, g_desc.order, g_desc.order_count, indices, base, n, from, from_count);
        }
        return;
    }
    if (s.layout.matrix_index) {
        return;
    }
    from_count = from_count < WL_GX_DIRECT_GATHER_MAX ? from_count : WL_GX_DIRECT_GATHER_MAX;
    for (k = 0; k < from_count; k++) {
        src[k] = from[k].words;
        stride[k] = from[k].stride;
        cnt[k] = from[k].count;
        words += from[k].count;
    }
    words = words < WL_GX_DIRECT_GATHER_WORDS ? words : WL_GX_DIRECT_GATHER_WORDS;
    for (k = 0; k < g_desc.order_count; k++) {
        indexed = indexed || g_desc.order[k] == 0; // (the descriptor's items: the console's d.order)
    }
    if (g_in_primitive && indexed) {
        wl_gpu_buffer_sync(); // (as the console's)
    }
    if (g_counting) {
        // (the console's loop, gx_direct_wii.c's: counted as the indexed or the words' vertices)
        if (g_in_primitive) {
            wl_gx_pipe_vertices_gather(g_pipe, g_order, g_order_count, indices, base, n, src, stride, cnt, from_count);
        }
        count_vertices(n, words, indexed);
        return;
    }
    if (g_in_primitive) {
        wl_gx_fifo_check_vertices_gather(indices, base, n, src, stride, cnt, from_count);
    }
    // (each vertex's words gathered, then decoded as the vertex of indices and words, or of words alone)
    g_batch_recorded = true;
    for (v = 0; v < n; v++) {
        const uint32_t at = indices != NULL ? indices[v] - base : v;
        uint32_t m = 0, j;

        for (k = 0; k < from_count; k++) {
            for (j = 0; j < cnt[k] && m < WL_GX_DIRECT_GATHER_WORDS; j++) {
                w[m++] = src[k][(size_t)at * stride[k] + j];
            }
        }
        if (indexed) {
            wl_gx_direct_vertex_index((uint16_t)at, w, m);
        } else {
            wl_gx_direct_vertex_words(w, m);
        }
    }
    g_batch_recorded = false;
}

// the indexed coordinates' arrays into their slots' registers, as the Wii's send_tex_arrays before a
// primitive (counted alike; the FIFO checker's registers)
static void send_tex_arrays(void) {
    unsigned n, due = g_tex_arrays_due;

    g_tex_arrays_due = 0;
    for (n = 0; due != 0 && n < 8u; n++, due >>= 1) {
        unsigned attribute = WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, slot;

        if ((due & 1u) && s.arrays[attribute] != NULL && (s.layout.texcoords & (1u << n)) &&
            !(s.layout.texcoords_projected & (1u << n)) && (s.layout.indexed & (1u << attribute))) {
            slot = wl_gx_direct_array_slot(&g_desc, attribute);
            (void)wl_gx_shadow_array(slot, s.arrays[attribute], s.array_strides[attribute], g_bisect.arrays_always);
            wl_gx_fifo_check_array(slot, s.arrays[attribute], s.array_strides[attribute],
                                   (g_array_words & (1u << attribute)) != 0);
        }
    }
}

static void array_set(unsigned attribute, const void *data, uint32_t stride, bool words) {
    if (attribute >= WL_GX_DIRECT_ARRAY_TEXCOORD0 && attribute < WL_GX_DIRECT_ARRAY_NORMAL) {
        // (a coordinate's slot is the layout's: its register set before the primitive)
        g_tex_arrays_due |= (uint8_t)(1u << (attribute - WL_GX_DIRECT_ARRAY_TEXCOORD0));
    } else if (attribute <= WL_GX_DIRECT_ARRAY_NORMAL) {
        (void)wl_gx_shadow_array(attribute, data, stride, g_bisect.arrays_always); // (counted)
        wl_gx_fifo_check_array(attribute, data, stride, words);
    }
    if (attribute < 12u) {
        s.arrays[attribute] = data;
        s.array_strides[attribute] = stride;
        g_array_words = (uint16_t)((g_array_words & ~(1u << attribute)) | (words ? 1u << attribute : 0u));
    }
}

void wl_gx_direct_array(unsigned attribute, const void *data, uint32_t stride) {
    array_set(attribute, data, stride, false);
}

void wl_gx_direct_array_words(unsigned attribute, const void *data, uint32_t stride) {
    array_set(attribute, data, stride, true);
}

static float be_float(const uint8_t *p) {
    uint32_t bits = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    float f;

    memcpy(&f, &bits, sizeof f);
    return f;
}

// float k of an indexed attribute's element: GX's big-endian bytes, or the processor's word
static float element_float(unsigned attribute, const uint8_t *e, unsigned k) {
    float f;

    if (g_array_words & (1u << attribute)) {
        memcpy(&f, e + 4u * k, sizeof f);
        return f;
    }
    return be_float(e + 4u * k);
}

// an indexed attribute's element, or NULL when its array was not set
static const uint8_t *element(unsigned attribute, uint16_t index) {
    const uint8_t *array = s.arrays[attribute];

    return array != NULL ? array + (size_t)index * s.array_strides[attribute] : NULL;
}

static void vertex_index_take(uint16_t index, const uint32_t *words, uint32_t count, const uint8_t *mb);

void wl_gx_direct_vertex_index(uint16_t index, const uint32_t *words, uint32_t count) {
    rec.failed |= rec.on; // (dlist: a list takes the batches' calls alone)
    vertex_index_take(index, words, count, NULL);
}

// an indexed vertex (mb: skinarrays, its matrix bytes sent first, a matrix_index layout's one or two); at (dlist: a
// list's vertex as GX reads it) each indexed attribute's own index, NULL: `index` for every one
static void vertex_index_take_at(const uint16_t *at, uint16_t index, const uint32_t *words, uint32_t count,
                                 const uint8_t *mb);

static void vertex_index_take(uint16_t index, const uint32_t *words, uint32_t count, const uint8_t *mb) {
    vertex_index_take_at(NULL, index, words, count, mb);
}

#define INDEX_OF(attribute) (at != NULL ? at[(attribute)] : index)

static void vertex_index_take_at(const uint16_t *at, uint16_t index, const uint32_t *words, uint32_t count,
                                 const uint8_t *mb) {
    WlGxDirectVertex v;
    const uint8_t *e;
    uint32_t i = 0, n;
    const uint32_t nb = mb == NULL ? 0u : s.layout.texcoords_normal_sphere ? 2u : 1u;

    if (g_counting) {
        if (g_in_primitive) {
            WlHostPipe *pipe = g_pipe;
            uint32_t left = count;
            unsigned k;

            for (k = 0; k < nb; k++) {
                pipe->U8 = mb[k];
            }
            for (k = 0; k < g_order_count; k++) {
                if (g_order[k] == 0) {
                    pipe->U16 = index;
                    continue;
                }
                for (n = 0; n < g_order[k] && left != 0; n++, left--) {
                    pipe->U32 = *words++;
                }
            }
        }
        count_vertices_mb(1, count, true, nb);
        return;
    }
    // (the vertex as GX would read it: an indexed attribute from its array, the others' words)
    memset(&v, 0, sizeof v);
    if (g_in_primitive) {
        // (sent: the matrix bytes, an index for each indexed attribute, then the words while they last)
        bool describable;
        uint32_t indexes, read = wire_bytes(&s.layout, &describable, &indexes), direct;

        direct = read > indexes * 2u + nb ? (read - indexes * 2u - nb) / 4u : 0;
        wire_check(nb + indexes * 2u + 4u * (count < direct ? count : direct));
        if (!g_batch_recorded) {
            wl_gx_fifo_check_vertex_index(index, words, count);
        }
    }
    if (nb != 0) {
        v.matrix = mb[0]; // (as wl_gx_direct_vertex_words takes a matrix_index layout's first word's bytes)
        v.texmatrix = nb > 1u ? mb[1] : 0u;
    }
    if (s.layout.indexed & (1u << WL_GX_DIRECT_ARRAY_POSITION)) {
        if ((e = element(WL_GX_DIRECT_ARRAY_POSITION, INDEX_OF(WL_GX_DIRECT_ARRAY_POSITION))) != NULL) {
            v.position[0] = element_float(WL_GX_DIRECT_ARRAY_POSITION, e, 0);
            v.position[1] = element_float(WL_GX_DIRECT_ARRAY_POSITION, e, 1);
            v.position[2] = element_float(WL_GX_DIRECT_ARRAY_POSITION, e, 2);
        }
    } else {
        for (n = 0; n < 3 && i < count; n++) {
            memcpy(&v.position[n], &words[i++], sizeof(float));
        }
    }
    if ((s.layout.lit || s.layout.texcoords_projected) && (s.layout.indexed & (1u << WL_GX_DIRECT_ARRAY_NORMAL))) {
        // (the normal, or the normal, binormal and tangent, at one index: a lit layout's normal first,
        // then each projected coordinate's s, t, q)
        if ((e = element(WL_GX_DIRECT_ARRAY_NORMAL, INDEX_OF(WL_GX_DIRECT_ARRAY_NORMAL))) != NULL) {
            unsigned k = 0;

            if (s.layout.lit) {
                for (k = 0; k < 3u; k++) {
                    v.normal[k] = element_float(WL_GX_DIRECT_ARRAY_NORMAL, e, k);
                }
            }
            for (n = 0; n < 8; n++) {
                if (s.layout.texcoords_projected & (1u << n)) {
                    v.texcoord[n][0] = element_float(WL_GX_DIRECT_ARRAY_NORMAL, e, k);
                    v.texcoord[n][1] = element_float(WL_GX_DIRECT_ARRAY_NORMAL, e, k + 1u);
                    v.texcoord_q[n] = element_float(WL_GX_DIRECT_ARRAY_NORMAL, e, k + 2u);
                    k += 3u;
                }
            }
        }
    } else {
        unsigned projected = 0;

        if (s.layout.lit) {
            for (n = 0; n < 3 && i < count; n++) {
                memcpy(&v.normal[n], &words[i++], sizeof(float));
            }
            projected = 1u;
        }
        // (projected coordinates sent: their (s, t, q) as the normal, or normal, binormal and tangent)
        for (n = 0; n < 8 && s.layout.texcoords_projected != 0; n++) {
            if ((s.layout.texcoords_projected & (1u << n)) && i + 3u <= count) {
                memcpy(&v.texcoord[n][0], &words[i], sizeof(float));
                memcpy(&v.texcoord[n][1], &words[i + 1u], sizeof(float));
                memcpy(&v.texcoord_q[n], &words[i + 2u], sizeof(float));
                i += 3u;
                projected++;
            }
        }
        for (; s.layout.texcoords_projected != 0 && projected > 1u && projected < 3u; projected++) {
            i += 3u;
        }
    }
    for (n = 0; n < s.layout.colors && n < 2; n++) {
        if (s.layout.colors_register & (1u << n)) {
            memcpy(v.color[n], g_material[n], 4);
        } else if (s.layout.indexed & (1u << (WL_GX_DIRECT_ARRAY_COLOR0 + n))) {
            if ((e = element(WL_GX_DIRECT_ARRAY_COLOR0 + n, INDEX_OF(WL_GX_DIRECT_ARRAY_COLOR0 + n))) != NULL &&
                (g_array_words & (1u << (WL_GX_DIRECT_ARRAY_COLOR0 + n)))) {
                uint32_t word;

                memcpy(&word, e, sizeof word);
                v.color[n][0] = (uint8_t)(word >> 24);
                v.color[n][1] = (uint8_t)(word >> 16);
                v.color[n][2] = (uint8_t)(word >> 8);
                v.color[n][3] = (uint8_t)word;
            } else if (e != NULL) {
                memcpy(v.color[n], e, 4);
            }
        } else if (i < count) {
            v.color[n][0] = (uint8_t)(words[i] >> 24);
            v.color[n][1] = (uint8_t)(words[i] >> 16);
            v.color[n][2] = (uint8_t)(words[i] >> 8);
            v.color[n][3] = (uint8_t)words[i];
            i++;
        }
    }
    for (n = 0; n < 8; n++) {
        bool one = (s.layout.texcoord_s & (1u << n)) != 0;

        if (!(s.layout.texcoords & (1u << n))) {
            continue;
        }
        if (s.layout.indexed & (1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + n))) {
            if ((e = element(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, INDEX_OF(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n))) != NULL) {
                v.texcoord[n][0] = element_float(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, e, 0);
                v.texcoord[n][1] = one ? 0.0f : element_float(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, e, 1);
            }
            continue;
        }
        if (i < count) {
            memcpy(&v.texcoord[n][0], &words[i++], sizeof(float));
        }
        if (!one && i < count) {
            memcpy(&v.texcoord[n][1], &words[i++], sizeof(float));
        }
    }
    if (g_in_primitive) {
        s.indexed_vertices++;
    }
    vertex_take(&v);
}

#undef INDEX_OF

void wl_gx_direct_material(unsigned c, uint32_t rgba) {
    const uint8_t bytes[4] = {(uint8_t)(rgba >> 24), (uint8_t)(rgba >> 16), (uint8_t)(rgba >> 8), (uint8_t)rgba};

    if (c > 1u || ((g_material_known & (1u << c)) && memcmp(g_material[c], bytes, 4) == 0)) {
        return;
    }
    memcpy(g_material[c], bytes, 4);
    g_material_known |= (uint8_t)(1u << c);
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, WL_GX_FIFO_MATERIAL_BYTES);
}

void wl_gx_direct_vertices_matrix_index(const uint8_t *matrix, const uint32_t *indices, uint32_t base, uint32_t n,
                                        const uint32_t *words, uint32_t count) {
    const uint32_t nb = s.layout.texcoords_normal_sphere ? 2u : 1u;
    uint32_t v;

    if (__builtin_expect(rec.on, 0)) {
        // (dlist: into the list, as the console's loops write them: gx_direct_wii.c)
        wl_gx_list_rec_matrix_index(&rec, nb, matrix, g_desc.order, g_desc.order_count, indices, base, n, words,
                                    count);
        return;
    }

    if (g_in_primitive) {
        wl_gpu_buffer_sync(); // (as the console's)
    }
    if (g_counting) {
        // (the console's loop, gx_direct_wii.c's)
        if (g_in_primitive) {
            if (nb == 2u) {
                wl_gx_pipe_vertices_matrix2_index(g_pipe, matrix, g_order, g_order_count, indices, base, n, words,
                                                  count);
            } else {
                wl_gx_pipe_vertices_matrix_index(g_pipe, matrix, g_order, g_order_count, indices, base, n, words,
                                                 count);
            }
        }
        count_vertices_mb(n, count, true, nb);
        return;
    }
    if (g_in_primitive) {
        wl_gx_fifo_check_vertices_matrix_index(matrix, indices, base, n, words, count);
    }
    g_batch_recorded = true;
    for (v = 0; v < n; v++) {
        const uint32_t at = indices != NULL ? indices[v] - base : v;

        vertex_index_take((uint16_t)at, words, count, matrix + (size_t)at * nb);
    }
    g_batch_recorded = false;
}

void wl_gx_direct_vertices_position_index(const uint32_t *indices, uint32_t base, uint32_t first, uint32_t n,
                                          const uint32_t *const *vertices, uint32_t skip, uint32_t count) {
    uint32_t v;

    rec.failed |= rec.on; // (dlist: a list takes indexed vertices alone)

    if (g_in_primitive) {
        wl_gpu_buffer_sync(); // (as the console's, gx_direct_wii.c)
    }
    if (g_counting) {
        if (g_in_primitive) {
            WlHostPipe *pipe = g_pipe;

            for (v = 0; v < n; v++) {
                pipe->U16 = (uint16_t)(indices != NULL ? indices[first + v] - base : first + v);
                if (g_bisect.pipe32) {
                    wl_gx_pipe_words(pipe, vertices[v] + skip, count);
                } else {
                    wl_gx_pipe_words64(pipe, vertices[v] + skip, count);
                }
            }
        }
        count_vertices(n, count, true);
        return;
    }
    if (g_in_primitive) {
        wl_gx_fifo_check_vertices_position_index(indices, base, first, n, vertices, skip, count, g_bisect.pipe32);
    }
    g_batch_recorded = true;
    for (v = 0; v < n; v++) {
        wl_gx_direct_vertex_index((uint16_t)(indices != NULL ? indices[first + v] - base : first + v), vertices[v] + skip,
                                  count);
    }
    g_batch_recorded = false;
}

void wl_gx_direct_arrays_changed(void) {
    s.arrays_changed++;
    wl_gx_fifo_check_vc_invalidate();
}

static bool g_draw_sync; // (wl_gx_direct_draw_sync: the switch gxdrawsync)

void wl_gx_direct_draw_sync(bool on) {
    g_draw_sync = on;
}

// the switch gxdrawsync: the console's wait after the primitive just ended, counted, and its token into the
// model (wl_gx_sync: the host's GPU has drawn it already)
static void draw_sync(void) {
    s.stats.draw_syncs++;
    if (!wl_gx_sync()) {
        s.stats.draw_sync_timeouts++;
    }
}

// dynarms (gx_direct.h): the console's wait between primitives, as the switch gxdrawsync's after one
void wl_gx_direct_sync_now(void) {
    if (!g_in_primitive && !rec.on) {
        draw_sync();
    }
}

void wl_gx_direct_forget_lighting(bool layout) {
    wl_gx_shadow_epoch_move(); // (xi zone Z3: gx_shadow.h)
    g_lighting_known = false;
    g_material_known = 0;
    g_layout_known = g_layout_known && !layout;
}

void wl_gx_direct_forget_matrices(void) {
    wl_gx_shadow_epoch_move(); // (xi zone Z3: gx_shadow.h; a forget, as the lighting's)
    g_position_forgot = true;
    g_palette_forgot = g_normals_forgot = g_sphere_forgot = 0xFFFFu;
}

// (xi palskin, gx_direct.h) as the console's: the arrays kept for the list player's indexed loads, the vertex cache
// emptied
void wl_gx_direct_matrix_arrays(const void *pos, uint32_t pos_stride, const void *nrm, uint32_t nrm_stride) {
    if (g_in_primitive || pos == NULL || nrm == NULL || pos_stride > 255u || nrm_stride > 255u) {
        return;
    }
    g_mtx_array[0] = pos, g_mtx_stride[0] = pos_stride;
    g_mtx_array[1] = nrm, g_mtx_stride[1] = nrm_stride;
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, 12u);
    wl_gx_direct_arrays_changed();
}

void wl_gx_direct_matrices_forget(void) {
    wl_gx_direct_forget_matrices();
    g_lighting_nrm_lost = true;
}

void wl_host_gx_direct_matrix_arrays_now(const void **pos, const void **nrm) {
    *pos = g_mtx_array[0], *nrm = g_mtx_array[1];
}

void wl_gx_direct_load_counts(uint32_t *layouts, uint32_t *lightings) {
    if (layouts != NULL) {
        *layouts = s.stats.layouts;
    }
    if (lightings != NULL) {
        *lightings = g_lighting_loads;
    }
}

void wl_gx_direct_primitive_end(void) {
    if (__builtin_expect(rec.on, 0)) {
        wl_gx_list_rec_close(&rec); // (dlist)
        return;
    }
    if (!g_in_primitive) {
        return;
    }
    g_in_primitive = false;
    if (g_received != g_expected) {
        s.short_draws++;
    }
    if (g_counting) {
        return; // (no vertices made: nothing to draw)
    }
    wl_gx_fifo_check_end(g_vertices, g_received);
    if (g_hook != NULL) {
        g_hook(g_hook_user, s.prim, g_vertices, g_received);
    }
    {
        const WlHostGxRenderer *r = wl_host_gx_renderer();

        if (r != NULL && r->draw != NULL) {
            r->draw(r->user, s.prim, g_vertices, g_received);
        }
    }
    if (__builtin_expect(g_draw_sync, 0)) {
        draw_sync(); // (the switch gxdrawsync)
    }
}

void wl_gx_direct_draw(WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    uint32_t i;

    if (rec.on) {
        rec.failed = true; // (dlist: a list takes indexed vertices alone)
        return;
    }
    wl_gx_direct_primitive_begin(prim, count);
    for (i = 0; i < count; i++) {
        wl_gx_direct_vertex(&vertices[i]);
    }
    wl_gx_direct_primitive_end();
}

void wl_gx_direct_lighting(const WlGxDirectLighting *lighting) {
    // (the console's loads counted, and as there only when the lighting changed: gx_direct_wii.c; GX's own copy, s's,
    // changed only by what is sent: xi palskin's lists write its normal matrix behind the layer)
    if (g_lighting_nrm_lost && g_lighting_known) {
        const size_t at = offsetof(WlGxDirectLighting, direction);

        if (memcmp((const uint8_t *)&g_lighting + at, (const uint8_t *)lighting + at, sizeof g_lighting - at) == 0) {
            memcpy(g_lighting.normal_matrix, lighting->normal_matrix, sizeof g_lighting.normal_matrix);
            memcpy(s.lighting.normal_matrix, lighting->normal_matrix, sizeof s.lighting.normal_matrix);
            wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_NORMAL_BYTES);
            g_lighting_nrm_lost = false;
            return;
        }
    } else if (g_lighting_known && memcmp(&g_lighting, lighting, sizeof g_lighting) == 0) {
        return;
    }
    g_lighting_nrm_lost = false;
    s.lighting = *lighting;
    g_lighting = *lighting;
    g_lighting_known = true;
    g_lighting_loads++;
    wl_gx_shadow_lighting(lighting);
    g_material_known = 0; // (the Wii's lighting sets the materials white)
}

bool wl_gx_direct_lighting_normal(const WlGxDirectLighting *lighting) {
    const size_t at = offsetof(WlGxDirectLighting, direction);

    // (as the console's: the normal matrix alone loaded where the rest is what GX holds)
    if (!g_lighting_known || memcmp((const uint8_t *)&g_lighting + at, (const uint8_t *)lighting + at,
                                    sizeof g_lighting - at) != 0) {
        return false;
    }
    if (g_lighting_nrm_lost || memcmp(g_lighting.normal_matrix, lighting->normal_matrix, sizeof g_lighting.normal_matrix) != 0) {
        memcpy(g_lighting.normal_matrix, lighting->normal_matrix, sizeof g_lighting.normal_matrix);
        memcpy(s.lighting.normal_matrix, lighting->normal_matrix, sizeof s.lighting.normal_matrix);
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_NORMAL_BYTES);
        g_lighting_nrm_lost = false;
    }
    if (wl_gx_ledger_active) {
        wl_gx_ledger_host_lighting_read(true); // (the GX state ledger told, as its wrap of wl_gx_direct_lighting tells it)
    }
    return true;
}

// (xi zonegx 3) as the console's: wl_gx_direct_lighting_normal's load for a caller that knows the rest is what GX holds
bool wl_gx_direct_lighting_normal_rows(const float m[3][3]) {
    if (!g_lighting_known || g_lighting_nrm_lost) {
        return false;
    }
    if (memcmp(g_lighting.normal_matrix, m, sizeof g_lighting.normal_matrix) != 0) {
        memcpy(g_lighting.normal_matrix, m, sizeof g_lighting.normal_matrix);
        memcpy(s.lighting.normal_matrix, m, sizeof s.lighting.normal_matrix);
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_NORMAL_BYTES);
    }
    if (wl_gx_ledger_active) {
        wl_gx_ledger_host_lighting_read(true); // (the GX state ledger told, as wl_gx_direct_lighting_normal tells it)
    }
    return true;
}

// gxmat (gx_shadow.h): a matrix kept a word at a time and compared without memcmp, as gx_direct_wii.c's (the switch
// d3d8gxmatold: memcpy and memcmp)
#define MAT_KEEP(dst, src, bytes) \
    (wl_gx_shadow_gxmat_old ? (void)memcpy((dst), (src), (bytes)) : wl_gx_shadow_copy((dst), (src), (bytes)))
#define MAT_SAME(a, b, bytes) (wl_gx_shadow_gxmat_old ? memcmp((a), (b), (bytes)) == 0 : wl_gx_shadow_same((a), (b), (bytes)))

void wl_gx_direct_position_matrix(const float m[3][4]) {
    // (the console's load counted: sent unless GX holds it; GX's matrix, s's, changed only when it is sent: xi palskin's
    // lists load matrix 0 behind the layer, and a belief left after one would leave theirs in place, as on the console)
    if (g_position_forgot || (m == NULL ? !g_position_identity
                                        : g_position_identity ||
                                              !wl_gx_shadow_same(g_position_belief, m, sizeof g_position_belief))) {
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_POSITION_BYTES);
        s.position_matrix_set = m != NULL;
        if (m != NULL) {
            MAT_KEEP(s.position_matrix, m, sizeof s.position_matrix);
        }
    }
    g_position_forgot = false;
    g_position_identity = m == NULL;
    if (m != NULL) {
        MAT_KEEP(g_position_belief, m, sizeof g_position_belief);
    }
}

void wl_gx_direct_position_matrices(const float (*m)[3][4], unsigned count) {
    unsigned k;

    if (m == NULL || count == 0) {
        return;
    }
    wl_gx_direct_position_matrix(m[0]);
    for (k = 1; k < count && k < WL_GX_DIRECT_MATRICES; k++) {
        // (the console's loads counted: each where GX does not hold it)
        if ((s.palette_set & ~g_palette_forgot & (1u << k)) && wl_gx_shadow_same(s.palette[k], m[k], sizeof s.palette[k])) {
            continue;
        }
        g_palette_forgot &= (uint16_t)~(1u << k);
        MAT_KEEP(s.palette[k], m[k], sizeof s.palette[k]);
        s.palette_set |= (uint16_t)(1u << k);
        s.sphere_set &= (uint16_t)~(1u << (5u + 9u - k)); // (approxskin: a sphere matrix's rows there, if any)
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_POSITION_BYTES);
    }
}

void wl_gx_direct_normal_matrices(const float (*m)[3][3], unsigned count) {
    unsigned k;

    if (m == NULL) {
        return;
    }
    // (matrix 0's the lighting's: it becomes m[0], counted where it differs, as gx_direct_wii.c loads it)
    if (count != 0 && (g_lighting_nrm_lost || !MAT_SAME(g_lighting.normal_matrix, m[0], sizeof g_lighting.normal_matrix))) {
        MAT_KEEP(s.lighting.normal_matrix, m[0], sizeof s.lighting.normal_matrix);
        MAT_KEEP(g_lighting.normal_matrix, m[0], sizeof g_lighting.normal_matrix);
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_NORMAL_BYTES);
        g_lighting_nrm_lost = false;
    }
    for (k = 1; k < count && k < WL_GX_DIRECT_MATRICES; k++) {
        // (the console's loads counted: each where GX does not hold it)
        if ((s.normals_set & ~g_normals_forgot & (1u << k)) && MAT_SAME(s.normals[k], m[k], sizeof s.normals[k])) {
            continue;
        }
        g_normals_forgot &= (uint16_t)~(1u << k);
        MAT_KEEP(s.normals[k], m[k], sizeof s.normals[k]);
        s.normals_set |= (uint16_t)(1u << k);
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_NORMAL_BYTES);
    }
}

bool wl_gx_direct_sphere_matrices(const float (*m)[3][4], unsigned count, unsigned palette, uint8_t *rows) {
    unsigned k;

    palette = palette == 0 ? 1u : palette;
    if (m == NULL || palette > WL_GX_DIRECT_MATRICES || count > WL_GX_DIRECT_SPHERE_ROWS - palette) {
        return false;
    }
    for (k = 0; k < count; k++) {
        // (gx_direct_wii.c's rows: GX_TEXMTX4 + 3 k (42 + 3 k) for the first five, then GX_PNMTX9 downward)
        const unsigned row = k < 5u ? 42u + 3u * k : 3u * (9u - (k - 5u));

        rows[k] = (uint8_t)row;
        s.sphere_rows[k] = (uint8_t)row;
        // (the console's loads counted: each where GX does not hold it)
        if ((s.sphere_set & ~g_sphere_forgot & (1u << k)) && wl_gx_shadow_same(s.sphere[k], m[k], sizeof s.sphere[k])) {
            continue;
        }
        g_sphere_forgot &= (uint16_t)~(1u << k);
        MAT_KEEP(s.sphere[k], m[k], sizeof s.sphere[k]);
        s.sphere_set |= (uint16_t)(1u << k);
        if (k >= 5u) {
            s.palette_set &= (uint16_t)~(1u << (row / 3u)); // (the palette's position matrix there loaded again)
        }
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_POSITION_BYTES);
    }
    return true;
}

void wl_gx_direct_texgen(unsigned n, WlGxDirectTexSource source, const float m[2][4]) {
    if (n >= 8) {
        return;
    }
    // (the console's loads counted: a matrix and its generator, or the generator back to the identity)
    if (m == NULL) {
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, s.texgen[n].set ? WL_GX_FIFO_TEXGEN_BYTES : 0u);
    } else if (!s.texgen[n].set || s.texgen[n].source != (uint8_t)source ||
               !wl_gx_shadow_same(s.texgen[n].m, m, sizeof s.texgen[n].m)) {
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_TEXMTX_BYTES + WL_GX_FIFO_TEXGEN_BYTES);
    }
    s.texgen[n].set = m != NULL;
    s.sphere_set &= m != NULL && n >= 4u ? (uint16_t)~(1u << (n - 4u)) : (uint16_t)0xFFFFu; // (GX_TEXMTX4.. too)
    s.frame_set &= m != NULL ? (uint8_t)~(1u << n) : (uint8_t)0xFFu; // (spheremap: GX_TEXMTX0 + 3 n too)
    s.texgen[n].source = (uint8_t)source;
    if (m != NULL) {
        memcpy(s.texgen[n].m, m, sizeof s.texgen[n].m);
    }
}

void wl_gx_direct_sphere_frame(unsigned n, const float m[3][4]) {
    if (n >= 8 || !(s.layout.texcoords_sphere & s.layout.texcoords_projected & (1u << n))) {
        return;
    }
    // (the console's loads counted: a matrix and its generator, or the generator back to the pole's)
    if (m == NULL) {
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, (s.frame_set & (1u << n)) ? WL_GX_FIFO_TEXGEN_BYTES : 0u);
        s.frame_set &= (uint8_t)~(1u << n);
        return;
    }
    if (!(s.frame_set & (1u << n)) || !wl_gx_shadow_same(s.frame[n], m, sizeof s.frame[n])) {
        wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, WL_GX_FIFO_POSITION_BYTES + WL_GX_FIFO_TEXGEN_BYTES);
    }
    s.frame_set |= (uint8_t)(1u << n);
    s.texgen[n].set = false; // (GX_TEXMTX0 + 3 n: wl_gx_direct_texgen's for coordinate n)
    s.sphere_set &= n >= 4u ? (uint16_t)~(1u << (n - 4u)) : (uint16_t)0xFFFFu;
    MAT_KEEP(s.frame[n], m, sizeof s.frame[n]);
}

void wl_gx_direct_projection(const float m[4][4], bool orthographic) {
    float value[17];

    if (!wl_gx_shadow_gxmat_old) {
        (void)wl_gx_shadow_projection_differs(m, orthographic); // (counted: gxmat, compared where m is)
        MAT_KEEP(s.projection, m, sizeof s.projection);
        s.orthographic = orthographic;
        return;
    }
    memcpy(value, m, 16 * sizeof(float));
    value[16] = orthographic ? 1.0f : 0.0f;

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_PROJECTION, value, sizeof value); // (counted)
    memcpy(s.projection, m, sizeof s.projection);
    s.orthographic = orthographic;
}

void wl_gx_direct_viewport(float x, float y, float w, float h) {
    const float value[4] = {x, y, w, h};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_VIEWPORT, value, sizeof value); // (counted)
    s.viewport[0] = x;
    s.viewport[1] = y;
    s.viewport[2] = w;
    s.viewport[3] = h;
}

void wl_gx_direct_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const uint32_t value[4] = {x, y, w, h};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_SCISSOR, value, sizeof value); // (counted)
    s.scissor[0] = x;
    s.scissor[1] = y;
    s.scissor[2] = w;
    s.scissor[3] = h;
}

void wl_gx_direct_blend_ex(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination, WlGxLogicOp op) {
    const uint8_t value[4] = {(uint8_t)mode, (uint8_t)source, (uint8_t)destination, (uint8_t)op};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, value, sizeof value); // (counted)
    s.blend_mode = mode;
    s.blend_source = source;
    s.blend_destination = destination;
    s.logic_op = op;
}

void wl_gx_direct_blend(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination) {
    wl_gx_direct_blend_ex(mode, source, destination, WL_GX_LO_CLEAR);
}

void wl_gx_direct_zmode(bool test, WlGxCompare func, bool write) {
    const uint8_t value[3] = {test, (uint8_t)func, write};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_ZMODE, value, sizeof value); // (counted)
    s.z_test = test;
    s.z_func = func;
    s.z_write = write;
}

void wl_gx_direct_zcompare_early(bool early) {
    const uint8_t value = early;

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_ZEARLY, &value, sizeof value); // (counted)
    s.z_early = early;
}

void wl_gx_direct_alpha_compare_ex(WlGxCompare comp0, uint8_t ref0, WlGxAlphaOp op, WlGxCompare comp1, uint8_t ref1) {
    const uint8_t value[5] = {(uint8_t)comp0, ref0, (uint8_t)op, (uint8_t)comp1, ref1};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_ALPHA_COMPARE, value, sizeof value); // (counted)
    s.alpha_func = comp0;
    s.alpha_ref = ref0;
    s.alpha_two = !(op == WL_GX_AOP_AND && comp1 == WL_GX_ALWAYS);
    s.alpha_op = op;
    s.alpha_func1 = comp1;
    s.alpha_ref1 = ref1;
}

void wl_gx_direct_alpha_compare(WlGxCompare func, uint8_t ref) {
    wl_gx_direct_alpha_compare_ex(func, ref, WL_GX_AOP_AND, WL_GX_ALWAYS, 0);
}

void wl_gx_direct_dither(bool on) {
    s.dither_off = !on;
}

void wl_gx_direct_dst_alpha(bool on, uint8_t alpha) {
    s.dst_alpha_on = on;
    s.dst_alpha = alpha;
}

void wl_gx_direct_fog(const WlGxDirectFog *fog) {
    if (fog == NULL) {
        memset(&s.fog, 0, sizeof s.fog);
    } else {
        s.fog = *fog;
    }
}

void wl_gx_direct_color_update(bool color, bool alpha) {
    const uint8_t value[2] = {color, alpha};

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_COLOR_UPDATE, value, sizeof value); // (counted)
    s.color_update = color;
    s.alpha_update = alpha;
}

void wl_gx_direct_cull(WlGxCull cull) {
    const uint8_t value = (uint8_t)cull;

    (void)wl_gx_shadow_differs(WL_GX_SHADOW_CULL, &value, sizeof value); // (counted)
    s.cull = cull;
}

void wl_gx_direct_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler, const WlGxTlut *tlut) {
    uint32_t regs[WL_GX_TEXREGS];
    bool ci = tex->format == WL_GX_TEX_C4 || tex->format == WL_GX_TEX_C8, held = false;

    if (map >= 8) {
        return;
    }
    {
        // (the console's registers counted, gx_shadow.h: the wraps and filters as the Wii binds them)
        const WlGxSampler *sm = sampler != NULL ? sampler : &tex->sampler;
        bool pow2 = (tex->width & (tex->width - 1u)) == 0 && (tex->height & (tex->height - 1u)) == 0;
        uint32_t minf = sm->min_filter;

        minf = wl_gx_min_filter_legal((uint8_t)minf, tex->format, tex->mips);
        // (as the console's: gx_fallback.h)
        wl_gx_fb_n(WL_GX_FB_DIRECT_WRAP_NPOT, !pow2 && (sm->wrap_s != WL_GX_WRAP_CLAMP || sm->wrap_t != WL_GX_WRAP_CLAMP));
        wl_gx_fb_n(WL_GX_FB_MIN_FILTER_LEGAL, minf != sm->min_filter);
        wl_gx_shadow_texture_model(regs, (uintptr_t)wl_host_gx_tex_image(tex), tex->format, tex->width, tex->height,
                                   tex->mips, pow2 ? sm->wrap_s : WL_GX_WRAP_CLAMP, pow2 ? sm->wrap_t : WL_GX_WRAP_CLAMP,
                                   minf, sm->mag_filter, tex->mips > 1u ? sm->lod_bias : tex->sampler.lod_bias,
                                   tex->tlut, wl_gx_shadow_texture_region(tex->format, tex->mips, g_bisect.regions_libogc));
    }
    uint32_t logical = map;
    if (!g_bisect.maps_fixed) {
        // (the map that holds it already, else the one it goes to, as the console's: gx_shadow.h)
        const uint32_t key[WL_GX_MAP_KEY_WORDS] = {regs[WL_GX_TEXREG_MODE0], regs[WL_GX_TEXREG_MODE1],
                                                   regs[WL_GX_TEXREG_IMAGE0], regs[WL_GX_TEXREG_IMAGE3],
                                                   regs[WL_GX_TEXREG_EVEN] << 24 | (ci ? regs[WL_GX_TEXREG_TLUT] : 0xFFFFFFu)};

        map = wl_gx_shadow_map_bind(map, key, &held);
    }
    WL_TEX_TRACE(wl_tex_trace_gx_map(logical, map, held));
    s.textures[map] = tex;
    s.samplers[map] = sampler != NULL ? *sampler : tex->sampler;
    s.map_kind[map] = WL_HOST_GX_MAP_TEXTURE;
    s.map_objects[map] = *tex;
    s.map_objects[map].sampler = s.samplers[map];
    if (held) {
        wl_gx_shadow_texture_kept();
        s.stats.textures_kept++;
    } else if (wl_gx_shadow_texture(map, regs, ci ? 7u : 6u, g_bisect.tex_whole) == 0) {
        s.stats.textures_kept++;
    }
    if (tlut != NULL && (tex->format == WL_GX_TEX_C4 || tex->format == WL_GX_TEX_C8)) {
        // (a TLUT slot holds the last palette loaded into it, whichever map's object reads it; the
        // loads the Wii would send counted, gx_shadow.h)
        unsigned other;

        if (wl_gx_shadow_tlut_differs_key(tex->tlut, tlut->key, tlut->entries, (uint32_t)tlut->count * 2u, tlut->format) ||
            g_bisect.tlut_always) {
            wl_gpu_buffer_sync(); // (the load reads the entries now: as the console's, gx_direct_wii.c)
            // (the console then loads the texture's object again: man GXLoadTlut, restriction 2; counted alike)
            s.stats.tlut_reloads += g_tlut_reload_old ? 0u : 1u;
            // (the load the console sends, checked: gx_fifo_check_host.h)
            wl_gx_fifo_check_tlut(tex->tlut,
                                  (uint32_t)wl_gx_shadow_tmem_layout(g_bisect.tmem_shared, g_bisect.tmem_b, g_bisect.tmem_apart),
                                  g_tlut512, g_bisect.regions_libogc);
        }
        for (other = 0; other < 8; other++) {
            if (s.map_kind[other] == WL_HOST_GX_MAP_TEXTURE && s.map_objects[other].tlut == tex->tlut) {
                s.tluts[other] = *tlut;
                s.tlut_loaded[other] = true;
            }
        }
    }
    s.stats.textures++;
}

void wl_host_gx_direct_ramp(uint32_t map) {
    if (map < 8) {
        if (wl_gx_shadow_texture_forget(1u << map)) { // (loaded behind the shadow, as on the console)
            wl_tev_maps_follow();
        }
        s.map_kind[map] = WL_HOST_GX_MAP_RAMP;
        s.textures[map] = NULL;
    }
}

void wl_gx_direct_texture_invalidate(void) {
    const WlHostGxRenderer *r = wl_host_gx_renderer();

    s.invalidates++;
    wl_gx_shadow_texture_invalidate(); // (the console's, counted)
    wl_host_gx_note_tex_invalidate();
    if (r != NULL && r->texture_invalidate != NULL) {
        r->texture_invalidate(r->user);
    }
}

void wl_gx_direct_texture_invalidate_sync(void) {
    wl_gx_direct_texture_invalidate(); // (the host's texture pipeline has nothing to drain)
    s.stats.tex_invalidate_syncs++;
}

void wl_gx_direct_tlut_reload_old(bool old) {
    g_tlut_reload_old = old;
}

void wl_gx_direct_texbind_old(bool old) {
    wl_gx_shadow_texbind_old(old); // (texbind: the console's object compare has no host twin)
}

void wl_gx_direct_tlut_source_old(bool old) {
    (void)old; // (the host's GX reads the caller's table: gx_direct.h)
}

void wl_gx_direct_stats(WlGxDirectStats *out) {
    *out = s.stats;
    wl_gx_shadow_stats(out);
}

// ---- a renderer's own vertex formats ---------------------------------------------------------------

void wl_host_gx_direct_descriptor(const WlGxVtxDesc *desc, unsigned count) {
    if (count > WL_GX_VA_ATTRIBUTES + 1) {
        count = WL_GX_VA_ATTRIBUTES + 1;
    }
    memcpy(g_descriptor, desc, count * sizeof *desc);
    g_descriptor_count = count;
}

void wl_gx_direct_vertex_format(uint8_t format, uint32_t attribute, uint32_t count, uint32_t type, uint32_t frac) {
    (void)frac;
    if (attribute < WL_GX_VA_ATTRIBUTES) {
        g_format_bytes[format & 7u][attribute] = wl_gx_attribute_bytes(attribute, count, type);
    }
}

uint32_t wl_gx_direct_vertex_bytes(uint8_t format) {
    return wl_gx_vertex_bytes(g_descriptor, g_descriptor_count, g_format_bytes[format & 7u]);
}

bool wl_gx_direct_vertex_shape_ok(void) {
    return wl_gx_vertex_shape_ok(g_descriptor, g_descriptor_count);
}

WlGxFlushResult wl_gx_direct_flush_pending(uint8_t format) {
    bool send = g_flush_due && !g_flush_off;
    uint32_t bytes;

    wl_gpu_buffer_sync(); // (before the primitive, as the console's: gx_flush_wii.c)
    g_flush_due = false;
    if (!send) {
        return WL_GX_FLUSH_NOT_DUE;
    }
    bytes = wl_gx_direct_vertex_bytes(format) * 8u;
    if (bytes == 0) {
        return WL_GX_FLUSH_SIZE_UNKNOWN;
    }
    s.stats.flushes++;
    s.flush_bytes = bytes;
    return WL_GX_FLUSH_SENT;
}

void wl_gx_direct_begin_format(uint8_t gx_primitive, uint8_t format, uint16_t count) {
    if (count == 0) {
        return; // (as the console's: GX's command of no vertices never sent)
    }
    wl_gx_direct_flush_pending(format);
    s.format_begins++;
    s.format_primitive = gx_primitive;
    s.format = format;
    s.format_count = count;
}

uint32_t wl_gx_direct_flushes(void) {
    return s.stats.flushes;
}

// ---- dlist (wave fps11): display lists (gx_direct.h) ----------------------------------------------------------------

// (as the console's: a diagnostic that reads every primitive's own bytes; here the GX state ledger's and the FIFO
// checker's, which reads back what the Wii's writer would send)
static bool lists_refused(void) {
    return wl_gx_ledger_active || wl_host_gx_fifo_checking();
}

// the stores of the layout's vertex, as the console's (gx_direct_wii.c shape_now): the descriptor's items, a
// matrix_index layout's bytes first
static uint64_t shape_now(void) {
    const unsigned sphere = s.layout.texcoords_normal_sphere;

    if (!g_layout_known || (s.layout.matrix_index && (sphere & (sphere - 1u)) != 0)) {
        return 0;
    }
    return wl_gx_list_shape_of(s.layout.matrix_index ? (sphere != 0 ? 2u : 1u) : 0u, g_desc.order,
                               g_desc.order_count);
}

uint64_t wl_gx_direct_list_shape(void) {
    return shape_now();
}

bool wl_gx_direct_list_begin(void *memory, uint32_t capacity) {
    if (rec.on || g_in_primitive || lists_refused() || shape_now() == 0) {
        return false;
    }
    return wl_gx_list_rec_begin(&rec, memory, capacity);
}

bool wl_gx_direct_list_end(WlGxDirectList *out) {
    uint8_t *start = rec.start;
    const uint32_t primitives = rec.primitives, vertices = rec.vertices;
    const bool was = rec.on;
    uint32_t bytes;

    memset(out, 0, sizeof *out);
    if (!was) {
        return false;
    }
    bytes = wl_gx_list_rec_end(&rec);
    if (bytes == 0) {
        s.stats.lists_failed++;
        return false;
    }
    wl_gpu_buffer_commit_nosync(start, bytes); // (as the console's: counted where it pays it)
    out->data = start;
    out->bytes = bytes;
    out->primitives = primitives;
    out->vertices = vertices;
    out->shape = shape_now();
    s.stats.lists_made++;
    return true;
}

static uint32_t list_bad; // (lists GX would have read out of step: logged once)

// A list's primitives as GX reads them (GX.pdf Appendix C): GX_NOP skipped; a primitive's opcode (its kind and the
// format the direct layer draws in, WL_GX_LIST_FORMAT), its count (16 bits, big-endian), then each vertex's stores in
// the descriptor's order (WlGxDirectDescriptor: the matrix bytes, then the slots position, normal, colours,
// coordinates; an indexed slot's 16-bit index into its own attribute's array, a direct one's words), each drawn as a
// primitive sent; anything else stops it (counted, logged once)
static void list_play(const uint8_t *p, uint32_t bytes) {
    static const uint8_t slots[12] = {0, 11, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}; // (GX's order: C.2, Table C-2)
    const uint8_t *end = p + bytes;
    const unsigned nb = wl_gx_list_shape_nb(shape_now());
    uint8_t attribute[12];
    uint32_t vbytes = nb, k;
    unsigned n;

    // (each slot's attribute: a coordinate's slot is the layout's, tex_slot)
    for (n = 0; n < 12u; n++) {
        attribute[n] = (uint8_t)n;
    }
    for (n = 0; n < 8u; n++) {
        if ((s.layout.texcoords & (1u << n)) && g_desc.tex_slot[n] < 8u) {
            attribute[WL_GX_DIRECT_ARRAY_TEXCOORD0 + g_desc.tex_slot[n]] = (uint8_t)(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n);
        }
    }
    for (n = 0; n < 12u; n++) {
        vbytes += g_desc.input[n] == WL_GX_IN_INDEX16 ? 2u : g_desc.input[n] == WL_GX_IN_DIRECT ? 4u * g_desc.words[n] : 0u;
    }
    while (p < end) {
        const uint8_t op = *p++;
        WlGxDirectPrim prim = WL_GX_DIRECT_POINTS;
        uint32_t count, v;
        bool known = false;

        if (op == 0) {
            continue; // (GX_NOP)
        }
        if (op == 0x20u || op == 0x28u) {
            // (xi palskin) an indexed matrix load (GX.pdf Appendix C, Table C-1: LOAD_INDX_A, LOAD_INDX_B): 32 bits of the
            // element's index << 16 | (words - 1) << 12 | the XF address, from CP array 12 (position matrices) or 13
            // (normal matrices) as wl_gx_direct_matrix_arrays set them: a position matrix's 12 words to XF 12 k (GX_PNMTX0
            // + 3 k), a normal matrix's 9 to XF 0x400 + 9 k. GX's matrix memory takes them, behind the layer's beliefs
            const unsigned a = op == 0x28u ? 1u : 0u;
            uint32_t w, idx, words, addr, slot = 0;
            const float *src;

            if (end - p < 4 || g_mtx_array[a] == NULL) {
                if (list_bad++ == 0) {
                    WL_LOG_E("GXDIRECT", "display list: an indexed matrix load %s", end - p < 4 ? "cut short" : "with no array set");
                }
                s.stats.lists_failed++;
                return;
            }
            w = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
            p += 4;
            idx = w >> 16, words = ((w >> 12) & 15u) + 1u, addr = w & 0xFFFu;
            src = (const float *)(const void *)((const uint8_t *)g_mtx_array[a] + (size_t)idx * g_mtx_stride[a]);
            if (a == 0 && words == 12u && addr % 12u == 0 && (slot = addr / 12u) < WL_GX_DIRECT_MATRICES) {
                if (slot == 0) {
                    memcpy(s.position_matrix, src, sizeof s.position_matrix);
                    s.position_matrix_set = true;
                } else {
                    memcpy(s.palette[slot], src, sizeof s.palette[slot]);
                    s.palette_set |= (uint16_t)(1u << slot);
                }
            } else if (a == 1 && words == 9u && addr >= 0x400u && (addr - 0x400u) % 9u == 0 &&
                       (slot = (addr - 0x400u) / 9u) < WL_GX_DIRECT_MATRICES) {
                float (*dst)[3] = slot == 0 ? s.lighting.normal_matrix : s.normals[slot];

                for (k = 0; k < 9u; k++) {
                    dst[k / 3u][k % 3u] = src[k];
                }
                s.normals_set |= slot != 0 ? (uint16_t)(1u << slot) : 0u;
            } else {
                if (list_bad++ == 0) {
                    WL_LOG_E("GXDIRECT", "display list: an indexed matrix load of %u words to XF %03x, not a matrix slot's",
                             (unsigned)words, (unsigned)addr);
                }
                s.stats.lists_failed++;
                return;
            }
            s.stats.matrix_loads++;
            continue;
        }
        for (k = 0; k < sizeof wl_gx_list_opcode; k++) {
            if ((op & 0xF8u) == wl_gx_list_opcode[k]) {
                prim = (WlGxDirectPrim)k;
                known = true;
            }
        }
        count = end - p >= 2 ? (uint32_t)p[0] << 8 | p[1] : 0u;
        if (!known || (op & 7u) != WL_GX_LIST_FORMAT || count == 0 || (uint64_t)(end - p - 2) < (uint64_t)count * vbytes ||
            !vertices_room(count)) {
            if (list_bad++ == 0) {
                WL_LOG_E("GXDIRECT", "display list read out of step: opcode %02x, %u vertices of %u bytes, %u bytes left",
                         op, (unsigned)count, (unsigned)vbytes, (unsigned)(end - p));
            }
            s.stats.lists_failed++;
            return;
        }
        p += 2;
        // (a primitive's recorder, as wl_gx_direct_primitive_begin opens it: its state sent once for the call)
        g_in_primitive = true;
        g_counting = false;
        wl_gx_fifo_check_begin(s.stats.draws + 1u, count);
        g_expected = count;
        g_received = 0;
        s.prim = prim;
        s.count = count;
        s.stats.draws++;
        s.stats.vertices += count;
        primitive_checks();
        g_batch_recorded = true;
        for (v = 0; v < count; v++) {
            uint16_t at[12] = {0};
            uint32_t words[WL_GX_VA_ATTRIBUTES * 9u], w = 0;
            uint8_t mb[2] = {0, 0};

            for (k = 0; k < nb; k++) {
                mb[k] = *p++;
            }
            for (k = 0; k < 12u; k++) {
                const unsigned slot = slots[k];

                if (g_desc.input[slot] == WL_GX_IN_INDEX16) {
                    at[attribute[slot]] = (uint16_t)(p[0] << 8 | p[1]);
                    p += 2;
                } else if (g_desc.input[slot] == WL_GX_IN_DIRECT) {
                    for (n = 0; n < g_desc.words[slot] && w < sizeof words / sizeof *words; n++, p += 4) {
                        words[w++] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
                    }
                }
            }
            vertex_index_take_at(at, 0, words, w, nb != 0 ? mb : NULL);
        }
        g_batch_recorded = false;
        wl_gx_direct_primitive_end();
    }
}

bool wl_gx_direct_list_call(const WlGxDirectList *list) {
    bool flush;

    if (list == NULL || list->data == NULL || list->bytes == 0 || (list->bytes & 31u) != 0 ||
        ((uintptr_t)list->data & 31u) != 0 || rec.on || g_in_primitive || lists_refused() || list->shape == 0 ||
        list->shape != shape_now()) {
        return false;
    }
    flush = primitive_state();
    // (the FIFO's bytes, a model: the call's nine and the flush's strip, as the console's)
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 9u + (flush ? 3u + 8u * g_vertex_bytes : 0u));
    s.stats.list_calls++;
    s.stats.list_bytes += list->bytes;
    if (wl_host_gx_direct_counting()) {
        // (the console's stores: GX_CallDispList's opcode, the list's address and bytes; its primitives drawn by GX)
        WlHostPipe *pipe = g_pipe;

        pipe->U8 = 0x40u;
        pipe->U32 = (uint32_t)(uintptr_t)list->data;
        pipe->U32 = list->bytes;
        s.stats.draws += list->primitives;
        s.stats.vertices += list->vertices;
        return true;
    }
    list_play((const uint8_t *)list->data, list->bytes);
    return true;
}

// (xi zonegx 3) the console's zone call is wl_gx_direct_list_call's steps with its shape kept: here the same call
bool wl_gx_direct_list_call_zgx(const WlGxDirectList *list) {
    return wl_gx_direct_list_call(list);
}

// ---- (xi packet runtime, slice 2) a segment of runtime draws (gx_direct.h): the host has no lists; its device draws a runtime
// hit from the record's setters (the lists' model), and the exit forgets what the console's forgets ---------------------------
static uint64_t g_pkt_exits;

bool wl_gx_direct_pkt_ok(void) {
    return !rec.on && !g_in_primitive;
}

void wl_gx_direct_pkt_layout(const WlGxDirectLayout *layout) {
    wl_gx_direct_layout(layout);
}

void wl_gx_direct_pkt_exit(void) {
    wl_tev_raw_forget();
    wl_gx_invalidate_shadow();
    wl_gx_shadow_epoch_move();
    g_pkt_exits++;
}

uint64_t wl_gx_direct_pkt_exits(void) {
    return g_pkt_exits;
}

// ---- (xi W5-1) raw display lists: the console's (the host has no FIFO to read back; gx_direct.h) -----------------------
bool wl_gx_direct_raw_available(void) {
    return false;
}
void wl_gx_direct_raw_forget_all(void) {
}
uint32_t wl_gx_direct_raw_mark(void) {
    return 0;
}
unsigned wl_gx_direct_raw_compile(uint32_t from, uint32_t to, bool tfp, WlGxDirectRaw *out, uint32_t *missing, uint32_t *span) {
    (void)from, (void)to, (void)tfp;
    memset(out, 0, sizeof *out);
    if (missing != NULL) {
        *missing = 0;
    }
    if (span != NULL) {
        *span = 0;
    }
    return 6u; // (gx_raw.h's WL_GX_RAW_BAD)
}
void wl_gx_direct_raw_free(WlGxDirectRaw *raw) {
    (void)raw;
}
bool wl_gx_direct_raw_layout_ok(const WlGxDirectLayout *layout) {
    (void)layout;
    return false;
}
unsigned wl_gx_direct_raw_compile_indexed(uint32_t from, uint32_t to, bool tfp, WlGxDirectRaw *out, uint32_t *missing,
                                          uint32_t *span) {
    return wl_gx_direct_raw_compile(from, to, tfp, out, missing, span);
}
bool wl_gx_direct_raw_layout_ok_indexed(const WlGxDirectLayout *layout) {
    (void)layout;
    return false;
}
// (xi P3 step 3, gx_direct.h) the host's player models no current matrix: the belief alone, as the console's layout keeps it
bool wl_gx_direct_current_lost_get(void) {
    return g_current_lost;
}
void wl_gx_direct_current_lost_set(bool lost) {
    g_current_lost = lost;
}
// (xi P3) the coordinates' arrays due written to their slots now (the Wii's)
void wl_gx_direct_arrays_send(void) {
    if (g_tex_arrays_due != 0) {
        send_tex_arrays();
    }
}
bool wl_gx_direct_raw_state(const WlGxDirectRaw *raw, const WlGxDirectLayout *layout) {
    (void)raw, (void)layout;
    return false;
}
bool wl_gx_direct_raw_preload(const WlGxDirectRaw *raw, unsigned reg, uint32_t rgba) {
    (void)raw;
    wl_tev_preload_one(reg, rgba);
    return false;
}
uint32_t wl_gx_direct_raw_close(void) {
    return 0;
}
void wl_gx_direct_raw_end(void) {
}
void wl_gx_direct_raw_stats(WlGxDirectRawStats *out) {
    memset(out, 0, sizeof *out);
}
const struct WlGxRegs *wl_gx_direct_raw_regs(void) {
    return NULL;
}
