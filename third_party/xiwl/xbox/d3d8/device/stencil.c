// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the stencil buffer, which GX has not, as far as GX's one depth buffer can give it (the model:
// xbox/gpu/nv2a_stencil.h's depth layer, read, not called). A title that marks a model's pixels so that later
// draws stay off them (the test title: its first-person weapon marks bit 0, ALWAYS and REPLACE where the depth passes; the
// world, its effects and decals test that bit EQUAL 0) is drawn with a depth layer: from the first draw that marks,
// the marking draws (and those that ask for the bit set with the depth test) are drawn in the depth range
// [0, NEAR_END], every other draw in [WORLD_START, 1], so that the world fails GX's depth test over the marked
// pixels as the NV2A's stencil test fails it. A draw that tests the bit without the depth test is drawn at one
// depth, WORLD_START, with the depth test on and no depth writes: LEQUAL where it asks for the bit clear (the
// marked layer, nearer, fails it), GREATER where it asks for it set (only the layer passes).
// Drawn as if its test passed (counted as not drawn as asked): a test of other bits or with other functions, a
// second bit's marks (xbox/gpu's depth copy for those is not made here), the bit asked set with the depth test on
// (it passes over the world too). A test of the layer's bit that reads other bits as well is drawn by the layer's
// alone (logged once). A test that fails everywhere (NEVER) draws nothing. The values: XDK 3911 D3D8Types.h D3DCMP_*,
// D3DSTENCILOP_*.
// A mark is of one bit (game-doa3c): a value of several bits written ALWAYS and REPLACE is an identity of what drew
// the pixel, not a layer (DOA3 writes 0xFE over its stage and 0 over its fighters at every draw, then tests the low
// bits for their shadows): drawn as if its test passed (counted as not drawn as asked), never in the near range,
// where it hid every draw outside it. The switch d3d8stencil2old (wl_d3d8_set_stencil2_old): any value marks, as
// before.
// A count is not kept (game-doa3d): bits a draw writes by INVERT, INCR or DECR (with or without saturation) count
// how many faces of a volume passed the depth test (DOA3's shadow volumes per bone: LEQUAL 1 of mask 3, INVERT,
// colour off, then the same volume EQUAL 1 of mask 3 with colour, its ZERO keeping a pixel from a second darkening),
// and GX has no plane to count in. A test that reads only counted bits (and not the layer's) is not drawn, nor is a
// counting draw that writes neither colour nor depth: no shadow, where drawn as if its test passed the volume's
// whole hull was darkened (dark blocks on the floor and over the fighters). Counted as not drawn as asked. The
// switch d3d8stencilcountold (wl_d3d8_set_stencilcount_old): drawn as if their tests passed, as before.
// A test of counted bits and the layer's bit together (game-ngb3: Ninja Gaiden Black writes 0 over its world and 0xFE
// of mask 3 over its characters, the layer's bit 1, counts its shadow volumes in bit 0 by INVERT, then darkens EQUAL 1
// of mask 3: the volumes' inside on the world only) reads the count as its clear value, 0: EQUAL to a count other than
// 0 passes nowhere (not drawn: no shadow, where the layer's test drew the hulls black over the world), NOTEQUAL
// everywhere, and a count asked 0 leaves the layer's bit to test. The switch d3d8stencilcount2old
// (wl_d3d8_set_stencilcount2_old): the layer's test, as before.
// A mark a later draw clears is no layer (game-ngb4): a draw that writes the layer's bit clear ALWAYS and REPLACE
// (Ninja Gaiden Black marks parts of its world bit 1, 0xFE of mask 3, and writes 0 over its characters where they pass
// the depth test) unmarks the pixels it draws nearer, which a layer drawn nearest cannot give: the marks drawn in the
// near range hid the player's character behind the ground. From that draw on the device has no layer: marks drawn as
// if their test passed, a test of the bit as if it passed (counted as not drawn as asked; a count tested with it as
// game-ngb3's above). The switch d3d8stencilclearold (wl_d3d8_set_stencilclear_old): the layer kept, as before.
#include <string.h>

#include "xbox/d3d8/device/d3d8_internal.h"

#define D3D8_STENCIL_NEAR_END (1.0f / 256.0f)
#define D3D8_STENCIL_WORLD_START (1.0f / 256.0f + 1.0f / 65536.0f)

enum { D3D8_STENCILOP_REPLACE = 0x1e01 };
// (the counting operations: XDK 3911 D3D8Types.h D3DSTENCILOP_INCRSAT, DECRSAT, INVERT, INCR, DECR)
enum {
    D3D8_STENCILOP_INCRSAT = 0x1e02,
    D3D8_STENCILOP_DECRSAT = 0x1e03,
    D3D8_STENCILOP_INVERT = 0x150a,
    D3D8_STENCILOP_INCR = 0x8507,
    D3D8_STENCILOP_DECR = 0x8508
};

static bool g_stencil2_old;     // (the switch d3d8stencil2old: wl_d3d8_set_stencil2_old)
static bool g_stencilcount_old; // (the switch d3d8stencilcountold: wl_d3d8_set_stencilcount_old)

void wl_d3d8_set_stencil2_old(bool on) {
    g_stencil2_old = on;
}

void wl_d3d8_set_stencilcount_old(bool on) {
    g_stencilcount_old = on;
}

static bool g_stencilcount2_old; // (game-ngb3: the switch d3d8stencilcount2old, wl_d3d8_set_stencilcount2_old)
void wl_d3d8_set_stencilcount2_old(bool on) {
    g_stencilcount2_old = on;
}

static bool g_stencilclear_old; // (game-ngb4: the switch d3d8stencilclearold, wl_d3d8_set_stencilclear_old)
void wl_d3d8_set_stencilclear_old(bool on) {
    g_stencilclear_old = on;
}

static bool counts(uint32_t op) {
    return op == D3D8_STENCILOP_INVERT || op == D3D8_STENCILOP_INCR || op == D3D8_STENCILOP_DECR ||
           op == D3D8_STENCILOP_INCRSAT || op == D3D8_STENCILOP_DECRSAT;
}

static void range(D3d8StencilDraw *s, float lo, float hi) {
    s->remap = true;
    s->lo = lo;
    s->hi = hi;
}

// one depth with GX's depth test `func` and no writes
static void constant(D3d8StencilDraw *s, WlGxCompare func) {
    range(s, D3D8_STENCIL_WORLD_START, D3D8_STENCIL_WORLD_START);
    s->zset = true;
    s->ztest = true;
    s->zwrite = false;
    s->zfunc = (uint8_t)func;
}

static bool plan(WlD3d8Device *dev, D3d8StencilDraw *s) {
    const uint32_t *rs = dev->rs;
    uint32_t func = rs[WL_D3D8_RS_STENCILFUNC] - D3D8_CMP_NEVER, ref = rs[WL_D3D8_RS_STENCILREF] & 0xFFu;
    uint32_t rmask = rs[WL_D3D8_RS_STENCILMASK] & 0xFFu, wmask = rs[WL_D3D8_RS_STENCILWRITEMASK] & 0xFFu;
    uint32_t pass = rs[WL_D3D8_RS_STENCILPASS], bit = dev->x.layer_bit;
    bool writes = wmask != 0 && (rs[WL_D3D8_RS_STENCILFAIL] != D3D8_STENCILOP_KEEP ||
                                 rs[WL_D3D8_RS_STENCILZFAIL] != D3D8_STENCILOP_KEEP || pass != D3D8_STENCILOP_KEEP);
    bool zon = rs[WL_D3D8_RS_ZENABLE] != D3D8_ZB_FALSE && dev->has_depth;
    uint32_t marked = ref & wmask;

    if (!g_stencilclear_old && bit != 0 && !dev->x.layer_off && func == 7u && pass == D3D8_STENCILOP_REPLACE &&
        (wmask & bit) != 0 && (ref & bit) == 0) {
        dev->x.layer_off = true; // (game-ngb4: the layer's bit cleared by a draw: no layer from now on)
        WL_LOG_I(D3D8_TAG, "the stencil's layer bit 0x%X cleared by a draw (ALWAYS, REPLACE 0x%X): no depth layer from "
                 "now on", (unsigned)bit, (unsigned)ref);
    }
    bool layered = bit != 0 && !dev->x.layer_off;

    if (!g_stencilcount_old) {
        // a count's draws (see the top): its bits noted; a test of them, and a count nothing else keeps, not drawn
        bool counting = writes && (counts(rs[WL_D3D8_RS_STENCILFAIL]) || counts(rs[WL_D3D8_RS_STENCILZFAIL]) ||
                                   counts(pass));
        uint32_t counted;

        if (counting) {
            dev->x.counted_bits |= (uint8_t)wmask;
        }
        counted = dev->x.counted_bits;
        if ((func != 7u && rmask != 0 && counted != 0 && (rmask & ~counted) == 0 && (rmask & bit) == 0) ||
            (counting && rs[WL_D3D8_RS_COLORWRITEENABLE] == 0 && (!zon || rs[WL_D3D8_RS_ZWRITEENABLE] == 0))) {
            d3d8_differs(dev, D3D8_DIF_STENCIL_COUNT, rmask << 8 | func);
            d3d8_unsupported(dev, D3D8_UNS_STENCIL, 0x10000u | rmask << 8 | func); // (counted)
            return false;
        }
        if (!g_stencilcount2_old && (func == 2u || func == 5u) && (rmask & counted) != 0 && (rmask & bit) != 0) {
            // (game-ngb3) a test of counted bits and the layer's: the count read as its clear, 0. EQUAL to a count
            // other than 0 passes nowhere, NOTEQUAL everywhere; else the layer's bit alone is tested
            if ((ref & rmask & counted) != 0) {
                d3d8_differs(dev, D3D8_DIF_STENCIL_COUNT, rmask << 8 | func);
                d3d8_unsupported(dev, D3D8_UNS_STENCIL, 0x10000u | rmask << 8 | func); // (counted)
                if (func == 2u) {
                    return false;
                }
                if (layered) {
                    range(s, D3D8_STENCIL_WORLD_START, 1.0f);
                }
                return true;
            }
            rmask &= ~counted;
        }
    }
    if (func == 7u && pass == D3D8_STENCILOP_REPLACE && marked != 0 &&
        (g_stencil2_old || (marked & (marked - 1u)) == 0)) {
        // a mark: the layer's bit learnt (the lowest it sets), the draw in the near range
        if (bit == 0 || (ref & wmask & bit) == 0) {
            if (bit != 0) {
                d3d8_unsupported(dev, D3D8_UNS_STENCIL, ref & wmask); // (a second bit's marks)
            } else {
                dev->x.layer_bit = (uint8_t)(ref & wmask & (~(ref & wmask) + 1u));
                d3d8_differs(dev, D3D8_DIF_STENCIL_LAYER, dev->x.layer_bit);
            }
        }
        if ((ref & wmask & dev->x.layer_bit) != 0) {
            if (!dev->x.layer_off) {
                range(s, 0.0f, D3D8_STENCIL_NEAR_END);
            }
            return true;
        }
    } else if ((func == 2u || func == 5u) && bit != 0 && (rmask & bit) != 0 && dev->x.layer_off) {
        d3d8_unsupported(dev, D3D8_UNS_STENCIL, func); // (game-ngb4: no layer: drawn as if the test passed)
        return true;
    } else if ((func == 2u || func == 5u) && bit != 0 && (rmask & bit) != 0) {
        // a test of the layer's bit: EQUAL or NOTEQUAL, the bit asked set or clear
        bool want_set = (func == 2u) == ((ref & bit) != 0);

        if ((rmask & ~(uint32_t)bit) != 0 || writes) {
            d3d8_differs(dev, D3D8_DIF_STENCIL_PASSED, rmask << 8 | func);
        }
        if (!want_set) {
            if (zon) {
                range(s, D3D8_STENCIL_WORLD_START, 1.0f);
            } else {
                constant(s, WL_GX_LEQUAL);
            }
        } else if (zon) {
            d3d8_unsupported(dev, D3D8_UNS_STENCIL, 0x100u | func);
            range(s, 0.0f, D3D8_STENCIL_NEAR_END);
        } else {
            constant(s, WL_GX_GREATER);
        }
        return true;
    } else if (func != 7u || writes) {
        d3d8_unsupported(dev, D3D8_UNS_STENCIL, func);
    }
    if (layered) {
        range(s, D3D8_STENCIL_WORLD_START, 1.0f);
    }
    return true;
}

bool d3d8_stencil_begin(WlD3d8Device *dev, D3d8StencilDraw *s) {
    D3d8Ext *x = &dev->x;

    memset(s, 0, sizeof s[0]);
    if (x->vp_changed) {
        // (a draw that returned early: its viewport put back unless the title has set another)
        if (memcmp(&dev->vp, &x->vp_set, sizeof dev->vp) == 0) {
            dev->vp = x->vp_saved;
        }
        x->vp_changed = false;
    }
    if (dev->rs[WL_D3D8_RS_STENCILENABLE] != 0) {
        if (dev->rs[WL_D3D8_RS_STENCILFUNC] == D3D8_CMP_NEVER) {
            return false; // (a test that fails everywhere: nothing drawn)
        }
        if (!plan(dev, s)) {
            return false; // (a count's: not drawn)
        }
    } else if (x->layer_bit != 0 && !x->layer_off) {
        range(s, D3D8_STENCIL_WORLD_START, 1.0f);
    }
    if (s->remap) {
        // (the transform unit's draws and the processor's fixed function take their depth from the viewport)
        x->vp_saved = dev->vp;
        dev->vp.min_z = s->lo + dev->vp.min_z * (s->hi - s->lo);
        dev->vp.max_z = s->lo + dev->vp.max_z * (s->hi - s->lo);
        x->vp_set = dev->vp;
        x->vp_changed = true;
    }
    return true;
}

void d3d8_stencil_depths(WlD3d8Device *dev, const D3d8StencilDraw *s, uint32_t m) {
    uint32_t i;

    if (!s->remap) {
        return;
    }
    for (i = 0; i < m; i++) {
        float d = dev->verts[i].depth;

        d = d < 0.0f ? 0.0f : d > 1.0f ? 1.0f : d;
        dev->verts[i].depth = s->lo + d * (s->hi - s->lo);
    }
}

void d3d8_stencil_raster(WlD3d8Device *dev, const D3d8StencilDraw *s) {
    D3d8Ext *x = &dev->x;

    if (x->vp_changed) {
        dev->vp = x->vp_saved;
        x->vp_changed = false;
    }
    if (s->zset) {
        wl_gx_direct_zmode(s->ztest, (WlGxCompare)s->zfunc, s->zwrite);
    }
}
