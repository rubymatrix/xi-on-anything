/*
 * One upscaler interface for every back end. The shared code here owns the
 * jitter, the mip bias and the history resets. A back end supplies one
 * struct gfx_upscaler per method and owns only the vendor call and its
 * motion pass.
 */
#ifndef GFX_UPSCALE_H
#define GFX_UPSCALE_H

#include <stdint.h>

#include "../gfx.h"

enum gfx_up_kind {
	GFX_UP_NONE,
	GFX_UP_BILINEAR,
	GFX_UP_SPATIAL,
	GFX_UP_TEMPORAL
};

/* What a scaler is made for. It is made again when this changes. */
struct gfx_up_desc {
	uint32_t max_in_w, max_in_h;
	uint32_t out_w, out_h;
	int hdr; /* colour is linear light past 1 */
	int reactive; /* a reactive mask will be given */
};

struct gfx_up_frame {
	GfxTex *color, *depth, *motion, *reactive, *out;
	uint32_t in_w, in_h; /* this frame's content size */
	float jitter[2]; /* as the scaler takes it, input pixels */
	float mv_scale[2]; /* motion units to input pixels */
	float sharpness; /* 0..1 */
	float exposure; /* 0: the scaler finds it */
	float dt_ms, near_z, far_z, fov_y;
	int reset;
};

struct gfx_upscaler {
	const char *name;
	enum gfx_up_kind kind;
	int (*supported)(void);
	int (*create)(const struct gfx_up_desc *d);
	void (*run)(const struct gfx_up_frame *f);
	void (*destroy)(void);
};

/* Once a frame, before the world is drawn: the jitter and mip bias. */
void gfx_up_begin_frame(float render_scale, enum gfx_up_kind kind);
/* Where this frame's world is drawn in its pixel, x right, y down. */
void gfx_up_jitter(float out[2]);
/* The same offset with the sign the temporal scaler takes. */
void gfx_up_scaler_jitter(float out[2]);
/* The world textures' mip bias: log2 of the render scale under temporal. */
float gfx_up_mip_bias(void);
/* Drops the temporal history at the next frame. Logged with the reason. */
void gfx_up_reset(const char *why);
/* Whether a reset is due, once a frame. Clears it. */
int gfx_up_take_reset(void);

/* Test switches, read once from the environment. */
int gfx_up_jitter_test(void); /* FFXI_UP_JITTER_TEST: a checker */
int gfx_up_sanitize(void); /* FFXI_UP_SANITIZE: clamp the input */
int gfx_up_show_input(void); /* FFXI_FX_DEBUG=upin: bad input in magenta */

#endif
