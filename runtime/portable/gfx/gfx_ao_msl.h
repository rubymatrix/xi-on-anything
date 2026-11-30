/*
 * The shading side of the scene renderer's ambient occlusion, used by the zone
 * and character shaders. gfx_ao_metal.inc makes the occlusion. gfx_metal.m
 * includes this ahead of those shaders.
 */
#pragma once

/*
 * AU holds the last occlusion made:
 *   pvp  view-projection it was made with. D3D row-major, so pvp * p in
 *        MSL is D3D's p * VP.
 *   vp   viewport size in pixels (x, y), and the share of the texture
 *        it fills (z, w).
 *   k    zone strength, character strength, debug, depth tolerance.
 *
 * ao_at returns the occlusion at a point, where pc is last frame's pvp * world
 * position. It does a bilinear gather of the half-size texture (x is the
 * occlusion, y the distance it was made at). Each tap is weighted by how close
 * its distance is to the point's. That keeps a character's occlusion off the
 * ground behind it, and gives none to areas new to the view. Returns 1 where
 * nothing matches.
 */
#define AO_MSL                                                                                                                                               \
	"struct AU { float4x4 pvp; float4 vp; float4 k; };\n"                                                                                                \
	"static float ao_at(constant AU& A, texture2d<float> ao, float4 pc) {\n"                                                                             \
	"  if (pc.w <= 1e-4) return 1.0;\n"                                                                                                                  \
	"  float2 uv = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);\n"                                                                          \
	"  if (any(uv <= 0.0) || any(uv >= 1.0)) return 1.0;\n"                                                                                              \
	"  float2 tc = uv * A.vp.zw;\n"                                                                                                                      \
	"  float2 sz = float2(ao.get_width(), ao.get_height()), t = tc * sz - 0.5, f = fract(t);\n"                                                          \
	"  constexpr sampler ns(coord::normalized, filter::nearest, address::clamp_to_edge);\n"                                                              \
	"  float2 g = (floor(t) + 1.0) / sz;\n"                                                                                                              \
	"  float4 o = ao.gather(ns, g, int2(0), component::x), d = ao.gather(ns, g, int2(0), component::y);\n" /* gather's order: (0,1) (1,1) (1,0) (0,0) */ \
	"  float4 w = float4((1.0 - f.x) * f.y, f.x * f.y, f.x * (1.0 - f.y), (1.0 - f.x) * (1.0 - f.y));\n"                                                 \
	"  w *= saturate(1.0 - abs(d - pc.w) / (A.k.w * pc.w));\n"                                                                                           \
	"  float ws = w.x + w.y + w.z + w.w;\n"                                                                                                              \
	"  return ws > 1e-3 ? dot(o, w) / ws : 1.0;\n"                                                                                                       \
	"}\n"
