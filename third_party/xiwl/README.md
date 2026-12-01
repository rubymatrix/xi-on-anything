# wii/xiwl: the Wii platform and graphics library

The Wii build links this library directly from the repository. `wl/platform` provides memory, video,
GX render targets, threading and card I/O. `xbox/d3d8/device` implements the fixed-function Direct3D 8
paths FFXI uses on GX; `runtime/portable/gfx_gx.c` draws through it.

## Local changes

**2026-11-24: crowd colours, the instruments** (docs/wii.md, "Crowd colours: the instruments"). Diagnostics, off by
default; read by `runtime/portable/gfx_gx.c` (the steps `noplane`, `statecache`, `texverify`, `FFXI_GX_TEXVERIFY`).
- `combine.c`, `device.h`: `wl_d3d8_set_noplane(on)` and `wl_d3d8_noplane()` (new; every device's). On: a DXT3/5's alpha
  plane stage (map s + 4 into REG0's alpha) left out of the programs made, its alpha read as the colour map's own (the
  colour argument's alpha selection and `alpha_arg` too).
- `texture.c`, `device.h`, `d3d8_internal.h`: `wl_d3d8_set_texverify(on)` and `wl_d3d8_texverify_counts` (new; every
  device's). On: a cache hit with no check due, once a frame a texture, has its guest bytes hashed against its copy's
  hash and its GX copy (colour map and plane) against the copy's hash at the make (or the first verify), a difference
  logged; a twin re-key logged with both keys (16 lines at most); the copy used as before. `D3d8Texture` has four
  words and a flag more for it (`verified_frame`, `copy_bytes`, `alpha_bytes`, `copy_hash`, `copy_hashed`).
- Test: `test_xi_colourinst` (tests/wii_colourinst_test.c, in tests/xiwl_tests.json, outside this tree).

**2026-11-24: crowd colours and textures kept** (docs/wii.md, "Crowd colours and textures kept", and its "After the
review"). Both off by default; read by `runtime/portable/gfx_gx.c` (`FFXI_GX_CHARS_RESEND`, `FFXI_GX_TEXEVICT`,
`FFXI_GX_TEXOVER_KB`, `FFXI_GX_TEXOVER_FLOOR_KB`, also `FFXI_GX_STEP` names and the levers `charsresend`, `texevict`).
- `draw.c`, `device.h`: `wl_d3d8_forget_draw_state(dev, caches)` (new): the lighting's, materials' and layout's shadows
  (`wl_gx_direct_forget_lighting(true)`), the matrices' (`wl_gx_direct_forget_matrices`), the TEV's, raster setters'
  and texture maps' (`wl_gx_invalidate_shadow`), the TLUT slots' and `tev_last` forgotten, so the next draw sends its
  whole state; with `caches`, GX's texture and vertex caches emptied too (counted: `WlD3d8DrawStats.state_forgets`).
- `wl/platform/gx_direct.h`, `host/gx_direct_host.c`, `wii/gx_direct_wii.c`: `wl_gx_direct_forget_matrices` (new): the
  position matrix's, the matrix palette's, its normal matrices' and the sphere rows' shadows forgotten (the host's
  drawing keeps its matrices; only its counts of the console's loads change).
- `texture.c`, `memory.c`, `device.c`, `device.h`, `d3d8_internal.h`: `wl_d3d8_set_texevict(on, over_kb)` and
  `wl_d3d8_set_texevict_room(room, floor_kb)` (new; every device's). On: a texture drawn in this frame or the last is
  not given back for a texture copy's first ask (`tex_piece`, `D3d8Memory.keep_frames`: `evict_room`,
  `d3d8_textures_evict`, not the vertex arrays' region) nor for the reserve; every other ask as before. A copy without
  room is made in an overflow from the heap (`d3d8_mem_overflow_get`: bounded, up to `D3D8_OVER_PIECES` pieces, refused
  under the heap's floor, given back through `give_back` as any piece; a piece kept for good after a failed wait taken
  off the bound); with that refused, the arena again the way before; a make that found no room tried again after 1,
  2 ... 32 frames (`D3d8Texture.retry_streak`); the overflow's textures not drawn for two frames, all of them when off,
  and the least recently drawn past a lowered bound given back at a present (`d3d8_textures_overflow_trim`). Counted:
  `WlD3d8DrawStats.tex_overflow_made`, `tex_overflow_freed`, `WlD3d8MemoryStats.overflow_*`.
- `combine.c`: `WlD3d8DrawStats.tex_missing`, draws drawn without a texture they had set for want of room (not a
  texture refused on purpose), once a draw; always on. A zone run (Z3) of the same textures counts it too (`draw.c`,
  its own lookups: no combine).
- `gx_direct_wii.c`, `gx_direct_host.c`: `wl_gx_direct_forget_matrices` (the device's draw-state forget's) moves the
  shadow's epoch, as every forget (xi-int2, the merge with Z3).
- Test: `test_xi_crowdtex` (tests/wii_crowdtex_test.c, in tests/xiwl_tests.json, outside this tree).

**2026-11-24: the zone's run, a draw again with its world alone changed** (docs/wii.md, "The zone's run (Z3)";
written for the port, opt-in through the front end's `FFXI_GX_ZONE3=1` (with `FFXI_GX_ZONE=1` and `FFXI_GX_WORLD=1`):
nothing else calls it, so nothing the device draws changes; the counters below are new).
- **`wl_d3d8_external_again`** (`draw.c`, `device.h`): the PS2's DMA CALL of a model group's packet with only its matrix
  changed. Right after a direct external draw (begun, its list called, ended), the next direct draw whose device state
  is the same but for its world (transform 6, given to it) and perhaps its textures is begun from what that begin
  worked out: the device's steps for the draw (its world and world-view, the draw's number, the target's draw), the
  stages' textures looked up as the combine does (its watch asked: a copy made again refuses), a texture set to another
  through the combine itself (its binds; the same kept program, colours, coordinates and scales, else refused), and
  GX sent only what the world moves: the position matrix, the projection, the fog's depth planes where a rounding moved
  them (`d3d8_raster_fog`, `raster.c`), the lit channels' normal matrix with the same lights (`d3d8_ff_normal_rows`,
  `d3d8_ff_world_view`, `d3d8_ff_eye_of`, `light.c`, the arithmetic gx_lights' and d3d8_ff_begin's). A program the
  combine did not keep (the state cache off, or an entry made too often to keep: the combine's own `tev`) is not
  recorded (`program` NULL): a texture run is then refused, a run of the same textures goes ahead. Begin's transform
  unit's block is `ext_xf` and its composite `composite_world`, shared, and with `depth_of_w` and `d3d8_ff_world_view`
  (which `d3d8_ff_begin` now calls for its world-view) `noinline`: one compiled body each, so a run's numbers are begin's
  bit for bit whatever the compiler fuses.
  Armed at begin's end for a direct draw without a point light given or left out (a point light's choice is the
  draw's box's in the world's space), the stencil off and no vertex shader; refused (`WL_D3D8_Z3_*`, nothing sent)
  when any state was set to another value since (`WlD3d8Device.z3_gen`: every change `d3d8_batch_change` is told of;
  a texture's in `z3_tex`, `device.c`), another draw or frame, an immediate-mode draw pending, GX's state touched (the
  shadow's epoch, below), colour 0's range not the same where lightheadroom read it, the world's depth or eye space not
  of the same kind, an EFB copy from the target's draw. `wl_d3d8_external_sent` (what the last begin or run sent, the
  dry check's comparison), `wl_d3d8_external_disarm`, `wl_d3d8_z3_mutation` (the tests' mutations). The combine
  keeps the stages it looked up and their textures (`D3d8Combine.looked`, `textures`, `combine.c`).
- **The shadow's epoch** (`gx_shadow.c`/`.h` `wl_gx_shadow_epoch`, `wl_gx_shadow_epoch_move`): moved by every command
  counted but a primitive's and by every forget (the shadow's, the maps', the arrays', the TLUT slots', the direct
  layer's begin, its lighting's forget and `wl_gx_direct_forget_matrices` in `gx_direct_wii.c` and
  `gx_direct_host.c`): unmoved, GX's state is what it
  was but for the primitives sent. `wl_d3d8_external_end` takes it after the draw's own primitives (a texture's map
  followed by the TEV's orders at the primitive is the draw's own).
- **The normal matrix alone** (`gx_direct.h` `wl_gx_direct_lighting_normal`, `gx_direct_wii.c`, `gx_direct_host.c`):
  a light the same as GX holds but for its normal matrix loads only that matrix (an XF load of 9 words, as
  `wl_gx_direct_lighting` loads it; the lights, the channels' ambients and white materials left), its copy kept, the
  host's GX state ledger told; false (nothing sent) when anything else differs. A run uses it for the instance's normal
  matrix (the lights then not loaded again at every instance, nor the material after them).
- Colour 0's range in a run: another range runs where `d3d8_ff_known`'s first test (`d3d8_ff_half_holds`, `light.c`)
  holds for it as it held for begin's (the half from no range: the lights gx_lights made); else the same range only.
- Counters (`WlD3d8DrawStats`, at its end): `ext_again`, `ext_again_tex`, `ext_again_refused[]`, `ext_again_fog`
  (runs that sent the fog's planes), `ext_again_noted` (begins that kept a record for a run).
- After review (same day): **`wl_d3d8_external_again_enable`** (`draw.c`, `device.h`; off by default): off, begin
  keeps no record (`z3_note` skipped: begin's cost as before) and every run is refused as not armed; on, a begin that is
  not direct (gxchars' and the others') keeps none either. GX's epoch asked again after the target's draw and after
  the same textures' lookups (a lookup that forgets or writes GX refuses: begin binds), the combine's path binding
  after its own lookups as begin. **The fog GX holds** (`raster.c` `d3d8_fog_held`: `fog_apply`, the fog's only
  writer, keeps its last type and planes; `WlD3d8ExtSent.fog_type_held`, `fog_held` from `wl_d3d8_external_sent`): the
  shadow does not count the fog's sends, so the dry check compares these. `wl_d3d8_z3_mutation` is a bit each (thirteen).
- Tests: `tests/wii_gxzone3_test.c` (outside this tree; `tools/build_wii.py gxzone3-test`).

**2026-11-23: shots in bands** (docs/wii.md, "Console boot failures and their fixes", fix 5). Switch back:
`wl_d3d8_set_shot_old` (d3d8shotold, `FFXI_GX_SHOTOLD=1` in `runtime/portable/gfx_gx.c`).
- `device.c`, `device.h`, `d3d8_internal.h`: on the Wii, a kept picture is taken as bands of `D3D8_SHOT_BAND_ROWS` (16)
  rows through `wl_gx_shot_request_bands` (`WlD3d8Device.shot_band`, `shot_bands`, `shot_ready`, `shot_nomem`), not as
  one block of the whole tiled picture and an untiled copy (`frame_rgba`) that stayed allocated until the device was
  destroyed. `wl_d3d8_read_frame_rows` (new) reads any rows untiled straight into the caller's buffer
  (`d3d8_shot_rows`, built on every platform; `tile_texel` is now `d3d8_tile_texel`). `wl_d3d8_read_frame` reads all
  the rows through it. The bands are freed after the last row is read, by `wl_d3d8_keep_frames(false)` (a request not
  yet taken is withdrawn and GX waited for), and at destroy. A band that cannot be allocated is logged once, and the
  read answers `WL_ERR_NOMEM`. The host keeps its picture as before; reading it in strips reads rows of `frame_rgba`.
- Test: `test_xi_shot_strips` (tests/wii_shot_strips_test.c, in tests/xiwl_tests.json, outside this tree).

**2026-11-23: room in the arrays for the crowd** (docs/wii.md, "Room in the arrays for the crowd"; the plan's
S1). Each behaviour change has a switch back, read by `runtime/portable/gfx_gx.c` (`FFXI_GX_*`, also `FFXI_GX_STEP`
names).
- **vbcroom** (`vbcache.c`, `d3d8_internal.h`, `device.h`; `wl_d3d8_set_vbcache_entries`, `WlD3d8Device.vbc_entries`):
  the cache's entries, buckets, columns, column buckets and pending ring are allocated from the heap at its make, for
  the number set at run time (`D3D8_VBC_ENTRIES` 2,048 by default, 64 to `D3D8_VBC_ENTRIES_MAX` 8,192; 512 gives the
  tables of before). A change gives the cache up, as `wl_d3d8_set_vbcache` does. Without the memory it falls back to
  512. A new entry takes slot `live_n` (the same slot the scan from 0 found).
- **vbcdyn** (`vbcache.c` `vbc_missed`; `wl_d3d8_set_vbcdyn_old`): every asked draw its buffer's arrays do not give
  is drawn from the frame's arrays (dynarrays), not only one found written. arrayskeep's share leaves out only the
  frame's arrays of buffers found written, as before.
- **dyntrans** (`vbcache.c` `d3d8_vbcache_dyn_commit`, `d3d8_vbcache_dyn_back`; `draw.c`; `D3d8VbcArrays.dyn_defer`,
  `dyn_bytes`; `wl_d3d8_set_dyntrans_old`): a GX-lit draw's block of the frame's arrays, its words gathered into the
  FIFO (dynlit), is not written back from the data cache and is given back to the ring after the draw; one GX reads
  after all is written back and kept.
- Counters (`WlD3d8DrawStats`, at its end): `vbc_miss[]` and `dyn_why[]` by `WL_D3D8_VBCMISS_*`, `vbc_nomem_why[]` by
  `WL_D3D8_VBCNOMEM_*` (`wl_d3d8_vbc_miss_name`, `wl_d3d8_vbc_nomem_name`), `vbc_slots_now`, `vbc_stale_skips`,
  `vbc_live`, `vbc_entries`, `dyn_back`, `dyn_back_kb`, `dyn_noring`; `D3d8VbcArrays.miss`.
- After the reviews: `vbc_nomem_why[]`'s reasons below `WL_D3D8_VBCNOMEM_SUMMED` sum to `vbc_nomem` (`region`
  counted in `region_get`, `starved` for vbroomold's approxenv; `later` and `cols` past it); `vbc_slots_none`,
  `vbc_unwatched`, `vbc_replaced`, `dyn_late_commits`; the gauges after a free. The loops over every entry stop at
  the highest ever live (`n_hi`), and `d3d8_vbcache_evict`'s and `d3d8_vbcache_lend_back`'s search for an entry the
  draw reads runs only when the draw read one (`read_draw`). `dyn_free` invalidates the ring's lines before the
  `free` (dyntrans leaves given-back blocks' lines dirty). `draw.c`: `d3d8_dynlit_refuse_for_tests` (tests only).
- The FIFO checker (`wl/platform/platform.h` `wl_gpu_buffer_unready`, nothing in `wii/mem_wii.c`; `host/mem_host.c`,
  `host/gx_fifo_check_host.c`/`.h`: `wl_gx_fifo_check_unready`, `wl_gx_fifo_check_invalidated`, `WlGxFifoCheck`'s
  `arrays_unready`, `arrays_given_back`, `unready_lost`): an array read by index from memory the processor has not
  committed, and a block given back that GX read in a frame not yet retired; a commit or an invalidate clears.
- Tests: `test_d3d8_vbcroom.c` (new, written for the port, in `tests/manifest.json`; 8 cases: a crowd of 640 buffers
  a frame, half rewritten, against the fetched path's frames; a budget too small for it; dynlit's gather refused, its
  blocks written back late; every run's misses add up and the checker's new rules hold). `test_d3d8_vbcache`'s
  static mesh counts its first frame from the frame's arrays; `test_d3d8_dlist`'s list is made a frame sooner (the
  old count with vbcdynold). `test_d3d8_dynarrays`' ring cases run with dyntrans and dyntransold, and a setup puts
  the ring's settings back before every case. `test_d3d8_ffarrays`' scratch2 peak case keeps the fetch with
  vbcdynold.
**2026-11-23: side targets, the shadow target without the ping-pong** (docs/wii.md, "The shadow target without the
ping-pong"; the shadow study's recommendation, with the shadow's size, 128x128 as the PS2's, in the front end,
`runtime/portable/d3d8.c`). Each behaviour change has a switch back (`FFXI_GX_SIDEOLD=1`, STEP `sideold`).
- **Side targets** (`wl/platform/gx_target.c`, `gx_target.h`; generic, off by default): with
  `wl_gx_target_set_side(true)`, a target that comes while another target owns the EFB and fits in the columns right
  of the owner's scissor (from its width rounded up to 8, within `wl_gx_target_room`) is drawn there, the owner kept:
  neither is resolved nor reloaded at the switches between them. The side's picture is resolved (from its column:
  `resolve_at`) when the caller asks (`wl_gx_target_flush`: a draw samples it, it is read back), when another
  surface takes the EFB, and at the frame's end; the owner's too, while the draws go to the side, when asked. Not
  placed: over the back buffer, a target that cannot be resolved or is larger than the room, one of more pixels than
  the owner, the back buffer drawn this frame and its park not covering those columns (`side_refused`), or when the
  caller says no
  (`wl_gx_target_use_ex(target, false)`: a side target then leaves the side, resolved, and takes the origin). The
  back buffer's put-back (`spill_w`) covers the side's columns. `wl_gx_target_side_resolved` gives a side resolve
  made by a `_use` (whose return value stays the owner's), `wl_gx_target_origin` the side's column,
  `wl_gx_target_on_side`, `_held`, `_is_side`; `wl_gx_target_reload` draws a side target back at its column;
  `wl_gx_target_current` is the side target while the draws go there. When the back buffer takes the EFB back
  undrawn, the columns the side targets drew in are cleared to the frame's colour (`side_wipe`: one colour quad; no
  target at the origin reached them before). `WlGxTargetStats`: `sides`, `side_returns`, `side_resolves`,
  `side_refused`, `side_wipes`.
- **The device** (`xbox/d3d8/device`: `target.c`, `raster.c`, `device.c`, `d3d8_internal.h`, `d3d8_ext.h`,
  `device.h`): `wl_d3d8_set_side_targets(bool)` (every device's; off by default, FFXI's front end turns it on).
  `take_efb` asks for the side unless the draw or clear uses depth (the depth test, writes or the stencil with a depth
  surface; a clear of the depth): a target beside the owner drawn so is taken to the origin, its picture drawn back,
  and kept from the side for good (`no_side`, logged once). The viewport and scissors move by the side's column
  (`WlD3d8Device.efb_ox`: `d3d8_view_apply`, `d3d8_efb_x`); `d3d8_target_texture` and `wl_d3d8_read_back` flush a
  held target that the draws are not going into before they read it; `efb_taken` keeps the side out of the other
  targets' reload bookkeeping and draws a target back whole when it moves between the side and the origin; a resolve
  from the side's column (`resolved_side`: `side_resolved`, `flushed`, `target_of`'s reshape) counts the whole target
  as drawn over, its picture never having been at the origin (the reviews' fix: a target copied out from the side and
  taken at the origin later in the frame was drawn back over none of it); a target
  slot gives up neither the owner's nor the side's slot (`target_of`, `d3d8_targets_forget`).
  `d3d8_target_draw_clear` takes whether the clear writes depth. `WlD3d8TargetCensus`: `sides`, `no_side`.
- Tests added: `test_d3d8_side.c` (new, in `tests/manifest.json`): FFXI's shadow pass on gxsoft, sides on against
  off, byte for byte, with the resolves and reloads; the depth, read-back (compared in the first frame) and no-room
  cases; another small target taking the side, then the shadow drawn with depth at the origin; a wide target kept
  from before the world, the tile drawn over its columns. `test_platform_target`'s `side_suite` (four cases):
  placement, flushes, drops, refusals (the larger target among them), the reload's column, the wipe.

**2026-11-23: an external draw for the characters** (docs/wii.md, "Characters on GX, PS2-style (2026-11-23)"; written
for the port, opt-in through the front end's `FFXI_GX_CHARS=1`: nothing else calls it, so nothing the device draws
changes).
- **`wl_d3d8_external_begin`, `_send`, `_room`, `_record`, `_call`, `_end`, `_ext_why_name`** (`draw.c`, `device.h`):
  a fixed-function, non-pretransformed draw whose vertices are the caller's own arrays (the position, the normal and
  coordinate set 0 as the processor's words). `begin` runs `d3d8_draw`'s state half in its order (the frame and the
  current target opened, `gx_dirty`, the TEV program and the textures, the stencil, the lights by `d3d8_ff_begin` with
  no vertices and `d3d8_ff_known` with the caller's box for a point light, the transform unit's matrices and
  projection, `d3d8_ff_eye`, the raster states, `d3d8_ff_cached`'s coordinates, the layout and the arrays) and refuses
  (`WL_D3D8_EXT_*`: shape, combine, notxf, light, coords; nothing for a stencil test that fails everywhere) where the
  device would light the vertices on the processor or could not draw it from arrays; the caller then sends primitives
  of its indices (`emit_index`), or records them into its own memory as a display list (`wl_gx_direct_list_begin`)
  and calls it under a layout of the same shape. `WlD3d8External.gather`: a lit draw's vertices gathered and sent
  whole (dynlit's way, `wl_gx_direct_vertices_gather`), no list; not when its vertices send words from the register
  too (`dynlit_sources`' rule: read by index then). `wl_d3d8_external_gathered`: whether the draw begun gathers (the
  caller writes its arrays back from the processor's cache only when GX reads them). Counted:
  `WlD3d8DrawStats.ext_*`.
- Tests: `test_d3d8_external.c` (new, in `tests/manifest.json`; 7 cases): a character-like lit draw (the material's
  colours, the sun past 1, the texture and the factor twice, a lamp GX's) from a vertex buffer and from the caller's
  arrays, sent, by display list and gathered, as lists and as strips: the frames on wl/gxsoft the same byte for byte;
  the refusals (the processor's lights, a projection GX cannot hold, pretransformed vertices).

**2026-11-23: a direct external draw for the zone** (docs/wii.md, "The zone on GX, PS2-style (2026-11-23)"; written
for the port, opt-in through the front end's `FFXI_GX_ZONE=1`: nothing else calls it, so nothing the device draws
changes).
- **`WlD3d8External.direct`** (`draw.c`, `device.h`): `wl_d3d8_external_begin` for a draw of a vertex buffer's
  vertices that the caller keeps as a display list of their own (the PS2's prebuilt packet called by reference): its
  state half as for any external draw, but the layout's every item sent at each vertex (no array read by index), the
  vertex's colour 0 allowed as the draw's (unlit, or lit with it as the material: vcolit) when the caller's vertices
  have it (`has_color`; `color_lo`, `color_hi` its range for the lights at half's choice, as the arrays' `c0_lo`,
  `c0_hi`), the arrays not read by begin. Refused (`WL_D3D8_EXT_COLORS`, new, "colors") where the vertices would not
  give a colour the draw sends: colour 1, a register's word at each vertex (a list would hold it), colour 0 without
  `has_color`. `wl_d3d8_external_room_direct`, `_record_direct` (the vertices, in their order, gathered from the
  caller's arrays given there in the layout's order: the position, the normal when lit, colour 0 when the vertex's,
  each sent stage's coordinates; in the chunks `emit_index` sends) and `_send_direct` (the same sent at once);
  `wl_d3d8_external_call` calls the list under a layout of the same shape only, as any other. The indexed `_send`,
  `_room` and `_record` refuse a direct draw.
- **A list of vertices inline** (`wl/platform/gx_direct_list.c`/`.h` `wl_gx_list_rec_gather`, `gx_direct.h`;
  `wl/platform/wii/gx_direct_wii.c`, `wl/platform/host/gx_direct_host.c`): `wl_gx_direct_vertices_gather` while a list
  is being recorded writes each vertex's own words into it when the layout has no indexed attribute (and no matrix
  index), by the same loop that sends them (`wl_gx_pipe_vertices_gather`); with an indexed one it still fails the
  recording, as before. The host's list player reads direct words as it did.
- Counters (`WlD3d8DrawStats`, at its end): `ext_direct`, `ext_direct_lists`, `ext_direct_sent`.
- After the reviews (same day): **`WlGxDirectList.tag`** (`gx_direct.h`, new, the caller's own word, unread by the
  platform): a direct list is marked with its vertex's items (the normal, colour 0, the stages, the words), and
  `wl_d3d8_external_call` calls a list only under a draw begun with the same mark (0 for a draw not direct), since the
  shape packs a run of direct words by its total alone ([position normal texcoord] and [position colour texcoord
  texcoord] are both 8 words); `wl_d3d8_external_end` counts a draw (`stats.draws`, the trace's numbering) only when
  something was sent or called since begin.
- Tests: `test_d3d8_external_direct.c` (new, in `tests/manifest.json`; 10 cases): a zone-like model of FFXI's FVF
  0x152 (a colour with alpha) drawn by the device from a vertex buffer (DrawPrimitive, no indices) and from the
  caller's words, recorded once and called, or sent: unlit and blended, vcolit, the sun past 1 at half (and a wrong
  colour range, which the device refuses), the material's colour, a lamp, table fog, two stages sampling, strips:
  the frames on wl/gxsoft the same byte for byte; a list recorded under one layout not called under another; the
  refusals.

**2026-11-23: the external draw's arrays re-pointed, several primitives a list** (docs/wii.md, "Stage B: the game's mesh
draw replaced"; written for the port, opt-in through the front end's `FFXI_GX_CHARS=2`: nothing else calls them).
- **`wl_d3d8_external_arrays`** (`draw.c`, `device.h`): between the primitives of the external draw begun, its arrays
  pointed at another copy of the same vertices in the same layout (a character's mirrored half): gathered, the
  sources; read by index, GX's arrays set again (`wl_gx_direct_array_words`) and its vertex cache emptied. The draw
  remembers whether it was lit and which stages read coordinates (`g_ext.lit`, `g_ext.sent`).
- **`wl_d3d8_external_room_n`, `wl_d3d8_external_record_n`**: one display list of several primitives (a segment's
  draws), their chunks one after another (`chunks_of`, `emit_index`), as `_room` and `_record` for one.
- Tests: `test_d3d8_external.c`'s eighth case: a segment of 17 strips of two copies of a grid (the second nearer and
  aside), op by op against one begin with the arrays re-pointed: one list of all the ops called for each half, each op
  sent, each op gathered: the frames on wl/gxsoft the same byte for byte.

**2026-11-23: lighting on GX for the crowd** (docs/wii.md, "Lighting on GX for the crowd"; the vertex-colour
lighting plan's S0, S4 (pointlit), S3's exact bound and opt-in tolerance (lightbound, lhtol), S2 (matwords) and
the reviews' litbudget). Each
behaviour change has a switch back, read by `runtime/portable/gfx_gx.c` (`FFXI_GX_*`, also `FFXI_GX_STEP` names).
- **S0, the reasons** (`light.c`, `device.h`, `d3d8_ext.h`, `draw.c`; counting only): `gx_lights` and `gx_sources` say
  why the processor lights a draw (`WL_D3D8_FFWHY_*`: lights, specular, blend, the material sources by sub-reason,
  point by sub-reason, spot, negative, bright by sub-reason, the combine's colours, not GX's transform unit).
  `d3d8_ff_begin` takes that reason for the transform instead of a bool and counts each processor-lit draw and its
  vertices by reason (`WlD3d8DrawStats.ff_cpu_*`); `wl_d3d8_ff_last_why` and `wl_d3d8_ff_why_name` give the last
  draw's for a log. Also counted: GX's point lights (`pl_*`), half by the bound or the tolerance (`lh_bound_draws`,
  `lh_tol_draws`), normals Direct3D leaves unnormalised while the world-view scales (`ff_unnormal`), the material's
  draws sent as words (`mat_words`).
- **pointlit** (`light.c` `gx_lights`, `d3d8_ff_eye`; `draw.c`; `vbcache.c`; `wl_d3d8_set_pointlit_old`, also
  `set_point_tol` and `set_eye_mode`): a point light GX's (GX_AF_SPOT, the angle's 1, GX's k0..k2 Direct3D's a0..a2,
  the device's existing `WlGxDirectLighting.point`), for vcolit's and the material's colours. Its distance needs GX's
  eye space to be the camera's, so such a draw's position matrix is the world-view with z negated and its
  projection GX's own (`d3d8_ff_eye`; the projection must be a plain perspective, else the processor's), the
  normal matrix and the directions negated in z alike. Direct3D's range from the draw's box (`D3d8FfRange`: the
  arrays' entry keeps its positions' box beside colour 0's range, `c0_range`; the per-frame arrays take it from the
  guest's bytes, `dyn_p0`; the fetched from `dev->inputs`): a light the draw lies beyond left out, one it lies within
  given, one it straddles given while what it lights past the range is within the tolerance; a light's ambient
  folded into the ambient register at its range's middle within the tolerance. vcolit with a point light is exact at
  full only for a sum within 1 and otherwise at half or the processor's (`point-sum`). An ffarrays draw with a point
  light waits for the box (`pt_pending`, `half_pending` too); `d3d8_ff_known` now takes a `D3d8FfRange`. Spots stay
  the processor's.
- **lightbound** (`light.c` `lights_bound`; `wl_d3d8_set_lhbound_old`): vcolit's B the ambient plus the longest sum of
  the directional lights' colour-weighted directions over their subsets (kept for the last lights), not the sum of
  their colours; exact. `half_exact_fetched` is gone: the fetched vertices' colour range is taken and `half_exact` asked,
  the same test.
- **lhtol** (`light.c`; `wl_d3d8_set_lh_tol`, opt-in, 0): vcolit at half where colour 0 times B passes 1 by at most
  that many 255ths.
- **matwords** (`draw.c` `words_layout`, `emit_words`; `wl_d3d8_set_matwords_old`): a GX-lit draw of the material's
  colours (colour 0 the register's) fetched and sent as words by reference, not a `WlGxDirectVertex` at each index
  (`mat_words` counted once the words are made, not before a failed `d3d8_words_room`).
- **litbudget** (`light.c` `gx_lights`; `wl_d3d8_set_litbudget_old`, from the reviews): a draw with a point light
  GX's only while its errors summed are within the tolerance: the straddled range, the folded ambient, vcolit's clamp
  before the product at full (colour 0's most times B - 1; the old separate `point-sum` branch kept for the switch),
  and each lamp's colour byte's rounding times its attenuation past 1 (new reason `point-round`,
  `WL_D3D8_FFWHY_POINT_ROUND`). Any GX-lit draw whose folded ambient may be below 0 is the processor's (`negative`).
- Cost: `range_of_inputs` takes the positions' box only for a draw with a point light, and `d3d8_vbcache_dynamic`
  takes it (`dyn_p0`) only for a draw waiting for it (`pt_pending`). `c0_range` still takes it for every lit entry,
  once when the entry is made, since a lamp may light it later.
- Tests: `test_d3d8_crowdlit.c` (new, in `tests/manifest.json`; 18 cases: litbudget's rounding and negative ambient,
  the clamp at full, the ambient folded, a general camera); `test_d3d8_ffarrays`'s and `test_d3d8_dynarrays`'s
  point-light case of "the processor's lights" now sets `pointlitold` (a point light is GX's by default) and sets it
  back before a failure returns; `test_d3d8_dynarrays` also draws a lamp at the default from the frame's arrays.

**2026-11-23: render targets, the UI straight into the back buffer** (docs/wii.md, "Render targets: the UI straight
into the back buffer"; the targets design's P0, with P1 and P2 in the front end, `runtime/portable/d3d8.c`). Logging
only: nothing the device draws changes.
- **Per-target counts** (`target.c`, `d3d8_ext.h`): each target slot counts, since it was made, its draws and clears
  (`d3d8_target_draw` and `d3d8_target_draw_clear` now share a static `take_efb`, the old body of the second), its
  picture found for a texture stage (`d3d8_target_texture`), its resolves and their bytes (`resolved`), its reloads
  (`efb_taken`, when `wl_gx_target_reload` drew one) and its draws that write depth while the back buffer is parked,
  and whether and at which frame its memory was taken (`target_of`). `wl_d3d8_target_census` (`device.h`,
  `WlD3d8TargetCensus`, `WL_D3D8_TARGET_SLOTS`) gives them with each slot's surface, size and arena KB, for the
  front end's "[gx] target" lines every 2 s. A take that failed (no arena piece, or not resolvable) reads as not taken
  (`taken` is set after `target_of`'s checks); `target.c` asserts `WL_D3D8_TARGET_SLOTS` holds every slot
  (`D3D8_TARGETS`).
- Tests added: `test_d3d8_uidirect.c` (new, in `tests/manifest.json`): FFXI's frame through the menus' target against
  the menus drawn straight into the back buffer with no depth, byte for byte under point sampling, the second holding
  the world's target alone (no park, no menus' target), and a faint menus' alpha (0x08) that only the second shows;
  `test_d3d8_lazydepth`'s `a_ui_target_with_depth_at_z0_matches_one_without` (the menus' target bound without its depth
  draws the same, and parks no depth; it also checks `wl_d3d8_target_census`'s takes, KB and counts for both targets).
  `test_d3d8_lazydepth`'s arena is 8 MB (was 4) for its 640 x 480 menus' target.

**2026-11-23: textures, first steps** (docs/wii.md, "Textures, first steps"; the design's S0, S1, S2, S3 and S7a).
Each behaviour change has a switch back.
- **The census** (`texture.c`, `memory.c`; logging only): each make's KB and time (`WlD3d8DrawStats.textures_made_kb`,
  `make_us`). `wl_d3d8_texture_census` (`device.h`, `WlD3d8TexCensus`) gives the live textures by GX copy, the DXT3/5
  of one alpha value, duplicates, and the arena's KB by owner. For the owners, each arena piece has an owner byte in an
  array beside the pieces (`D3d8Arena.owners`, 2 KB, moved with them; `d3d8_mem_set_owner`; a low piece is a texture's
  and a high one scratch until its maker says otherwise: `target.c`, the park, `vbcache.c`, `fetchcache.c`, the
  TLUTs). The duplicates' keys come from the heap for the call alone. `wl_d3d8_set_texcensus` also measures each
  A8R8G8B8 made (its colours, its alpha class, and grey texels apart, `D3d8Texture.census`).
- **Lazy depth** (`target.c`, `device.c`; `wl_d3d8_set_lazydepth_old`, the switch "d3d8lazydepthold"): the device turns
  on gx_target's `wl_gx_target_set_lazy_depth`, which xiwl had but never called, and calls
  `wl_gx_target_depth_write` before a draw that writes depth into a target (`d3d8_target_draw`: a depth surface, ZENABLE
  and ZWRITEENABLE on). gx_target's clear already did so for itself. GX's state is sent again after such a copy:
  `wl_gx_target_depth_write` (`wl/platform/gx_target.c`, `.h`) now returns whether it sent one (void in xiwl).
- **One-alpha DXT3/5** (`texture.c`; `wl_d3d8_set_dxtalpha_old`, "d3d8dxtalphaold"): a DXT3/5 whose I4 alpha would be
  one value has no plane of its own: none for 0xF (`D3D8_ALPHA_NONE`), or for any other value one of the device's 16
  shared 8x8 I4 tiles (`D3D8_ALPHA_TILE`; `WlD3d8Device.alpha_tiles`, from the heap at its creation). One-level
  textures only for the tile. `wl_d3d8_clear_textures` gives every texture back, to make them again after a switch.
  With the switch the alpha is scanned only for the census (`wl_d3d8_set_texcensus`). `combine.c`: a comment on the
  alpha stage's order (GX scales a texcoord by the last stage's map: the tile relies on it).
- **The cache's size** (`d3d8_internal.h`, `texture.c`, `device.c`; `wl_d3d8_set_texcache`, 512 by default, 256 the
  way before): `D3D8_TEX_CACHE` 512 (256), `D3D8_TEX_HINTS` 1024 (512) at most; the entries in use
  (`WlD3d8Device.tex_cache_n`) and the hint buckets (`tex_hint_mask`, twice that) set at the device's making and at a
  present (`d3d8_textures_cache_size`: a smaller size gives back the entries past it). The device's struct is 157,840
  bytes on the console (90,920 before) whatever the setting. An entry taken from a texture for another is counted
  (`textures_slot_reused`).
- **The reserve** (`texture.c`, `device.c`; `wl_d3d8_set_texreserve_kb`, 256 by default, 0 the way before): at a
  present, textures the frame did not draw are given back until the largest free piece holds the reserve
  (`d3d8_textures_reserve`, `evict_room`'s `spare`; counted in `textures_reserved`). It stops after a give-back that
  did not grow the largest free piece (GX not past the frame before: the copies only retired).
- Tests added: `test_d3d8_texcensus.c`, `test_d3d8_dxtalpha.c` and `test_d3d8_lazydepth.c` (new files, in
  `tests/manifest.json`), `test_platform_target`'s `lazy_depth_parks_depth_only_for_a_target_that_writes_it`, and
  `test_d3d8_memory`'s `many_small_textures_each_made_once`, `the_cache_size_switch`,
  `the_reserve_at_a_present_spares_the_waits` and `the_reserve_stops_when_its_give_backs_free_nothing`.
  `test_d3d8_draw4` leaves `make_us` out of its compare.

**2026-11-23: the quick wins** (the audit's phase 1; docs/wii.md, "Quick wins in `wii/xiwl`"). Each has a switch back.
- **A fixed-size file** (`fs.h`, `WL_FILE_FIXED`; `fs_posix.inc`, `fs_wii.c`, the fake card's `fake_fixed`): an
  existing file read and written in place at its size, every sector straight between the card and the caller along
  its FAT map, never through libfat, so the handle is never unsynced and no read waits for a sync. For the port's
  swap file. `wl_platform_fs_unsynced`, `wl_platform_fs_fixed` (its counts), `wl_fs_fake_card_syncs` (the fake
  card's syncs and page loads).
- **A fixed-size file, read only** (2026-11-23, docs/wii.md "DAT reads and freed buffers, after the PS2"; `fs.h`,
  `WL_FILE_FIXED_READ`, `wl_platform_fs_read_sectors`, `wl_platform_fs_fd`, `wl_platform_fs_fixed_check_set`, the
  `ro_` counts of `WlPlatformFsFixed`; `fs_posix.inc`, `fs_wii.c` `fs_fixed_read_open`, the fake card's
  `fake_fixed_read_map` and `fake_fixed_read`): the port's DATs, any size, mapped at the open and read straight from
  the card at any offset into any buffer; the first opens' maps checked against libfat's bytes (8 by default). Tests:
  `test_platform_fs_write`'s suite `fs_fixed_read`. The port's switch back: `FFXI_WII_DATDIRECT=0` (never opens one).
- **libdvm's cache, a transfer through it** (`dvm_cache_wii.c`/`.h`, `wl_dvm_cache_wii_through`): to or from the disc
  under the cache, coherent with the pages it holds, none loaded (a 4 KB read costs its 8 sectors, not a 32 KB page).
  ZPL change notice in the file and in `third_party/README.md`.
- **scratch2** (`draw.c`, `memory.c`, `vbcache.c`; `wl_d3d8_set_scratch_old`, the switch "d3d8scratchold"): a
  fixed-function draw the arrays may give takes its inputs' and vertices' scratch only when it is fetched after all
  (`fetch_span`, an array's make). A present keeps a large inputs' or vertices' scratch while the draws of the
  last 120 frames needed one, and only up to twice their largest need (a peak is given back). The other scratch
  buffers are given back at each present, as before.
- **arrayskeep** (`vbcache.c`, `memory.c`, `texture.c`; `wl_d3d8_set_arrays_keep`, 30 by default, 0 the way before):
  the arrays' region and lent piece are not given back for a texture's room while they serve that share of the draws
  they could serve (dynarrays' draws left out of the share). Bounded:
  - never for a draw's scratch (`d3d8_grow` marks its asks): a fetched draw without it is not drawn at all;
  - at most 16 refused asks a 60-frame window, and in at most 2 frames in a row; past that the region goes as before
    (`vbc_keep_ended`);
  - a texture refused this way is tried again at the next frame (`retry_frame`), not kept as a failed entry until it
    changes.
  The refusal comes only after every other texture was given back, so a shortage that lasts costs two frames of
  missing textures and a flush; a burst of one or two frames costs that texture alone, and the arrays keep serving.
- **memfast linked** (`wl/platform/memfast.h`, `wl/platform/wii/memfast_wii.c`, copied unchanged from xiwl; `tools/build_wii.py`'s `XIWL` and `XIWL_LINK`): the game's memcpy, memmove, memset and memcmp are
  memfast's through `--wrap`, as xiwl's own link has them. Its tests `test_platform_memfast` and `_wrap` added to
  `tests/manifest.json` by hand.
- New counters in `WlD3d8DrawStats` (at its end): `scratch_deferred`, `scratch_kept`, `vbc_region_kept`,
  `vbc_lend_kept` (refusals that failed an ask), `vbc_keep_ended`; in `WlD3d8Stats`: `unsupported_memory` (the "not
  drawn as asked" for want of room).
- `tools/build_wii.py`: `XI_WII_MEMFASTOLD=1` also builds `memfast_wii.c` without `WL_MEMFAST_WRAP` (its `__wrap_*`
  call `__real_*`, which only a `--wrap` link has).
- Tests added: `test_platform_fs_write`'s suite `fs_fixed` (a fragmented file too), `test_platform_dvm_cache`'s
  `through_is_coherent`, `test_d3d8_ffarrays`'s `scratch2_an_array_served_draw_takes_no_scratch`,
  `scratch2_a_peak_is_given_back_once_the_frames_no_longer_need_it` and
  `arrayskeep_a_texture_flood_leaves_the_serving_arrays` (a burst and a flood, each against the old way).

## Trimmed

**2026-11-23: stage 1.5, the trim** (docs/wii.md, "Stage 1.5, trim"). What FFXI never reaches is gone: the Xbox
vertex programs, the Xbox pixel shaders, and the NV2A model the copy carried for them.

**Why none of it is reached.** `runtime/portable/gfx_gx.c` is the only caller of the device:
- It never calls `wl_d3d8_set_pixel_shader`.
- It calls `wl_d3d8_create_vertex_shader` with a declaration alone (function NULL, 0: a fixed-function shader with
  a declaration), in `decl_of`.
- A draw with a vertex or fragment program (`d->vs.prog || d->fs.prog`) is skipped before the device
  (`GFX_SKIP_NO_SHADER`: "the census saw none").
- No other code of the port calls `wl_d3d8_*`, `wl_xbox_*` or `nv2a*`.

So `WlD3d8VertexShader.program` was always NULL and `WlD3d8Device.ps_on` always false in the game. Every path behind
them was dead, and every field only those paths wrote stayed at the device's `calloc` zero. Those fields were removed
from the structures, so the compiler found every read. Each read was then a constant, and its branch went. The
linker's map confirms the result (docs/wii.md): no symbol is new but the two renamed functions below and `emit_words` (draw.c, now out of line; the rest are the compiler's own locals).

**What went:**
- **Files:**
  - `xbox/d3d8/device/program.c`, `program_light.c`, `keyed.c`, `skin_memo.c` (vertex programs: plans, GX lighting
    of a program's colours, approxskin, particles, skin4);
  - `xbox/gpu/vsh.c` and `vsh.h`, `vsh_native.h` (the vertex-program decoder and interpreter);
  - `xbox/gpu/psh.c`, `psh_bias.c`, `psh_cache.c` and their headers (register combiners to TEV);
  - every `xbox/gpu/nv2a*.c` and `.h` (the NV2A model, already emptied by `--gc-sections` but for `nv2a_fptrace.c`'s
    16 KB of data and `nv2a_fallback.c`'s bss, which `psh.c`/`vsh.c` pulled in);
  - `xbox/runtime/devices.h`.

  The `XIWL` table went from 108 files to 90 (the `xbox` archive keeps `xbox_tex.c` alone).
- **Inside the files kept:**
  - `combine.c`: `ps_combine`, its dependent lookups and the pixel shaders' translation cache;
  - `draw.c`: the programmable draw paths (the program's position plan, its arrays and skinned arrays, the matrix
    palette in pieces, `run_program`);
  - `vbcache.c`: the skinned arrays;
  - `batch.c`: the program's inputs;
  - `texture_cube.c`: the sphere maps made again in the camera's frame for a program's reflection, and the exact
    and lean sphere-map coordinates under program.c's switches;
  - `d3d8_internal.h`: the programs' structures and the device's fields for them. The device (`WlD3d8Device`)
    shrinks from 181,800 to 90,920 bytes on the Wii. It no longer allocates `WlXboxVshWork` (4,672 bytes) or the
    pixel shaders' cache (`WlXboxPshCache`, 571,976 bytes), which combine3 made with the device.
- **Public switches:** `wl_d3d8_state2_old` and the programs' `wl_d3d8_set_*_old` (`vsh`, `vsh2`, `vsh3`, `skin`,
  `skintex`, `light`, `plan`, `approxenv`, `approxskin`, `spheremap`, `particles`, `skinkeys`, `skinrest`,
  `litplan`, `rigidskin`, `skinarrays`, `planmemo`, `vtx2`, `slice`, `pv3`, `sphere2`, `skin3`, `plan3`, `skin4`,
  `words2`). `gfx_gx.c` sets none of them.

**Entry points kept as stubs.** These report "not supported" through the device's counter
(`WlD3d8Stats.unsupported`, logged once):
- `wl_d3d8_create_vertex_shader` with a function counts `D3D8_UNS_VERTEX_PROGRAM` and fails with `WL_ERR_ARG`. It
  failed the same way for a program the NV2A could not hold.
- `wl_d3d8_set_pixel_shader` with a definition counts `D3D8_UNS_PIXEL_SHADER` and takes nothing. The draws go on
  with the texture stages.

**Moved, as the fixed function used it:**
- `program.c`'s `d3d8_program_layout` is now `light.c`'s `d3d8_ff_words_layout`: the layout and the arrays' texgen
  matrices that `d3d8_ff_cached` sets.
- `program.c`'s `d3d8_program_derive` (its `d->ff` branch, its `byte01` to the bit) is now `light.c`'s
  `d3d8_ff_derive`: the arrays' normal and colour words.

**Kept as they were, though nothing sets them now** (stage 2 can take them):
- the TEV programs' key keeps its 57 words (the pixel shader's count), so the keys and their hashes, and the cache's
  sets, are what they were;
- the pixel-shader render states still live in `rs[]`;
- `WlD3d8DrawStats`' program and pixel-shader counters stay, at 0;
- `vbcache.c`'s key keeps its `skin` word (0);
- the vertex shader constants are still kept and read back (`wl_d3d8_get_vertex_shader_constant`).

Platform functions only the programs called (`wl_tev_pool_*`, `wl_tev_validate`, `wl_gx_direct_position_matrices`,
`_normal_matrices`, `_sphere_frame`, `_sphere_matrices`, `_vertices_matrix_index`, the display lists'
`matrix_index` recorders, `wl_platform_fs_exists`) stay in `wl/platform`, which keeps their host twins and tests.
They are no longer linked: `--gc-sections` drops them.

**What the game sees.** Its draws are the same: the fixed function's code is unchanged but for the dead branches
and the two moves above. Its logs change in two places:
- the 300-frame "TEV programs" line drops the pixel shaders' counts;
- the trace's "ps" field is always 0.

**Tests:**
- **Removed, with the code they tested:**
  - the vertex-program tests `test_d3d8_vsh`, `vshlist`, `lit`, `litplan`, `plan`, `plan3`, `planmemo`, `approx`,
    `approxenv`, `keyed`, `skinkeys`, `skinrest`, `rigidskin`, `skinarrays`, `skin4`, `sphere2`, `spheremap`,
    `slice`, `pv3`, `vtx2`, `words2`, `drawoh2`;
  - the shader tests `test_xbox_vsh`, `_vsh_batch`, `_psh`, `_psh_bias`, `_psh_cache`, `test_psh_oracle`;
  - `bench_d3d8_state_runs_fold`.
- **Drawn by the fixed function now** (they tested kept code through a program or a pixel shader):
  - the scenes of `d3d8_fetch_scene.h` and `d3d8_imm_scene.h`: the compressed declaration through the same clip
    space; immediate mode pre-transformed;
  - `test_d3d8_vbcache`, `dlist`, `overlap` and `drawoh3` (the rigid program's mesh through its clip space as the
    projection);
  - `test_d3d8_state`, `combine3` and `bench_d3d8_state` (the shaders as texture stages).
- **Cases dropped:**
  - `test_d3d8_device`: its program and pixel-shader cases are now checks of the two stubs;
  - `test_d3d8_wash` and `test_d3d8_tev2` keep their fixed-function case;
  - `test_d3d8_dlist` and `drawoh3` lose their skinned case;
  - `test_d3d8_draw4` keeps its case, but runs its two ways (draw4old and now) of the kept inputs in a child process
    each: the fetch cache's block is malloc'd, how many entries fit depends on its address mod 32, and under ppc-be
    the second run's block came 16 bytes off the first's once the device's own block shrank (a test of two runs in one
    heap, not of the device).
- **Results:** host 96 of 97 (`test_platform_mem_census`, as before); ppc-be the d3d8 suites 44 of 44.

## What is here

| Group | Files | In the DOL |
|---|---|---|
| The 91 archive members the game's link pulls in (83 keep code; 8 are emptied by `--gc-sections`: wl/platform's ring, io, net, net_stream, net_wii, stack, sdk_os and wl/base's hash). Before the trim: 109, 93 keeping code (memfast's since 2026-11-23), the NV2A ones emptied too | `tools/build_wii.py`'s `XIWL` table (90 files) | yes |
| Their headers (found with `gcc -M`; 87 before the trim) | wl/, xbox/ | yes |
| Test-only code: `wl/platform/host/*` (the POSIX stand-ins), `wl/gxsoft` (a software GX), `wl/codec/dsp_adpcm.c`, `wl/platform/fs_speed.c` and `heap_sites.c` | | never |
| xiwl's tests of all of this, and greatest 1.5.0 | tests/, xbox/d3d8/tests/, xbox/tests/, third_party/greatest | never |
| xiwl's notes for these parts (`wl/platform/README.md`: libdvm's cache; `xbox/d3d8/README.md`: the device and its switches, the ones behind `FFXI_GX_WL` and `FFXI_GX_STEP`; `wl/gxsoft/README.md`; `third_party/README.md`) | | |
| `tools/wl_profile.py` (reads `FFXI_WII_PROFILE`'s dumps), `tools/qemu_icount.py`, `tools/png_compare.py` | | |

`libwl_gfx.a` is left out on purpose: the game took nothing from it. Its header `wl/gfx/gfx_sqrt.h` stays,
because `d3d8_ext.h` and `texture_cube.c` inline it.

## Building

`python3 tools/build_wii.py host` builds the five archives into `build/wii/xiwl/libxiwl_<name>.a`. There is no
CMake.
- **Order:** archive and member order are specified in `tools/build_wii.py`'s `XIWL` table.
- **Flags:** see `xiwl_flags`: `-O3` on every library but base, `-DWL_MEMFAST_WRAP=1` on platform, and
  `-Wno-conversion -Wno-sign-conversion` on `dvm_cache_wii.c`.
- **`-ffile-prefix-map`:** `__FILE__` names the file by its path inside the library, wherever the tree is.
- **Link options (`XIWL_LINK`):** the same as before: `--wrap=sched_yield`, the 56 `--wrap=GX_*`,
  `-u wl_platform_wii_gqr_init`, `-u __wrap_GX_Begin`, `-u dvmDiscCacheCreate`, and
  `-lwiikeyboard -laesnd -lasnd`.
- **Port code:** the port's code that uses the library is still built with `-DXI_WII_XIWL`.

The plat-test and the resident loader don't link the library, and they keep `wii/dvm_cache_fix.c`.

## Tests

`python3 tools/build_wii.py xiwl-test [--be] [-k <name>]` builds and runs xiwl's own tests of this code:
- **Host:** the `unit` label.
- **`--be`:** the `be` label, for 32-bit big-endian PowerPC Linux, static, under qemu-ppc.

The tests run against `wl/platform/host`'s stand-ins in place of the console's backends.

`tests/manifest.json` is maintained here. For each program it lists:
- its sources, with their include directories, definitions and options (and ppc-be's, where they differ:
  `WL_EXPECT_BIG_ENDIAN`, the static `heap_host.c`);
- the library members its link took;
- its link options (the host's `--wrap=wl_gx_direct_*`);
- ctest's runs of it, with arguments and labels.

The tests kept are the ones whose subject is in the DOL:
- the platform layer's (47 programs);
- the device's (29, plus 5 benches: fixed-function, fetch, fetch3, state and immediate mode; 51 before the trim,
  "Trimmed" above);
- `test_xbox_tex` (the pixel and vertex shader tests, 6 more, went with the trim);
- base (endian, arena, hash, assert) and codec.

Left out:
- tests of xiwl code the game does not link: fpcatch, net, posix, file_replace, dircache, random,
  gx_replay, heap_overflow/wrap/sites, stop, profile_arm, input_gesture, overlay, home_menu/shell, strap_screen,
  memfast;
- `test_platform_audio_fade`: `audio_gain.c` is linked (`wl_audio_gain_request`, `_requested` and `_master` are
  in the DOL), but the test's subjects, `wl_platform_audio_fade` and `wl_platform_audio_gain`, are not;
- the NV2A tests (members emptied by GC);
- the guest-layer tests (test_d3d8_guest, xdk, conformance);
- tests that need generated vertex-program natives (`bench_d3d8_vsh`, `bench_d3d8_slice`,
  `test_xbox_vsh_native/ps/gen12/fused`, `test_xbox_nv2a_fptrace`).

The result at the import (before the trim and the quick wins' tests): the following pass counts.
- **Host:** 123 of 124. `test_platform_mem_census` was a known failure (`known_failures`).
- **ppc-be:** 124 of 124. `test_platform_log_writer`'s starved-writer case measures time, so it can fail when
  the machine is busy with other builds. It passed alone and in a quiet full run.

Not carried yet:
- tests/console's DOL (it needs wl_audio, wl_gfx and trace_wii.c);
- Console-side GX replay and vertex-cache tests are not included.

## Licences

- xiwl's code is MIT, under its own copyright: `LICENSE`, verbatim. Every file keeps its SPDX line.
- `wl/platform/wii/dvm_cache_wii.c` is libdvm's disc cache (fincs, devkitPro), modified by xiwl. It is under
  the Zope Public License 2.1; the licence text is in `wl/platform/wii/LICENSE.libdvm`, and the change notice is
  in the file's header and in `third_party/README.md`. Add a dated line there for every change made here.
- greatest (`third_party/greatest`, tests only) is ISC, with its LICENSE.
- `build_wii.py setup` writes the MIT and ZPL texts beside the DOL on the card, as `NOTICE.txt`.

## The plan

- **Stage 1.5 (done 2026-11-23, "Trimmed" above):** what FFXI never reaches removed rather than switched off. The
  vertex programs, the pixel shaders and the NV2A model went, and so did the device's NV2A includes. The DOL is
  625 KB smaller; MEM1's arena at the start is 823 KB larger. The device's heap at creation is 652 KB smaller.
- **Stage 2:** the library becomes FFXI's own:
  - textures held once inside the device;
  - the per-vertex work FFXI measures (the vbcache budget, the processor-lit cases);
  - then gfx.h in front of the device in place of its Direct3D 8 API, one state group at a time.

  Every step keeps a switch back and is checked on the console.
