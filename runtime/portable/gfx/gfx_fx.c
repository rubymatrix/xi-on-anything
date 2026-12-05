/* Scene effect settings (gfx_fx.h). */
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../cachedir.h"
#include "../gfx.h"
#include "gfx_fx.h"

#ifdef __APPLE__
#define FX_MTIME(st) (st).st_mtimespec
#elif defined(_WIN32)
/* stat on Windows (the UCRT, mingw-w64) has whole seconds and no st_mtim. */
#define FX_MTIME(st) ((struct timespec){ (st).st_mtime, 0 })
#else
#define FX_MTIME(st) (st).st_mtim
#endif

GfxFxSettings g_fxs;
/*
 * gfx.h's frame trace and frame pacing. Here because the back ends that share
 * a build (Windows) share them. Builds without this file define them in
 * their back end.
 */
int gfx_tracing;
uint32_t gfx_present_tag;
uint64_t gfx_present_at_ns;
int gfx_present_holds;
int gfx_shadow_multi;
int gfx_dump_every;
uint64_t gfx_dump_written, gfx_dump_dropped;
void (*gfx_dump_flush)(int ms);
struct gfx_shown gfx_shown[GFX_SHOWN_RING];
uint32_t gfx_shown_made;
struct gfx_trace gfx_trace;

/*
 * Every setting: its key in the file (FFXI_FX_<KEY> in the environment) and its
 * default.
 */
static const struct {
	const char *key;
	size_t at;
	float def;
} FX_SETTINGS[] = {
	{ "fx", offsetof(GfxFxSettings, fx), 1.0f },
	{ "ao", offsetof(GfxFxSettings, ao),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "radius", offsetof(GfxFxSettings, radius), 1.0f },
	{ "grade", offsetof(GfxFxSettings, grade), 1.0f },
	{ "sat", offsetof(GfxFxSettings, sat), 1.25f },
	{ "contrast", offsetof(GfxFxSettings, contrast), 0.4f },
	{ "sharpen", offsetof(GfxFxSettings, sharpen), 0.3f },
	{ "filter", offsetof(GfxFxSettings, filter), 1.0f },
	{ "aniso", offsetof(GfxFxSettings, aniso), 16.0f },
	{ "fog", offsetof(GfxFxSettings, fog),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "fog_falloff", offsetof(GfxFxSettings, fog_falloff), 0.08f },
	{ "fog_height", offsetof(GfxFxSettings, fog_height), 2.0f },
	{ "fog_max", offsetof(GfxFxSettings, fog_max), 0.5f },
	{ "fog_sun", offsetof(GfxFxSettings, fog_sun), 0.5f },
	{ "fog_g", offsetof(GfxFxSettings, fog_g), 0.6f },
	{ "bloom", offsetof(GfxFxSettings, bloom),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "threshold", offsetof(GfxFxSettings, threshold), 0.75f },
	{ "rays", offsetof(GfxFxSettings, rays),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "rays_decay", offsetof(GfxFxSettings, rays_decay), 0.965f },
	{ "rays_length", offsetof(GfxFxSettings, rays_length), 0.85f },
	{ "light", offsetof(GfxFxSettings, light),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "shadow", offsetof(GfxFxSettings, shadow),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "shadow_length", offsetof(GfxFxSettings, shadow_length), 0.6f },
	{ "sun", offsetof(GfxFxSettings, sun),
	  0.0f }, /* (the older effects: off, FX_FIXED) */
	{ "sun_distance", offsetof(GfxFxSettings, sun_distance), 100.0f },
	{ "sun_soft", offsetof(GfxFxSettings, sun_soft), 0.0f },
	{ "sun_face", offsetof(GfxFxSettings, sun_face), 0.0f },
	/*
	 * Ignore casters closer to the surface than this. A character's clothes
	 * (collar, sleeves, hood) are shells a few centimeters over its body.
	 * At 0 they shaded it in blocks, cut along its polygons where the face
	 * turned from the sun. The feet still shadow the ground.
	 */
	{ "sun_min", offsetof(GfxFxSettings, sun_min), 0.15f },
	{ "sun_direct", offsetof(GfxFxSettings, sun_direct), 0.5f },
	/*
	 * Who casts: 0 everything, 1 characters only (the zone's baked lighting
	 * has its own shadows), 2 the zone only (characters keep the game's
	 * blob shadows).
	 */
	{ "sun_casters", offsetof(GfxFxSettings, sun_casters), 0.0f },
	/*
	 * Keep long shadows at dawn and dusk, fading only in the sun's last
	 * three degrees (0: from fifteen).
	 */
	{ "sun_dusk", offsetof(GfxFxSettings, sun_dusk), 1.0f },
	/*
	 * Not an effect: the game's own character shadows (d3d8.c
	 * game_shadow_hidden; Config > Shadows held at Off by host/modern.c
	 * game_shadows_follow). 0 off while sun shadows are on, 1 always, 2
	 * never.
	 */
	{ "gameshadows", offsetof(GfxFxSettings, gameshadows), 0.0f },
	/*
	 * How much sun shadow stays indoors (a Mog House via gfx_set_moghouse,
	 * or a zone with no sky via GfxScene.indoors), 0 none to 1 all. The key
	 * keeps its old name for existing fx.txt files.
	 */
	{ "moghouse", offsetof(GfxFxSettings, moghouse), 0.0f },
	/*
	 * How far around the camera to ask the game to draw the zone out of
	 * view, so what stands behind the camera casts (gfx_sun_prime). Done
	 * once after zone-in and again as the camera moves. The far map reaches
	 * about 170 units and takes casters 96 beyond its sides. 0 never.
	 */
	{ "sun_prime", offsetof(GfxFxSettings, sun_prime), 300.0f },
	/* near map's reach past the player */
	{ "sun_near", offsetof(GfxFxSettings, sun_near), 10.0f },
	/*
	 * Near map texels across, 512 to 8192 (64 MB at 4096, 256 MB at 8192).
	 * 0 and 1 are the old switch between 4096 and 8192 (sun_near_size).
	 */
	{ "sun_detail", offsetof(GfxFxSettings, sun_detail), 4096.0f },
	/*
	 * AO taps per frame: 0 low (6), 1 medium (10), 2 high (16). The
	 * temporal pass gathers them over frames.
	 */
	{ "ao_quality", offsetof(GfxFxSettings, ao_quality), 1.0f },
	{ "temporal", offsetof(GfxFxSettings, temporal), 0.85f },
	{ "debug", offsetof(GfxFxSettings, debug), 0.0f },
	/*
	 * Not effects: the host's draw distances (host64 --draw-distance), live
	 * for tuning. 0 leaves them alone.
	 */
	{ "draw", offsetof(GfxFxSettings, draw), 0.0f },
	{ "draw_entities", offsetof(GfxFxSettings, draw_entities), 0.0f },
	/* not an effect: frame-rate overlay shown (1) or hidden (0) */
	{ "fps", offsetof(GfxFxSettings, fps), 1.0f },
	/*
	 * The game's water (WATER_MSL in gfx_msl.c): on (1) or as the game drew
	 * it (0); how far ripples bend what is behind (a fraction of the
	 * height); depth in world units where the game's color takes over; edge
	 * fade depth; foam amount and depth; ripple tilt and count per unit;
	 * sky reflection; sun highlight.
	 */
	{ "water", offsetof(GfxFxSettings, water), 1.0f },
	{ "water_refract", offsetof(GfxFxSettings, water_refract), 0.015f },
	{ "water_clarity", offsetof(GfxFxSettings, water_clarity), 3.0f },
	{ "water_soft", offsetof(GfxFxSettings, water_soft), 0.15f },
	{ "water_foam", offsetof(GfxFxSettings, water_foam), 0.6f },
	{ "water_foam_width", offsetof(GfxFxSettings, water_foam_width), 0.8f },
	{ "water_ripple", offsetof(GfxFxSettings, water_ripple), 0.25f },
	{ "water_scale", offsetof(GfxFxSettings, water_scale), 0.6f },
	{ "water_reflect", offsetof(GfxFxSettings, water_reflect), 0.6f },
	{ "water_spec", offsetof(GfxFxSettings, water_spec), 2.0f },
	/*
	 * Not an effect: the host's level of detail (host64 --lod). 1 near
	 * models at every distance, 2 as the game picks, 0 as the command line
	 * says.
	 */
	{ "lod", offsetof(GfxFxSettings, lod), 0.0f },
	/*
	 * Not an effect: anti-aliasing of the finished scene, 0 none, 1 FXAA
	 * (scene_aa; Metal, Direct3D 12, Vulkan). Works with or without the
	 * effects. Metal with MetalFX takes temporal AA instead by default
	 * (upscale 2, gfx_fx_default).
	 */
	{ "aa", offsetof(GfxFxSettings, aa), 1.0f },
	/*
	 * Sun bounce light: strength (0 none), how far a lit surface throws it,
	 * and how far from the camera it is gathered (the gather map's extent).
	 * Off unless asked for (Config > Modern > Bounce Light).
	 */
	{ "gi", offsetof(GfxFxSettings, gi), 0.0f },
	{ "gi_radius", offsetof(GfxFxSettings, gi_radius), 6.0f },
	{ "gi_distance", offsetof(GfxFxSettings, gi_distance), 48.0f },
	/*
	 * Ray tracing: bounce light and AO traced through the frame's casters
	 * (rt_capture) where the GPU can. Off unless asked for.
	 */
	{ "rt", offsetof(GfxFxSettings, rt), 0.0f },
	/*
	 * Contact shadow steps along the sun per frame, 1 to 16. Offset each
	 * frame like the AO taps and gathered by the same temporal pass. 0
	 * follows ao_quality: 8 low, 12 medium, 16 high. 16 every frame was
	 * nearly a quarter of the effects' cost on a ROG Ally.
	 */
	{ "contact_steps", offsetof(GfxFxSettings, contact_steps), 0.0f },
	/*
	 * Not an effect: the scene renderer (host/scene.c) draws the zone from
	 * the game's data instead of the game's draws. 0 off (the game's
	 * draws), 1 lit per vertex as the game lights it, 2 lit per pixel.
	 * Defaults to 1 on desktop back ends with gfx_world_supported()
	 * (fx_config). Works with or without the effects.
	 */
	{ "scene", offsetof(GfxFxSettings, scene), 0.0f },
	/*
	 * Scene renderer sun and moon shadows (host/scene.c, gfx_shadow_begin).
	 * 0 off, else how much of the light a shadow removes (1 all). When on,
	 * the game's own character shadows step aside. Then: map size in
	 * texels, reach from the camera in world units (four cascades out to
	 * it), and the light's step in degrees. The sun direction holds until
	 * it turns this far, then all four cascades redraw.
	 */
	{ "scene_shadows", offsetof(GfxFxSettings, scene_shadows), 0.0f },
	{ "scene_shadow_size", offsetof(GfxFxSettings, scene_shadow_size),
	  2048.0f },
	{ "scene_shadow_far", offsetof(GfxFxSettings, scene_shadow_far),
	  160.0f },
	{ "scene_shadow_step", offsetof(GfxFxSettings, scene_shadow_step),
	  0.25f },
	/*
	 * Cascades, 1 to 4. Fewer end the shadows nearer: 3 at 0.45 of
	 * scene_shadow_far, 2 at 0.18, 1 at 0.06. The last fades out.
	 */
	{ "scene_shadow_cascades",
	  offsetof(GfxFxSettings, scene_shadow_cascades), 4.0f },
	/*
	 * The shadows' light never falls lower than scene_shadow_low degrees
	 * over the horizon. It keeps its bearing, so dawn and dusk shadows stay
	 * long but don't drown the ground. scene_shadow_tilt turns it that many
	 * degrees south, as a sun at a latitude: the game's sun and moon run
	 * exactly east to west, so north and south walls stood edge-on to them
	 * and flickered. 0 for either: as the game has it.
	 */
	{ "scene_shadow_low", offsetof(GfxFxSettings, scene_shadow_low),
	  17.0f },
	{ "scene_shadow_tilt", offsetof(GfxFxSettings, scene_shadow_tilt),
	  15.0f },
	/*
	 * 1: the zone shows only the shadow, tinted by cascade (red, green,
	 * blue, yellow from the camera out)
	 */
	{ "scene_shadow_debug", offsetof(GfxFxSettings, scene_shadow_debug),
	  0.0f },
	/*
	 * Characters' first shadow layer fitted around nearby characters (1),
	 * or cascade 0's square (0).
	 */
	{ "scene_shadow_fit", offsetof(GfxFxSettings, scene_shadow_fit), 1.0f },
	/* that layer's texels across (256 to 4096) */
	{ "scene_shadow_fit_size",
	  offsetof(GfxFxSettings, scene_shadow_fit_size), 1024.0f },
	/*
	 * Fit the layer around characters within this many units of the camera.
	 * The camera sits about six units behind the player.
	 */
	{ "scene_shadow_fit_reach",
	  offsetof(GfxFxSettings, scene_shadow_fit_reach), 8.0f },
	/*
	 * Environment-mapped character meshes (shiny armor), drawn by the game,
	 * cast in the scene renderer's shadows.
	 */
	{ "scene_shadow_envmap", offsetof(GfxFxSettings, scene_shadow_envmap),
	  1.0f },
	/* how far from the camera characters cast (units) */
	{ "scene_shadow_char_far",
	  offsetof(GfxFxSettings, scene_shadow_char_far), 1000.0f },
	/*
	 * Post bloom (gfx_metal.m post_bloom), with or without the effects and
	 * scene renderer. Strength, 0 off (1 is the tuned look). What glows:
	 * the world's additive draws (lamps, spell effects, not the sky's own
	 * layers) and sky brighter than the threshold (soft knee, for the sun).
	 * Then the spread.
	 */
	{ "post_bloom", offsetof(GfxFxSettings, post_bloom), 0.0f },
	{ "bloom_threshold", offsetof(GfxFxSettings, bloom_threshold), 0.95f },
	{ "bloom_knee", offsetof(GfxFxSettings, bloom_knee), 0.05f },
	/*
	 * Emissive weights past 1 in the bloom's float chain: the world's
	 * additive draws (spells, abilities, weather particles, lamp and torch
	 * glows; one effect system, not told apart), and the sun, moon and
	 * bright sky.
	 */
	{ "bloom_emissive_fx", offsetof(GfxFxSettings, bloom_emissive_fx),
	  1.2f },
	{ "bloom_emissive_lights",
	  offsetof(GfxFxSettings, bloom_emissive_lights), 1.5f },
	{ "bloom_radius", offsetof(GfxFxSettings, bloom_radius), 1.0f },
	/*
	 * Depth of field (post_dof). Strength, 0 off (1 blurs the backdrop up
	 * to about 8 pixels of a 2048 scene). Focus is on the player (eased),
	 * or dof_focus units out when above 0. Sharp to dof_range units behind
	 * focus, fully blurred dof_ramp beyond. dof_near (0 to 1) blurs what is
	 * well in front of the focus.
	 */
	{ "post_dof", offsetof(GfxFxSettings, post_dof), 0.0f },
	{ "dof_focus", offsetof(GfxFxSettings, dof_focus), 0.0f },
	{ "dof_range", offsetof(GfxFxSettings, dof_range), 50.0f },
	{ "dof_ramp", offsetof(GfxFxSettings, dof_ramp), 150.0f },
	{ "dof_near", offsetof(GfxFxSettings, dof_near), 0.0f },
	/*
	 * Sun shafts (gfx_metal.m post_shafts; needs scene renderer shadows).
	 * Strength, 0 off (1 tuned). Haze density against the game's fog (1
	 * follows its fog end). Quality: 2 is a third of the scene size with 16
	 * steps, 1 a fifth with 10. Forward scattering lobe (0.6). Ray length
	 * (units).
	 */
	{ "post_shafts", offsetof(GfxFxSettings, post_shafts), 0.0f },
	{ "shafts_density", offsetof(GfxFxSettings, shafts_density), 1.0f },
	{ "shafts_q", offsetof(GfxFxSettings, shafts_q), 2.0f },
	{ "shafts_g", offsetof(GfxFxSettings, shafts_g), 0.6f },
	{ "shafts_dist", offsetof(GfxFxSettings, shafts_dist), 120.0f },
	/*
	 * Specular highlights on the scene renderer's zone (scene 2) and
	 * characters, with its shadows (gfx_metal.m SPEC_MSL). Strength, 0 off
	 * (1 tuned); lamp share; wetness 0 to 1 (rain); anti-aliasing width.
	 */
	{ "scene_spec", offsetof(GfxFxSettings, scene_spec), 0.0f },
	{ "scene_spec_lamps", offsetof(GfxFxSettings, scene_spec_lamps), 1.0f },
	{ "scene_spec_wet", offsetof(GfxFxSettings, scene_spec_wet), 0.0f },
	{ "scene_spec_aa", offsetof(GfxFxSettings, scene_spec_aa), 1.0f },
	/*
	 * Lamps (gfx_metal.m lamps_bin; scene 2): every lit lamp in the light
	 * pool, per pixel on the zone and characters, faded at its range.
	 * Strength (1 is the game's), 0 off. Reach from the camera. Sprite glow
	 * at each light (0 none) and its size in units. The game's light sits
	 * below its lantern to light the ground, so the sprite floats under it;
	 * the flame itself glows through the bloom.
	 */
	{ "scene_lamps", offsetof(GfxFxSettings, scene_lamps), 0.0f },
	{ "scene_lamp_far", offsetof(GfxFxSettings, scene_lamp_far), 120.0f },
	{ "scene_lamp_glow", offsetof(GfxFxSettings, scene_lamp_glow), 0.0f },
	{ "scene_lamp_glow_size", offsetof(GfxFxSettings, scene_lamp_glow_size),
	  0.6f },
	/*
	 * Seconds a lamp takes to turn on or off (host/scene.c lamps_frame);
	 * fire-colored lamps' flicker (0 none).
	 */
	{ "scene_lamp_fade", offsetof(GfxFxSettings, scene_lamp_fade), 1.5f },
	{ "scene_lamp_flicker", offsetof(GfxFxSettings, scene_lamp_flicker),
	  0.06f },
	/*
	 * Character shadows from the nearest lamps (0 to 4; needs
	 * scene_shadows), and the cube face size.
	 */
	{ "scene_lamp_shadows", offsetof(GfxFxSettings, scene_lamp_shadows),
	  4.0f },
	{ "scene_lamp_shadow_size",
	  offsetof(GfxFxSettings, scene_lamp_shadow_size), 256.0f },
	/*
	 * The zone also casts in shadowed lamps' cubes (kept, redrawn when they
	 * change). 0 casts characters only.
	 */
	{ "scene_lamp_zone", offsetof(GfxFxSettings, scene_lamp_zone), 1.0f },
	/*
	 * Scene renderer night (host/scene.c scene_day): moon shadow strength
	 * as a share of the sun's, and penumbra width (times the sun's). Sun,
	 * moon and ambient light at midnight (1 as the game's), and a cool grey
	 * shift (0 none). Eased through dusk and dawn. Lamps are never touched.
	 */
	{ "moon_shadow", offsetof(GfxFxSettings, moon_shadow), 0.7f },
	{ "moon_soft", offsetof(GfxFxSettings, moon_soft), 1.5f },
	{ "night_exposure", offsetof(GfxFxSettings, night_exposure), 0.6f },
	{ "night_tint", offsetof(GfxFxSettings, night_tint), 0.35f },
	/*
	 * Scene renderer: the sun and moon (host/sky.inc). 2 placed from a
	 * smooth clock of our own, 1 chasing the game's steps, 0 as the game
	 * has them.
	 */
	{ "sky_chase", offsetof(GfxFxSettings, sky_chase), 2.0f },
	/*
	 * Debug: the clock the scene renderer reads (host/sky.inc), sped up
	 * and moved by game hours. sky_clock_game 1 also hands it to the
	 * game's own sun and moon.
	 */
	{ "sky_clock_scale", offsetof(GfxFxSettings, sky_clock_scale), 1.0f },
	{ "sky_clock_offset", offsetof(GfxFxSettings, sky_clock_offset), 0.0f },
	{ "sky_clock_game", offsetof(GfxFxSettings, sky_clock_game), 0.0f },
	/*
	 * Not a setting: the zone-in veil (host/scene.c veil_frame) sets it
	 * each frame, 0 black to 1 as drawn.
	 */
	{ "scene_veil", offsetof(GfxFxSettings, scene_veil), 1.0f },
	/*
	 * The renderer's layers alone, for measuring them (fx_layers_apply):
	 * 0 as set, 1 Core, 2 Core and Modern lighting.
	 */
	{ "layers", offsetof(GfxFxSettings, layers), 0.0f },
	/*
	 * Lamps fill sun and moon shadows, except where a lamp's light is this
	 * many times weaker than the sun's or moon's would be. 0: lamps never
	 * fill them.
	 */
	{ "shadow_fill", offsetof(GfxFxSettings, shadow_fill), 0.5f },
	/*
	 * Soft shadows: hard where a caster meets the ground, softer farther
	 * away. Applies to the sun and moon cascades, character layers and lamp
	 * cubes. Softness times each light's size (0 uses the fixed filter).
	 * Sun and moon angular size in degrees (the sun's tripled toward the
	 * horizon, through haze); a lamp's size in units. Quality 1 Low, 2 High
	 * (the taps). Quality 0 keeps the sun and moon hard: one 2x2 hardware
	 * compare, no blocker search.
	 */
	{ "shadow_softness", offsetof(GfxFxSettings, shadow_softness), 1.0f },
	{ "sun_size", offsetof(GfxFxSettings, sun_size), 2.0f },
	{ "moon_size", offsetof(GfxFxSettings, moon_size), 3.0f },
	{ "lamp_size", offsetof(GfxFxSettings, lamp_size), 0.3f },
	{ "shadow_soft_q", offsetof(GfxFxSettings, shadow_soft_q), 2.0f },
	/*
	 * Modern fog (gfx_metal.m scene_fog; scene renderer): light scattered
	 * by the air, not a fade to grey. 0 off (the game's fog), 1 on. Density
	 * times the game's (1 leaves about 4% of a point's light at the game's
	 * fog end). Thinning per unit of height. Lamp halos in it (0 none).
	 * fog_debug 1 shows what it takes away, 2 what it adds.
	 */
	{ "fog_modern", offsetof(GfxFxSettings, fog_modern), 0.0f },
	{ "fog_density", offsetof(GfxFxSettings, fog_density), 1.0f },
	{ "fog_thin", offsetof(GfxFxSettings, fog_thin), 0.03f },
	{ "fog_lamps", offsetof(GfxFxSettings, fog_lamps), 1.5f },
	/*
	 * Halo center this far above the game's light, which sits under its
	 * lantern to light the ground.
	 */
	{ "fog_lamp_lift", offsetof(GfxFxSettings, fog_lamp_lift), 1.5f },
	{ "fog_debug", offsetof(GfxFxSettings, fog_debug), 0.0f },
	/*
	 * Fog as one volume with the sun shafts (needs scene renderer shadows):
	 * marched through the shadow cascades over frames, with sun shafts and
	 * lamp halos in it. 0 uses the analytic fog (Low). Then ground fog
	 * patchiness (0 none), its size (units) and drift (units per second).
	 */
	{ "fog_volume", offsetof(GfxFxSettings, fog_volume), 1.0f },
	{ "fog_ground", offsetof(GfxFxSettings, fog_ground), 0.5f },
	{ "fog_ground_size", offsetof(GfxFxSettings, fog_ground_size), 8.0f },
	{ "fog_drift", offsetof(GfxFxSettings, fog_drift), 0.6f },
	/*
	 * How much sky light in the fog volume a sun shadow removes (0 none, 1
	 * all). Haze in the shadow of an arch or cliff is darker than in the
	 * open, so thick fog does not lift shadows to the lit rock's level.
	 */
	{ "fog_shade", offsetof(GfxFxSettings, fog_shade), 0.4f },
	/*
	 * Debug: shadowed lamps' reach, red where shadowed, green where lit (0
	 * off).
	 */
	{ "scene_lamp_debug", offsetof(GfxFxSettings, scene_lamp_debug), 0.0f },
	/*
	 * HDR scene (gfx_metal.m hdr_update): the game's world target in float,
	 * one tonemap at the end. 0 off. Tonemap 0 neutral (the current image),
	 * 1 a highlight shoulder (the current image below tone_knee, rolled off
	 * toward tone_white above it), 2 ACES fit. Then exposure, white point,
	 * knee.
	 */
	{ "scene_hdr", offsetof(GfxFxSettings, scene_hdr), 0.0f },
	{ "tonemap", offsetof(GfxFxSettings, tonemap), 0.0f },
	{ "exposure", offsetof(GfxFxSettings, exposure), 1.0f },
	{ "tone_white", offsetof(GfxFxSettings, tone_white), 4.0f },
	{ "tone_knee", offsetof(GfxFxSettings, tone_knee), 0.8f },
	/* share of last frame's shafts each frame keeps (0 none) */
	{ "shafts_temporal", offsetof(GfxFxSettings, shafts_temporal), 0.9f },
	/* debug: shafts alone instead of the scene, times this (0 off) */
	{ "shafts_debug", offsetof(GfxFxSettings, shafts_debug), 0.0f },
	/*
	 * Testing (host/scene.c): hold the shadows' light this many degrees
	 * above the horizon ahead of the camera (0 off), turned
	 * scene_sun_test_turn degrees from there. The draws keep the game's.
	 */
	{ "scene_sun_test", offsetof(GfxFxSettings, scene_sun_test), 0.0f },
	{ "scene_sun_test_turn", offsetof(GfxFxSettings, scene_sun_test_turn),
	  0.0f },
	/*
	 * Raise the game's water models this far (units) above zone surfaces at
	 * their level (d3d8.c water_lift).
	 */
	{ "water_lift", offsetof(GfxFxSettings, water_lift), 0.15f },
	/*
	 * Draw the PC port's own drawing mistakes as the PS2 does (d3d8.c,
	 * after portfix). fix_ps2 0 leaves them all as on PC; each other key at
	 * 0 leaves its own. Port Bastok's sea keeps its tint under the ripples
	 * near the camera; menu buttons lose the light rim along their top and
	 * left edges.
	 */
	{ "fix_ps2", offsetof(GfxFxSettings, fix_ps2), 1.0f },
	{ "fix_water_layers", offsetof(GfxFxSettings, fix_water_layers), 1.0f },
	{ "fix_button_rims", offsetof(GfxFxSettings, fix_button_rims), 1.0f },
	/*
	 * Summon halos from the full-size silhouette, nudges scaled to the
	 * target: a soft halo, not a stepped rim.
	 */
	{ "fix_summon_halos", offsetof(GfxFxSettings, fix_summon_halos), 1.0f },
	/*
	 * Sphere-mapped metal and light highlights on weapons and armor at the
	 * PS2's mapping and strength.
	 */
	{ "fix_shine", offsetof(GfxFxSettings, fix_shine), 1.0f },
	/*
	 * The PS2's model break-up (the Shadow Lord's change of form): pieces,
	 * smoke and haze.
	 */
	{ "fix_disintegrate", offsetof(GfxFxSettings, fix_disintegrate), 1.0f },
	/*
	 * Cap summon halo reach at this many yalms (0 none, as on PS2;
	 * portfix's halomax default is 0.018).
	 */
	{ "fix_halo_max", offsetof(GfxFxSettings, fix_halo_max), 0.0f },
	/*
	 * Scene renderer bounce light (gfx_gi_metal.inc): 0 off, else how much
	 * the zone and characters take. Needs scene 1 or 2 and ray queries.
	 */
	{ "scene_gi", offsetof(GfxFxSettings, scene_gi), 0.0f },
	/*
	 * Quality: 1 low (24x8x24 probes 4 apart, 32 rays, 1 in 16 per frame),
	 * 2 high (32x12x32, 3 apart, 64 rays, 1 in 12), both per vertex. 3 is
	 * high, looked up per pixel (with scene 2).
	 */
	{ "scene_gi_q", offsetof(GfxFxSettings, scene_gi_q), 2.0f },
	/* probes traced a frame: 1 in this many (0: the quality's own) */
	{ "scene_gi_rate", offsetof(GfxFxSettings, scene_gi_rate), 0.0f },
	/*
	 * A test of the sun shadow's cost in the world and character shaders
	 * (Metal): 0 the shadow, 1 the cascade picked and no fetch, 2 one
	 * compare in it and nothing else, 3-5 the hard filter without the
	 * characters' layers (3), the cascade band (4) or both (5).
	 */
	{ "scene_shadow_probe", offsetof(GfxFxSettings, scene_shadow_probe),
	  0.0f },
	/*
	 * Sun shadows in the world shader (Metal): the characters' layers
	 * looked up (fixed on, FX_FIXED), and the blend into the next cascade
	 * (Medium turns it off).
	 */
	{ "scene_shadow_chars", offsetof(GfxFxSettings, scene_shadow_chars),
	  1.0f },
	{ "scene_shadow_band", offsetof(GfxFxSettings, scene_shadow_band),
	  1.0f },
	/*
	 * Sun cascades redrawn as the light moves: 0 held until the light
	 * steps, then one a frame; 1 one a frame, always (0, 1, 0, 2 ...); 2
	 * cascade 0 every frame and one other a frame; 3 each cascade when
	 * its light is off by scene_shadow_fine x 2^k degrees. Back ends with
	 * gfx_shadow_multi make 3 their default.
	 */
	{ "scene_shadow_roll", offsetof(GfxFxSettings, scene_shadow_roll),
	  0.0f },
	{ "scene_shadow_fine", offsetof(GfxFxSettings, scene_shadow_fine),
	  0.004f },
	/*
	 * How much the probes' sky share darkens the game's ambient (0 none, 1
	 * fully).
	 */
	{ "scene_gi_sky", offsetof(GfxFxSettings, scene_gi_sky), 0.0f },
	/* weight of earlier bounces at each ray hit (0: one bounce) */
	{ "scene_gi_bounce", offsetof(GfxFxSettings, scene_gi_bounce), 1.0f },
	/*
	 * Debug: 1 zone shows bounce light alone (on vertex color), 2 the
	 * ambient factor, 3 bounce light x 8.
	 */
	{ "scene_gi_debug", offsetof(GfxFxSettings, scene_gi_debug), 0.0f },
	/*
	 * Scene renderer AO (gfx_ao_metal.inc): 0 off, else the power AO is
	 * raised to (1 as made, 2 darker) before it scales the ambient. Needs
	 * scene 1 or 2.
	 */
	{ "scene_ao", offsetof(GfxFxSettings, scene_ao), 0.0f },
	/*
	 * Quality: 1 GTAO low (2 slices of 4 steps), 2 GTAO high (3 of 6), both
	 * from half-size depth (scene_ao_res). 3 rays low (1 per pixel), 4
	 * rays high (2), against the zone's structure (built while scene_gi or
	 * these are on).
	 */
	{ "scene_ao_q", offsetof(GfxFxSettings, scene_ao_q), 1.0f },
	/* AO's size against the viewport: 2 half, 4 quarter */
	{ "scene_ao_res", offsetof(GfxFxSettings, scene_ao_res), 2.0f },
	/* reach in world units */
	{ "scene_ao_radius", offsetof(GfxFxSettings, scene_ao_radius), 1.0f },
	/* characters' share (times scene_ao) */
	{ "scene_ao_chars", offsetof(GfxFxSettings, scene_ao_chars), 1.0f },
	/* 1: zone and characters show AO alone */
	{ "scene_ao_debug", offsetof(GfxFxSettings, scene_ao_debug), 0.0f },
	/*
	 * Not an effect: render the world at fewer pixels and upscale to the
	 * back buffer.
	 *   0 off (the game's background resolution)
	 *   1 spatial (MetalFX spatial scaler: one frame at a time)
	 *   2 temporal (MetalFX temporal scaler: uses past frames through
	 *     jittered pixels, depth and camera motion; also anti-aliases)
	 * upscale_scale: the old name of render_scale, read when the settings
	 * have it and not render_scale, with upscale on (gfx_render_scale).
	 * Temporal samples world textures at the back buffer size's mips (a
	 * negative mip bias). upscale_sharpen is contrast-adaptive sharpening
	 * of the output (0 none; the spatial scaler sharpens on its own).
	 *
	 * Back ends:
	 *   Metal: MetalFX (gfx_metal.m up_*).
	 *   Direct3D 12 and Linux Vulkan: the host draws the world smaller
	 *     (host64.c world_size, reads render_scale at start) and
	 *     the back end upscales where the game puts it on screen. 1 is
	 *     FSR 1 (EASU, then RCAS at upscale_sharpen: fsr_view / fsr_srv).
	 *     2 on Direct3D 12 is AMD's FSR SDK (FSR 4 on Radeon RX 6000 or
	 *     later, FSR 3.1 elsewhere: gfx_d3d12.c fsr_sdk_upscale), or FSR 1
	 *     without its DLLs. On Vulkan 2 is FSR 1.
	 *   Android Vulkan and WebGPU: none yet.
	 */
	{ "upscale", offsetof(GfxFxSettings, upscale), 0.0f },
	/*
	 * World pixels across over window pixels, 0.33 to 2. Lower is faster;
	 * the menus stay at the window's size. Metal changes it live (up_sync:
	 * MetalFX when upscale is on and the scale is 0.5 to 1, else
	 * bilinear). Elsewhere the host sizes the world at start (world_size).
	 */
	{ "render_scale", offsetof(GfxFxSettings, render_scale), 1.0f },
	/*
	 * Metal: 1 runs MetalFX's temporal AA at render scale 1 too. 0 gives
	 * FXAA there (aa), and temporal only below 1, where it replaces pixels.
	 * Temporal at 1 cost about 3 ms over FXAA on an M1 Max.
	 */
	{ "upscale_native", offsetof(GfxFxSettings, upscale_native), 0.0f },
	{ "upscale_scale", offsetof(GfxFxSettings, upscale_scale), 0.67f },
	{ "upscale_sharpen", offsetof(GfxFxSettings, upscale_sharpen), 0.25f },
	/*
	 * Not an effect: grass on the zone's grassy ground (d3d8_grass.inc), on
	 * every back end but the Wii's. On or off; how far from the player it
	 * grows; tufts per square unit near the player; a tuft's height and
	 * width; the steepest ground in degrees; how far tips sway as a share
	 * of the height.
	 */
	{ "grass", offsetof(GfxFxSettings, grass), 0.0f },
	{ "grass_radius", offsetof(GfxFxSettings, grass_radius), 40.0f },
	{ "grass_density", offsetof(GfxFxSettings, grass_density), 4.0f },
	{ "grass_height", offsetof(GfxFxSettings, grass_height), 0.5f },
	{ "grass_width", offsetof(GfxFxSettings, grass_width), 0.6f },
	{ "grass_slope", offsetof(GfxFxSettings, grass_slope), 35.0f },
	{ "grass_wind", offsetof(GfxFxSettings, grass_wind), 0.15f },
};

/*
 * Settings no menu sets: only the environment and defaults give them, never the
 * file. A line the old menus wrote would otherwise pin them where nothing can
 * change them back.
 */
/*
 * The older effects on the game's own draws (lighting, sun shadows, AO, haze,
 * god rays, bloom) are gone from the menus. They stay off whatever an old file
 * says; the environment can still turn them on to compare.
 *
 * Characters' sun shadows on the world (scene_shadow_chars) stay on. Medium
 * once saved them off, and no menu row turns them back on.
 */
static const char *const FX_FIXED[] = { "fx",	  "gameshadows",
					"filter", "lod",
					"rt",	  "light",
					"sun",	  "ao",
					"gi",	  "shadow",
					"rays",	  "bloom",
					"fog",	  "scene_shadow_chars" };

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#define FX_NSETTINGS ARRAY_SIZE(FX_SETTINGS)

enum { FX_HT_SIZE = 512, FX_HT_MASK = FX_HT_SIZE - 1 };
_Static_assert(FX_NSETTINGS * 2 <= FX_HT_SIZE, "FX_HT_SIZE holds FX_SETTINGS");
static uint16_t g_fx_ht[FX_HT_SIZE];
static int g_fx_ht_ready;

static uint32_t fx_hash(const char *s)
{
	uint32_t h = 2166136261u;

	for (; *s; ++s)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

static void fx_ht_init(void)
{
	if (g_fx_ht_ready)
		return;
	for (size_t i = 0; i < FX_NSETTINGS; ++i) {
		uint32_t h = fx_hash(FX_SETTINGS[i].key) & FX_HT_MASK;

		while (g_fx_ht[h])
			h = (h + 1) & FX_HT_MASK;
		g_fx_ht[h] = (uint16_t)(i + 1);
	}
	g_fx_ht_ready = 1;
}

static int fx_index(const char *key)
{
	if (!key)
		return -1;
	if (!g_fx_ht_ready)
		fx_ht_init();
	uint32_t h = fx_hash(key) & FX_HT_MASK;

	while (g_fx_ht[h]) {
		int idx = (int)g_fx_ht[h] - 1;

		if (!strcmp(FX_SETTINGS[idx].key, key))
			return idx;
		h = (h + 1) & FX_HT_MASK;
	}
	return -1;
}

static int fx_fixed(const char *key)
{
	for (size_t i = 0; i < sizeof FX_FIXED / sizeof FX_FIXED[0]; ++i)
		if (!strcmp(FX_FIXED[i], key))
			return 1;
	return 0;
}

static float *fx_setting(const char *key)
{
	int idx = fx_index(key);

	return idx >= 0 ? (float *)((char *)&g_fxs + FX_SETTINGS[idx].at) :
			  NULL;
}

/*
 * The layers switch. Core is the game's look: its own draws or the scene
 * renderer's, with the game's lighting and fog in the shaders. Modern
 * lighting is the scene renderer's shadows, bounce light and occlusion.
 * Every other effect is off while layers is 1 (Core) or 2 (Core and Modern
 * lighting). A key set in the environment (FFXI_FX_<KEY>) keeps its value,
 * so one Modern part can go on over Core alone. The forced keys' own values
 * are kept aside, and come back at layers 0.
 */
static const struct {
	const char *key;
	float v; /* forced to */
	int core; /* forced at layers 1 alone */
} FX_LAYERS[] = {
	{ "fx", 0.0f, 0 },
	{ "sharpen", 0.0f, 0 },
	{ "grade", 0.0f, 0 },
	{ "aa", 0.0f, 0 },
	{ "water", 0.0f, 0 },
	{ "grass", 0.0f, 0 },
	{ "post_bloom", 0.0f, 0 },
	{ "post_dof", 0.0f, 0 },
	{ "post_shafts", 0.0f, 0 },
	{ "fog_modern", 0.0f, 0 },
	{ "fog_volume", 0.0f, 0 },
	{ "scene_hdr", 0.0f, 0 },
	{ "tonemap", 0.0f, 0 },
	{ "scene_spec", 0.0f, 0 },
	{ "scene_lamps", 0.0f, 0 },
	{ "scene_lamp_glow", 0.0f, 0 },
	{ "scene_lamp_shadows", 0.0f, 0 },
	{ "upscale", 0.0f, 0 },
	{ "scene_shadows", 0.0f, 1 },
	{ "scene_gi", 0.0f, 1 },
	{ "scene_ao", 0.0f, 1 },
	{ "gameshadows", 1.0f, 1 },
};
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#define FX_NLAYERS ARRAY_SIZE(FX_LAYERS)
static float g_layers_kept[FX_NLAYERS];
static uint8_t g_layers_forced[FX_NLAYERS], g_layers_env[FX_NLAYERS];
static int g_layers_last = -1;

/* the environment's name for a key: FFXI_FX_<KEY>, FFXI_FX for fx */
static void fx_env_name(char *name, size_t n, const char *key)
{
	snprintf(name, n, strcmp(key, "fx") ? "FFXI_FX_%s" : "FFXI_FX", key);
	for (char *c = name; *c; ++c)
		if (*c >= 'a' && *c <= 'z')
			*c -= 32;
}

/* The settings off their defaults, for a frame trace's header. */
static void fx_describe(void)
{
	static char buf[4096];
	size_t at = 0;

	buf[0] = 0;
	for (size_t i = 0; i < ARRAY_SIZE(FX_SETTINGS) && at < sizeof(buf);
	     ++i) {
		float v = *(float *)((char *)&g_fxs + FX_SETTINGS[i].at);

		if (v != FX_SETTINGS[i].def)
			at += (size_t)snprintf(buf + at, sizeof(buf) - at,
					       "%s%s=%g", at ? " " : "",
					       FX_SETTINGS[i].key, (double)v);
	}
	gfx_trace.fx = buf;
}

static void fx_layers_apply(void)
{
	int layers = (int)(g_fxs.layers + 0.5f);
	char off[1024] = "", kept[256] = "";
	size_t no = 0, nk = 0;
	int shadows = 0; /* scene_shadows kept from the environment */

	for (size_t i = 0; i < FX_NLAYERS; ++i) {
		float *p = fx_setting(FX_LAYERS[i].key);
		int force = layers == 1 || (layers == 2 && !FX_LAYERS[i].core);

		if (!p)
			continue;
		if (force && g_layers_env[i]) {
			nk += (size_t)snprintf(
				kept + nk,
				nk < sizeof(kept) ? sizeof(kept) - nk : 0,
				" %s", FX_LAYERS[i].key);
			force = 0;
			shadows |= !strcmp(FX_LAYERS[i].key, "scene_shadows");
		}
		/* the game's own shadows stay as set beside the scene's */
		if (shadows && !strcmp(FX_LAYERS[i].key, "gameshadows"))
			force = 0;
		if (force) {
			/* a new value from the file or a menu: the one kept */
			if (!g_layers_forced[i] || *p != FX_LAYERS[i].v)
				g_layers_kept[i] = *p;
			*p = FX_LAYERS[i].v;
			g_layers_forced[i] = 1;
			no += (size_t)snprintf(
				off + no,
				no < sizeof(off) ? sizeof(off) - no : 0, " %s",
				FX_LAYERS[i].key);
		} else if (g_layers_forced[i]) {
			if (*p == FX_LAYERS[i].v)
				*p = g_layers_kept[i];
			g_layers_forced[i] = 0;
		}
	}
	fx_describe();
	if (layers == g_layers_last)
		return;
	g_layers_last = layers;
	if (layers == 1 || layers == 2)
		fprintf(stderr,
			"[recomp] gfx: layers %d (%s): forced:%s; from the environment:%s\n",
			layers,
			layers == 1 ? "Core" : "Core and Modern lighting", off,
			nk ? kept : " none");
	else if (layers)
		fprintf(stderr,
			"[recomp] gfx: layers %d: not a layer (0, 1, 2)\n",
			layers);
}

static void fx_change_open(void);

void gfx_fx_set(const char *key, float v)
{
	float *p = fx_setting(key);

	if (p && *p != v && strcmp(key, "scene_veil"))
		fx_change_open();
	if (p)
		*p = v;
	/* (the zone-in veil sets its key every frame) */
	if (p && strcmp(key, "scene_veil"))
		fx_layers_apply();
}

float gfx_fx_get(const char *key)
{
	float *p = fx_setting(key);
	return p ? *p : 0.0f;
}

static int g_sun_unseen;

void gfx_set_sun_shadows_unseen(int unseen)
{
	g_sun_unseen = unseen != 0;
}

/*
 * Sun shadows are on: effects on, a sun strength, and characters among the
 * casters. Not while characters' sun shadows can't be seen
 * (gfx_set_sun_shadows_unseen).
 */
int gfx_sun_shadows_on(void)
{
	if (g_fxs.scene >= 0.5f && g_fxs.scene_shadows > 0.0f &&
	    gfx_world_supported() && !g_sun_unseen)
		return 1; /* the scene renderer's own, characters casting */
	return g_fxs.fx != 0.0f && g_fxs.sun > 0.0f &&
	       g_fxs.sun_casters != 2.0f;
}

static char g_fx_file[1024];
static struct timespec g_fx_mtime;
static float g_fx_start
	[FX_NSETTINGS]; /* each setting as the environment and defaults gave it */
static uint8_t g_fx_from_file[FX_NSETTINGS]; /* set by the file's last read */
static uint8_t g_fx_env[FX_NSETTINGS]; /* in the environment: the file skips */

static void fx_file_set(size_t i, float v, uint8_t *seen)
{
	static uint8_t told[FX_NSETTINGS];

	if (g_fx_env[i]) {
		if (!told[i])
			fprintf(stderr,
				"[recomp] gfx: %s from the environment, not %s\n",
				FX_SETTINGS[i].key, g_fx_file);
		told[i] = 1;
		return;
	}
	*(float *)((char *)&g_fxs + FX_SETTINGS[i].at) = v;
	seen[i] = 1;
}

/*
 * The change being watched: the settings before it, frames left, and what was
 * made. The menu sets keys live (gfx_fx_set) before it writes the file, so
 * the watch opens at the first set, and the keys come from base.
 */
static struct {
	float base[FX_NSETTINGS];
	char keys[512];
	uint32_t left; /* 0: none watched */
	int ticks; /* the back end calls fx_change_tick */
	struct {
		int kind;
		const char *what;
		uint32_t n;
	} made[24];
	uint32_t nmade, more;
} g_chg;

/* The keys that differ from base, "key a -> b, ..." */
static void fx_change_keys(void)
{
	size_t at = 0;

	g_chg.keys[0] = 0;
	for (size_t i = 0; i < FX_NSETTINGS && at < sizeof(g_chg.keys); ++i) {
		float v = *(float *)((char *)&g_fxs + FX_SETTINGS[i].at);

		if (v != g_chg.base[i] &&
		    strcmp(FX_SETTINGS[i].key, "scene_veil"))
			at += (size_t)snprintf(g_chg.keys + at,
					       sizeof(g_chg.keys) - at,
					       "%s%s %g -> %g", at ? ", " : "",
					       FX_SETTINGS[i].key,
					       (double)g_chg.base[i],
					       (double)v);
	}
	if (!g_chg.keys[0])
		snprintf(g_chg.keys, sizeof(g_chg.keys), "no fx key");
}

static void fx_change_log(void)
{
	static const char *const kind[FX_MADE_KINDS] = { "pipelines",
							 "textures",
							 "scalers" };
	char out[1024];
	size_t at = 0;

	fx_change_keys();
	for (int k = 0; k < FX_MADE_KINDS; ++k) {
		int first = 1;

		for (uint32_t i = 0; i < g_chg.nmade && at < sizeof(out); ++i) {
			if (g_chg.made[i].kind != k)
				continue;
			at += (size_t)snprintf(out + at, sizeof(out) - at,
					       "%s%s %s x%u",
					       !first ? "," :
					       at     ? "; " :
							"",
					       first ? kind[k] : "",
					       g_chg.made[i].what,
					       g_chg.made[i].n);
			first = 0;
		}
	}
	if (g_chg.more && at < sizeof(out))
		snprintf(out + at, sizeof(out) - at, "; %u more", g_chg.more);
	if (!g_chg.ticks)
		fprintf(stderr, "[recomp] gfx: settings changed: %s\n",
			g_chg.keys);
	else
		fprintf(stderr,
			"[recomp] gfx: settings changed: %s; remade in the next %d frames: %s\n",
			g_chg.keys, FX_CHANGE_FRAMES,
			g_chg.nmade || g_chg.more ? out : "nothing");
	g_chg.left = 0;
}

/* Opens a watch, or keeps it open for a later change in it. */
static void fx_change_open(void)
{
	if (!g_chg.left) {
		for (size_t i = 0; i < FX_NSETTINGS; ++i)
			g_chg.base[i] =
				*(float *)((char *)&g_fxs + FX_SETTINGS[i].at);
		g_chg.nmade = g_chg.more = 0;
	}
	g_chg.left = FX_CHANGE_FRAMES;
}

void fx_made(int kind, const char *what)
{
	if (!g_chg.left)
		return;
	for (uint32_t i = 0; i < g_chg.nmade; ++i)
		if (g_chg.made[i].kind == kind &&
		    !strcmp(g_chg.made[i].what, what)) {
			g_chg.made[i].n++;
			return;
		}
	if (g_chg.nmade == ARRAY_SIZE(g_chg.made)) {
		g_chg.more++;
		return;
	}
	g_chg.made[g_chg.nmade].kind = kind;
	g_chg.made[g_chg.nmade].what = what;
	g_chg.made[g_chg.nmade++].n = 1;
}

void fx_change_tick(void)
{
	g_chg.ticks = 1;
	if (g_chg.left && !--g_chg.left)
		fx_change_log();
}

void fx_reload(void)
{
	static uint64_t last;
	static int started; /* the start's read is not a change */
	uint64_t now = gfx_now_ns();
	if (!g_fx_file[0] || (last && now - last < 500000000ull))
		return;
	last = now;
	struct stat st;
	if (stat(g_fx_file, &st) ||
	    (FX_MTIME(st).tv_sec == g_fx_mtime.tv_sec &&
	     FX_MTIME(st).tv_nsec == g_fx_mtime.tv_nsec))
		return;
	g_fx_mtime = FX_MTIME(st);
	FILE *f = fopen(g_fx_file, "r");
	if (!f)
		return;
	char line[256], key[64];
	float v;
	uint8_t seen[FX_NSETTINGS] = { 0 };
	float before[FX_NSETTINGS];

	for (size_t i = 0; i < FX_NSETTINGS; ++i)
		before[i] = *(float *)((char *)&g_fxs + FX_SETTINGS[i].at);
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, " %63[a-z_] = %f", key, &v) == 2) {
			int idx = fx_index(key);

			if (idx >= 0 && !fx_fixed(key))
				fx_file_set((size_t)idx, v, seen);
		}
	}
	fclose(f);
	/*
	 * A line removed from the file: reset its key to the start value, not
	 * the file's last value.
	 */
	for (size_t i = 0; i < FX_NSETTINGS; ++i) {
		if (g_fx_from_file[i] && !seen[i])
			*(float *)((char *)&g_fxs + FX_SETTINGS[i].at) =
				g_fx_start[i];
		g_fx_from_file[i] = seen[i];
	}
	fx_layers_apply();
	fprintf(stderr, "[recomp] gfx: scene effects %s from %s\n",
		g_fxs.fx != 0.0f ? "on" : "off", g_fx_file);
	int moved = 0;

	for (size_t i = 0; i < FX_NSETTINGS; ++i)
		moved |= before[i] !=
			 *(float *)((char *)&g_fxs + FX_SETTINGS[i].at);
	if (started && moved && !g_chg.left) {
		memcpy(g_chg.base, before, sizeof(before));
		g_chg.nmade = g_chg.more = 0;
		g_chg.left = FX_CHANGE_FRAMES;
	}
	/* a back end that does not tick: the line now */
	if (started && g_chg.left && !g_chg.ticks)
		fx_change_log();
	started = 1;
}

/* Whether key was set in the environment or the fx file. */
static int fx_given(const char *key)
{
	int idx = fx_index(key);

	return idx >= 0 && (g_fx_env[idx] || g_fx_from_file[idx]);
}

void gfx_fx_default(const char *key, float v)
{
	int idx = fx_index(key);

	if (idx < 0 || g_fx_env[idx] || g_fx_from_file[idx])
		return;
	g_fx_start[idx] = v;
	*(float *)((char *)&g_fxs + FX_SETTINGS[idx].at) = v;
	fx_layers_apply();
}

float gfx_render_scale(void)
{
	float s = g_fxs.render_scale;

	if (!fx_given("render_scale") && fx_given("upscale_scale") &&
	    g_fxs.upscale >= 0.5f)
		s = g_fxs.upscale_scale;
	return s < 0.33f ? 0.33f : s > 2.0f ? 2.0f : s;
}

static const char *const k_pass_name[GFX_NPASSES];

void fx_config(void)
{
	for (size_t i = 0; i < sizeof FX_SETTINGS / sizeof FX_SETTINGS[0];
	     ++i) {
		char name[64], *c;
		snprintf(name, sizeof name, i ? "FFXI_FX_%s" : "FFXI_FX",
			 FX_SETTINGS[i].key);
		for (c = name; *c; ++c)
			if (*c >= 'a' && *c <= 'z')
				*c -= 32;
		const char *v = getenv(name);

		g_fx_env[i] = v && *v;
		*(float *)((char *)&g_fxs + FX_SETTINGS[i].at) =
			v && *v ? (float)atof(v) : FX_SETTINGS[i].def;
	}
	const char *dbg = getenv("FFXI_FX_DEBUG"); /* also by name */
	if (dbg)
		g_fxs.debug = !strcmp(dbg, "ao")       ? 1.0f :
			      !strcmp(dbg, "fog")      ? 2.0f :
			      !strcmp(dbg, "bloom")    ? 3.0f :
			      !strcmp(dbg, "rays")     ? 4.0f :
			      !strcmp(dbg, "shadow")   ? 5.0f :
			      !strcmp(dbg, "gi")       ? 6.0f :
			      !strcmp(dbg, "gi_split") ? 7.0f :
			      !strcmp(dbg, "clay")     ? 8.0f :
							 (float)atof(dbg);
	for (size_t i = 0; i < FX_NSETTINGS; ++i)
		g_fx_start[i] = *(float *)((char *)&g_fxs + FX_SETTINGS[i].at);
	const char *file = getenv("FFXI_FX_FILE");
	if (file && *file)
		snprintf(g_fx_file, sizeof g_fx_file, "%s", file);
	else {
		char dir[900];
		if (cache_dir(dir, sizeof dir))
			snprintf(g_fx_file, sizeof g_fx_file, "%s/fx.txt", dir);
	}
	for (size_t i = 0; i < FX_NLAYERS; ++i) {
		char name[64];
		const char *v;

		fx_env_name(name, sizeof(name), FX_LAYERS[i].key);
		v = getenv(name);
		g_layers_env[i] = v && *v;
	}
	gfx_trace.pass_names = k_pass_name;
	gfx_trace.npasses = GFX_NPASSES;
	fx_ht_init();
	fx_layers_apply();
#if !defined(FFXI_WII) && !defined(__SWITCH__) && !defined(__ANDROID__) &&    \
	!defined(FFXI_ANDROID_VULKAN) && !defined(FFXI_MOBILE) &&             \
	!defined(FFXI_IOS) && !defined(XI_WEB) && !defined(__EMSCRIPTEN__) && \
	!defined(GFX_GL)
	if (gfx_world_supported())
		gfx_fx_default("scene", 1.0f);
#endif
}

/* --- GPU time per pass --- */
static const char *const k_pass_name[GFX_NPASSES] = {
	"sun maps",	"linz/zmip", "ao",	     "ao rays",
	"blur",		"temporal",  "gi",	     "bloom",
	"rays",		"comp",	     "fxaa",	     "present",
	"world",	"chars",     "shadow zone",  "shadow chars",
	"post bloom",	"post dof",  "scene ao",     "scene ao trace",
	"post shafts",	"hdr",	     "lamps",	     "upscale",
	"up wait",	"other",     "game world",   "game ui",
	"game other",	"post fog",  "shadow verts", "shadow gap",
	"shadow pixels"
};
_Static_assert(GFX_NPASSES <= GFX_TRACE_PASSES, "gfx.h's trace holds them");
static _Atomic uint64_t g_pass_ns[GFX_NPASSES], g_pass_gpu_ns, g_pass_frames;
static int g_pass_asked; /* /fx prof turned it on */
static uint64_t g_pass_since; /* the window's start */
static double g_pass_last[GFX_NPASSES],
	g_pass_last_gpu; /* last window's ms per frame */
static uint64_t g_pass_last_frames;
static double g_pass_last_secs;

int gfx_pass_timing_on(void)
{
	return gfx_profiling || g_pass_asked;
}

void gfx_pass_add(int pass, uint64_t ns)
{
	if (pass >= 0 && pass < GFX_NPASSES)
		atomic_fetch_add(&g_pass_ns[pass], ns);
}

void gfx_pass_gpu(uint64_t ns)
{
	atomic_fetch_add(&g_pass_gpu_ns, ns);
}

void gfx_pass_frame(void)
{
	atomic_fetch_add(&g_pass_frames, 1);
}

void gfx_pass_timing(int on)
{
	if (on && !g_pass_asked)
		g_pass_since = 0; /* a fresh window */
	g_pass_asked = on;
}

void gfx_pass_tick(void)
{
	if (!gfx_pass_timing_on())
		return;
	uint64_t now = gfx_now_ns();
	if (!g_pass_since) {
		g_pass_since = now;
		for (int i = 0; i < GFX_NPASSES; ++i)
			atomic_store(&g_pass_ns[i], 0);
		atomic_store(&g_pass_gpu_ns, 0),
			atomic_store(&g_pass_frames, 0);
		return;
	}
	if (now - g_pass_since < 2000000000ull)
		return;
	uint64_t frames = atomic_exchange(&g_pass_frames, 0);
	double per = frames ? 1e-6 / (double)frames : 0.0;
	for (int i = 0; i < GFX_NPASSES; ++i)
		g_pass_last[i] =
			(double)atomic_exchange(&g_pass_ns[i], 0) * per;
	g_pass_last_gpu = (double)atomic_exchange(&g_pass_gpu_ns, 0) * per;
	g_pass_last_frames = frames,
	g_pass_last_secs = (double)(now - g_pass_since) * 1e-9;
	g_pass_since = now;
	if (gfx_profiling && frames) {
		char lines[4][96];
		int n = gfx_pass_report(lines, 4);
		for (int i = 0; i < n; ++i)
			fprintf(stderr, "[gfx]   %s\n", lines[i]);
	}
}

int gfx_pass_report(char (*out)[96], int max)
{
	if (!g_pass_last_frames || max < 1)
		return 0;
	double fx = 0.0;
	for (int i = GFX_PASS_LINZ; i <= GFX_PASS_FXAA; ++i)
		fx += g_pass_last[i];
	int n = 0;
	snprintf(
		out[n++], 96,
		"GPU ms a frame over %.0f s (%llu frames): frame %.2f, sun maps %.2f, effects %.2f",
		g_pass_last_secs, (unsigned long long)g_pass_last_frames,
		g_pass_last_gpu, g_pass_last[GFX_PASS_SUN], fx);
	/* the passes that ran, four to a line */
	int at = 0;
	for (int i = GFX_PASS_LINZ; i < GFX_NPASSES && n < max; ++i) {
		if (g_pass_last[i] <= 0.0)
			continue;
		if (!at)
			out[n][0] = 0;
		at += snprintf(out[n] + at, at < 96 ? 96 - at : 0, "%s%s %.2f",
			       at ? ", " : "  ", k_pass_name[i],
			       g_pass_last[i]);
		if (at > 60)
			n++, at = 0;
	}
	if (at && n < max)
		n++;
	return n;
}
