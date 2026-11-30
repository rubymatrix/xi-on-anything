# wl/gxsoft: a software GX for the host

Target `wl_gxsoft` (alias `xiwl::gxsoft`), header `wl/gxsoft/gxsoft.h`; host and ppc-be only. It
depends on `wl_platform` (its host backend) and `wl_codec` (GX's texture formats).

On the host, wl/platform's GX layer is a recorder: it keeps what was asked (`host/gx_host.h`,
`host/gx_direct_host.h`, `host/tev_host.h`, `host/gx_target_host.h`) and draws nothing. Attached, the
software GX is that recorder's renderer (`host/gx_renderer_host.h`): every primitive the direct layer
is handed is drawn with the state recorded for it into an EFB of GX's size; frames are shown at
`wl_gx_end_frame` (the display copy), render targets are copied out of the EFB and put back, and
`wl_gx_peek_rgba` reads its pixels. A renderer built on the direct layer (xbox/gpu's NV2A backend,
`wl_xbox_gx`) can so be looked at without a Wii: `xbox/tools/xbox_nv2a_replay.c --png-gx` draws a title's
captured frames with it, the title's host run draws every frame with it, and tests check its pixels.

```c
static void on_frame(void *user, const uint8_t *rgba, uint32_t w, uint32_t h) { /* a PNG, say */ }

WlGxSoftConfig cfg = {.frame = on_frame};
wl_gx_init();
wl_gxsoft_attach(&cfg);   // from here on, GX calls draw
...                       // the program's frames
wl_gxsoft_detach();
```

**What it is evidence of, and what not.** It draws what the program ASKED of the GX layer, at the level
of the layer's calls (layouts, TEV programs as `WlTevProgram`s, texture objects, render targets), as the
GX pipeline's arithmetic would. It never sees the bytes the Wii's layer writes into GX's FIFO, the
registers they set, the texture memory they load or the caches the hardware keeps. So a picture that
is right here proves the translation from the Xbox's state to GX's state, and nothing about how the
console's GPU takes that state. The black world of card 27 is the example: the host drew the a10 fight's
world in every frame of a deterministic run while the console drew it black.
Where the console's rules are not modelled (below), the checks that do model them are named; a fault the
console shows and the host does not points first at those rules and at `wl/platform/wii`.

## What it models

It is faithful to GX's arithmetic, not to what the program meant: a mistake in the state reaches the
picture, and the draw is flagged (`WlGxSoftDraw.issues`: a TEV program the validator refuses, still
computed; a colour channel or texture coordinate a stage reads that the layout does not send; an empty
texture map; a colour-indexed texture without its TLUT).

- **Transform.** The position through the position matrix (the identity unless
  `wl_gx_direct_position_matrix` set one; a `matrix_index` layout's vertex through the palette's matrix its index
  names, `wl_gx_direct_position_matrices`; a product with a zero or denormal factor 0 whatever the other, an
  infinity included, as card 40's console multiplies: gxxf.bin's f32_special; `WL_GXSOFT_XFMULOLD` in the
  environment: IEEE's products, as before) and the projection as GX keeps it: six numbers of the matrix
  (man GXSetProjection), orthographic (w 1) or perspective (w = -z); clipped where z' leaves [-w, 0]
  (the near and far planes) or w reaches 0; the viewport with depth 1 + z'/w. Texture coordinates
  through matrix generators (`wl_gx_direct_texgen`: from the vertex's coordinate, its position as sent,
  or another coordinate's input), a projected coordinate divided by its interpolated q at each pixel, a
  sphere map's from its direction.
- **Lighting** (the host direct layer, `gx_direct_host.c`, before gxsoft sees the vertex): a lit
  channel is the ambient plus each of its directional lights' signed or clamped dot product with the
  normal, the normal through the normal matrix and made of unit length first, as the console's transform
  unit does (GX.pdf 5.1 p34, 6.3 p44); in integers as card 40's console lights (gxxf.bin's lit_diffuse and
  lit_production): the lights' sum in 256ths of a colour's 255 cut toward 0 (Eq. 6-6's SignedInt), the
  illumination clamped, the white material times it as (m (i + (i >> 7))) >> 8 (Eq. 6-3; `WL_GX_LITOLD` in
  the environment: in floats and rounded, as before). Only what `WlGxDirectLighting` carries: no specular, no
  spot or distance attenuation.
- **Rasterizing.** Triangles, strips, fans, quads; lines and points a pixel wide. Culling by the
  winding on the screen: clockwise (y down) is GX's front face (man GXSetCullMode). As the console's
  set-up does (card 38's GX conformance run): each corner's screen position snapped down to a twelfth of a
  pixel in GX's coordinates (the viewport's 342 added), pixels covered and their depth taken at their
  centre from the plane through the snapped corners, the top-left rule on edges, attributes interpolated
  for the perspective and the depth across the screen (`WL_GXSOFT_SAMPLEOLD` in the environment: no snap,
  sampled at Dolphin's 7/12, as before).
- **Textures.** Each TEV stage's own lookup (its map at its coordinate, `wl_tev_eval_stages`), decoded
  from main memory by wl/codec (CMPR blended 5/8 : 3/8, C4/C8 through their TLUT) and kept by what
  they are (their bytes' hash, format, size, levels and palette, not their host address, so a run
  decodes the same whatever the heap's layout); the ramp (`wl_gx_ramp_bind`). Clamp, repeat and mirror
  (clamp for a size not a power of two, as the Wii backend forces), nearest and bilinear filtering with
  GX's 7-bit fractions, mipmaps by a level of detail from the coordinates' derivatives (four fractional
  bits), the sampler's bias.
- **Pixels.** The TEV program stage by stage (wl/platform's evaluator: konst, swap tables, colour
  channels, registers, bias, scale, clamps, compares; a, b and c wrapped to 8 bits as GX does), its
  output's eight low bits as the pixel engine takes them; the alpha compare (both tests and their logic:
  `wl_gx_direct_alpha_compare_ex`); the depth test (24 bits) before or after texturing, its update only with
  the test; fog (`wl_gx_direct_fog`: man GXSetFog's five functions of the eye's distance found from the depth,
  perspective or orthographic, in floats and by the pixel; not the range adjustment); blending (GX's factors,
  subtract, the sixteen logic ops of GX.pdf Table 11-3: `wl_gx_direct_blend_ex`); the destination alpha
  (`wl_gx_direct_dst_alpha`); the colour and alpha updates.
- **The EFB.** 640 by 528 pixels, RGBA6_Z24 (six bits a channel) or RGB8_Z24 (alpha reads 255) as
  `wl_gx_set_efb_alpha` chose; an RGBA6 EFB's drawn colour dithered as GXInit leaves it (GX.pdf 11.4 Equation
  11-7 with its 4x4 Bayer matrix, which card 38's console matched sample for sample; the alpha truncated;
  `wl_gx_direct_dither(false)` or `WL_GXSOFT_DITHEROLD` in the environment: truncated, as before); copies
  into textures in GX's tile order (RGBA8, RGB565, RGB5A3, I4, I8, IA4, IA8, Z24X8) with their clear; a parked back buffer put back and clear quads within the scissor; the
  display copy of the back buffer's part of the EFB.

## What it does not model (the console enforces these; check them elsewhere)

| The console's rule | What gxsoft does instead | Where the rule is checked |
|---|---|---|
| The FIFO: GX's command processor reads a vertex by the descriptor, formats and array registers alone (GX.pdf 4.1 p12-13; man GXSetVtxDesc, GXSetArray) | draws the host direct layer's decoding, attribute by attribute (an indexed coordinate n from the array set for n), so a vertex the console reads otherwise still draws right | the FIFO checker (`wl/platform/host/gx_fifo_check_host.h`): `xbox_nv2a_replay --fifo-check`, `WL_XB_FIFOCHECK` in a title's host run, `test_platform_gx_fifo_check`, and xbox/gpu's GX suites, which run with it on |
| The vertex cache: indexed attributes read through an 8 KB, 8-way cache of 32-byte lines that the processor's writes do not update until GXInvalidateVtxCache (GX.pdf 4.1 p12, 4.5.1 p25, App. E.3.2 p184) | reads the arrays' memory as it is at the draw | the FIFO checker's cache model (`host/gx_vcache_model_host.h`, the `vc_stale` count) |
| Texture memory: regions of 32K/128K/512K in two banks, a 32-bit or mipmapped texture's halves, colour-indexed textures and TLUT slots (GX.pdf 8.6.1-8.6.3 p74-76; man GXInitTexCacheRegion, GXLoadTlut) | no TMEM at all: every texture is decoded from main memory, so two maps whose regions overlap, a TLUT slot another load overwrote or a texture too big for its region all draw right | the FIFO checker's map checks (`tmem_overlaps`, the footprint and Wii-strict counts, `ci_mip_linear`, textures refused) and, on the console, `textrace` with `xbox/tools/tex_trace.py` (xbox/gpu/README.md, "Textures on the Wii's GX") |
| The texture cache: GX samples what its cache holds until GXInvalidateTexAll or a region's invalidate (GX.pdf 8.7 p83; GPG E.3.2) | approximates it only: a texture found again at the same address with the same description is taken as unchanged until the cache is emptied (an invalidate, an EFB copy, a frame's end), whatever region the console would have held it in | the FIFO checker's "memory sampled after a write without an invalidate" count |
| Dither of what is not drawn: a clear, a copy's clear, a parked picture put back (gxsoft writes them straight; the console dithers the layer's quads unless they turn it off) | the drawn pixels alone dithered (GX.pdf 11.4) | `test_platform_target_gx`'s `quads_undithered_unless_the_switch` (the layer turns dither off for its quads; switch `quadditherold`) |
| The TEV's registers: GX's state is BP register words (KSEL registers shared by konst selections and swap tables, colour registers written RA once and BG three times by the SDK's GXSetTevColor, a register read before any write holding its power-on value) (man GXSetTevColor, GXSetTevKColorSel, GXSetTevSwapModeTable; GPG 9.6 I-96, 15.3.6 I-159) | evaluates the program from the recorded `WlTevProgram`, never from register writes, so a write lost, reordered or left from an earlier program draws right | `wl_tev_validate` (the program's rules: xbox/gpu/README.md, "GX's rules for the programs made here"); the register writes themselves only on the console |
| The transform unit's precision (its normalisation and matrix arithmetic in the hardware's float), its clipper's and the setup unit's (screen positions and depth in fixed point). Card 38: its product of the position matrix is not the processor's (two LEQUAL passes over one floor, one made each way, fail over 33,335 of 45,390 samples, `cpu_over_xf`); a corner landing within a float's step of a twelfth of a pixel goes to either side of it by a rule not yet known (depth_floor's three corners and tri_depth_colour's third went below theirs, the others not); a corner beyond the guard band by 1e19 is clipped to points off its edges (guard_huge) | host floats; a clip point found from the end of its edge inside the plane (`WL_GXSOFT_CLIPOLD` in the environment: from the edge's first end, which lost a corner at x' 1e20 to cancellation) and, in the console model, put on its plane | the console's GX conformance test (below) |
| The texture unit's range: the texel coordinate space is +-64K texels and a primitive spans at most 128K of them (GX.pdf 8.3.4), a repeating map's coordinates moved toward 0 by whole repeats first (man GXSetTexCoordBias); beyond them the texture "on the entire triangle [wraps] and [moves] around" (GPG IV 3.5) | samples the coordinates as asked; the console model halves a triangle's coordinate (about 0) until its extent is within 128K texels, as card 38's `tex_extent_over` sampled (134400 texels across 128 pixels read at 525 a pixel, not 1050; one case: the rule's general form is a guess) | `WL_GXSOFT_ISSUE_TEXEL_RANGE` on the draw (the replay's issue lines); the conformance test's `tex_range_*` cases |
| Projected coordinates are not clipped: a triangle whose q is not of one sign at its corners draws "multiple aberrant sheared copies of the texture", and a small q overflows (GPG IV 3.5, "Complications when q is greater than zero") | divides s and t by the interpolated q at each pixel | `WL_GXSOFT_ISSUE_Q_SIGN`; the conformance test's `tex_q_*` cases |
| Rasterized colours: GX runs them linearly across the screen, not for the perspective, and gives a clip point across w = 0 the extrapolated colour of HW2 errata 1.2 (GC GPG HW2 Errata 1.2 IV-1: "Only color is rasterized this way"); its guard band +-2 w (GX.pdf 5.3). A corner at infinity, or whose x is NaN, is drawn as a direction: card 38's `vertex_inf` and `vertex_nan` drew the band from the two finite corners to the guard band | by default every attribute for the perspective, as the program meant; `wl_gxsoft_clip_model(WL_GXSOFT_CLIP_HARDWARE)` or `WL_GXSOFT_CLIP=hw` (`=wrap`: the out-of-range colour wrapped, not held) draws the console's colours, and its corners at infinity or NaN as the console (`WL_GXSOFT_EDGEOLD`: those, the clip points' planes and the texel extent as before). xbox_nv2a_replay draws with the console model unless `--gxsoft-float` | `WlGxSoftDraw.straddling` and `true_clipped`, the replay's `clipping:` line; xbox/gpu/nv2a_clip.h counts and cuts them |
| Fog's fixed point and its 2x2 quads, the fog range adjustment (man GXSetFog, GXSetFogRangeAdj) | floats by the pixel, no adjustment | the console's `gxconf_tev` cases `fog_*` (xbox/tests/gpu/gxconf_tev.h) |
| Indirect texturing, anti-aliasing, the display copy's vertical filter, gamma and YUV, the XFB and the video interface | not drawn | none on the host |

## How it is checked

`test_gxsoft` (`tests/gxsoft/`, host and ppc-be): pixels of each part (fill rule, culling, clipping,
projection, depth, blending, the EFB's formats, sampling and filtering, levels, TEV stages reading one
map at two coordinates, copies, quads, the display copy). `test_xbox_nv2a_pixels`
(`xbox/tests/gpu/test_xbox_nv2a_pixels.c`) runs xbox/gpu's console suite (`xbox/tests/gpu/suite_nv2a.c`) whole on
it, with the FIFO checker on, and its lighting cases (a unit normal and one that is not). Those
expectations are the arithmetic of the rules above, not the console's pictures: only a card run shows
what the console draws. The GX conformance test is that card run for GX's own arithmetic
(`xbox/tests/gpu/gxconf.h`): 41 cases drawn through xbox/gpu's GX set-up (the depth at near and far ratios,
the near and far planes, triangles across w = 0, the guard band and huge coordinates, the transform unit's
matrix, the fill rule, texture coordinate ranges, projected q, the RGBA6 dither, infinite and NaN corners),
each case's EFB window written to the SD card by `wl_gxconf.dol` and predicted here by `test_xbox_gxconf`, in
both clip models; `xbox/tools/gxconf_compare.py` says case by case where the console and this model differ.
Its pixel pipeline's part is `xbox/tests/gpu/gxconf_tev.h`: 24 cases of up to 112 slots, each slot a state
swept over a texture's 256 values against a list of others (every TEV op, bias, scale and clamp, the konst
selections, the swap tables, the registers' 11 bits between stages and into the pixel engine, the alpha
compare's tests and logic, every blend factor pair, subtract and logic op, the destination alpha, the updates,
the dither, the depth compare early and late, fog), read back whole by `wl_gxconf_tev.dol` into
sd:/gxconf/tev.bin, predicted by `test_xbox_gxconf_tev` (with the slots' labels) and compared slot by slot,
exactly, by `xbox/tools/gxconf_tev_compare.py`.
