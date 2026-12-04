/*
 * Scene effect settings, shared by every back end except gfx_null.c and
 * Android's Vulkan (gfx_vulkan.cpp). Values come from FFXI_FX_* in the
 * environment, then from the settings file (FFXI_FX_FILE, default fx.txt in
 * the cache folder) while the game runs. fx = 0 means the game's original
 * look. gfx_fx.c holds the keys and defaults. gfx_fx_set and gfx_fx_get
 * (gfx.h) read and write them by key.
 */
#pragma once

typedef struct GfxFxSettings {
	float fx, ao, radius, grade, sat, contrast, sharpen, filter, aniso, fog,
		fog_falloff, fog_height, fog_max, fog_sun, fog_g, bloom,
		threshold, rays, rays_decay, rays_length, light, shadow,
		shadow_length, sun, sun_distance, sun_soft, sun_face, sun_min,
		sun_direct, sun_casters, sun_near, temporal, debug, draw,
		draw_entities, fps, water, water_refract, water_clarity,
		water_soft, water_foam, water_foam_width, water_ripple,
		water_scale, water_reflect, water_spec, lod, aa, ao_quality,
		sun_detail, sun_dusk, gameshadows, moghouse, sun_prime, gi,
		gi_radius, gi_distance, rt, contact_steps, scene, scene_shadows,
		scene_shadow_size, scene_shadow_far, scene_shadow_step,
		scene_shadow_debug, scene_shadow_fit, scene_shadow_fit_size,
		scene_shadow_char_far, scene_shadow_fit_reach, post_bloom,
		bloom_threshold, bloom_knee, bloom_emissive_fx,
		bloom_emissive_lights, bloom_radius, post_dof, dof_focus,
		dof_range, dof_ramp, dof_near, water_lift, fix_ps2,
		fix_water_layers, fix_button_rims, fix_summon_halos, fix_shine,
		fix_disintegrate, fix_halo_max, scene_shadow_envmap,
		post_shafts, shafts_density, shafts_q, shafts_g, shafts_dist,
		scene_sun_test, scene_sun_test_turn, shafts_debug,
		shafts_temporal, scene_spec, scene_spec_lamps, scene_spec_wet,
		scene_spec_aa, scene_hdr, tonemap, exposure, tone_white,
		tone_knee, scene_lamps, scene_lamp_far, scene_lamp_glow,
		scene_lamp_glow_size, scene_lamp_fade, scene_lamp_flicker,
		scene_lamp_shadows, scene_lamp_shadow_size, scene_lamp_debug,
		scene_lamp_zone, moon_shadow, moon_soft, night_exposure,
		night_tint, shadow_fill, shadow_softness, sun_size, moon_size,
		lamp_size, shadow_soft_q, fog_modern, fog_density, fog_thin,
		fog_lamps, fog_lamp_lift, fog_debug, fog_volume, fog_ground,
		fog_ground_size, fog_drift, fog_shade, scene_gi, scene_gi_q,
		scene_gi_sky, scene_gi_bounce, scene_gi_debug, scene_ao,
		scene_ao_q, scene_ao_radius, scene_ao_chars, scene_ao_debug,
		upscale, upscale_scale, upscale_sharpen, grass, grass_radius,
		grass_density, grass_height, grass_width, grass_slope,
		grass_wind;
	float scene_shadow_low, scene_shadow_tilt, sky_chase, scene_veil;
	float layers;
	float scene_shadow_cascades, scene_ao_res, scene_gi_rate;
	float scene_shadow_probe, render_scale, upscale_native;
	float sky_clock_scale, sky_clock_offset, sky_clock_game;
	float scene_shadow_chars, scene_shadow_band, scene_shadow_roll;
	float scene_shadow_fine;
} GfxFxSettings;

extern GfxFxSettings g_fxs;

/*
 * Loads defaults and the environment, and finds the settings file (gfx_init).
 */
void fx_config(void);
/* Rereads the settings file if it changed (from Present, twice a second). */
void fx_reload(void);

/*
 * What a settings change remade. A change (gfx_fx_set, or the settings file
 * reread) logs one line: the keys that changed, and the GPU objects the back
 * end made until FX_CHANGE_FRAMES frames pass with no further change. A back
 * end that counts them calls fx_made for each object and fx_change_tick once
 * a frame. Elsewhere the line has only the keys, at the file's reread.
 */
enum { FX_MADE_PIPELINE, FX_MADE_TEXTURE, FX_MADE_SCALER, FX_MADE_KINDS };
enum { FX_CHANGE_FRAMES = 120 };
void fx_made(int kind, const char *what);
void fx_change_tick(void);

/*
 * GPU time per pass (gfx_pass_timing, gfx.h). The back end tags each pass with
 * one of these, then adds its timestamp results when the frame is done. Safe
 * from any thread.
 */
enum {
	GFX_PASS_SUN, /* sun cascades and GI maps, not cached copies */
	GFX_PASS_LINZ, /* AO linear depth, three mips (fx_linz, fx_zmip) */
	GFX_PASS_AO, /* fx_ao: AO, contact shadows, sun map lookup */
	GFX_PASS_AO_RT, /* rt_ao: AO from rays (rt = 1) */
	GFX_PASS_BLUR, /* fx_blur, both directions */
	GFX_PASS_TEMPORAL, /* fx_temporal: AO over frames */
	GFX_PASS_GI, /* bounce light: gather or trace, blurs, temporal */
	GFX_PASS_BLOOM, /* fx_bright, two-level downsample and Gaussian */
	GFX_PASS_RAYS, /* sun shafts: fx_raymask, fx_rays, blur */
	GFX_PASS_COMP, /* fx_comp: composite, fog, grading, rt_clay view */
	GFX_PASS_FXAA, /* scene_aa */
	GFX_PASS_PRESENT, /* to the window: sharpen, frame-rate overlay */
	GFX_PASS_WORLD, /* zone geometry; own pass while timed */
	GFX_PASS_CHARS, /* scene renderer's characters */
	GFX_PASS_SHADOW_ZONE, /* zone shadow layer, per cascade redraw */
	GFX_PASS_SHADOW_CHARS, /* character shadow layer, every frame */
	GFX_PASS_POST_BLOOM, /* post_bloom: glow draws, mip chain, composite */
	GFX_PASS_POST_DOF, /* post_dof: half-size CoC, gather, composite */
	GFX_PASS_SCENE_AO, /* scene_ao: half-size depth, blend */
	GFX_PASS_SCENE_AO_TRACE, /* scene AO's GTAO or rays */
	GFX_PASS_POST_SHAFTS, /* post_shafts: march, resolve, composite */
	GFX_PASS_HDR, /* scene_hdr: float target (made once), tonemap */
	GFX_PASS_LAMPS, /* scene_lamp_glow: lamp glows */
	GFX_PASS_UPSCALE, /* motion, depth, MetalFX; own cmd buffer if timed */
	GFX_PASS_UP_WAIT, /* the next buffer's wait for the upscaler (S1) */
	GFX_PASS_OTHER, /* blits and computes in the frame's buffer, no tag */
	/* the game's own passes, tagged only while a frame trace times them */
	GFX_PASS_GAME_WORLD, /* into a large target before the scene is done */
	GFX_PASS_GAME_UI, /* after the scene is done: the interface */
	GFX_PASS_GAME_OTHER, /* the rest: small targets, probes */
	GFX_PASS_POST_FOG, /* modern fog, and the fog volume with shafts off */
	/*
	 * Shadow zone's parts, already in it: its vertex stage, the gap before
	 * its fragment stage starts, and that stage. In that order.
	 */
	GFX_PASS_SHADOW_VERTS,
	GFX_PASS_SHADOW_GAP,
	GFX_PASS_SHADOW_PIXELS,
	GFX_NPASSES
};
/* timing is on: FFXI_PROFILE=1, or /fx prof */
int gfx_pass_timing_on(void);
/* one pass's GPU time; frame GPU time is the command buffers' spans summed */
void gfx_pass_add(int pass, uint64_t ns);
void gfx_pass_gpu(uint64_t ns);
/* all of a frame's timestamps were added */
void gfx_pass_frame(void);
/*
 * From Present. Every two seconds, moves the averages to gfx_pass_report, and
 * to the log when profiling.
 */
void gfx_pass_tick(void);
