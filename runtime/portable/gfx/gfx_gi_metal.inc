/*
 * --- Scene renderer bounce light (gfx_gi_zone, gfx_gi_frame, gfx.h) ---
 *
 * gfx_metal.m includes this after the scene renderer's shadows (it reads their
 * zone layer) and before the zone draws. The shading side, GI_MSL, is in
 * gfx_gi_msl.h.
 *
 * A grid of light probes around the camera (a cut-down DDGI). Each probe stores
 * incoming light from all directions as two small octahedral maps in two
 * atlases:
 * - irradiance (cosine-weighted, 6x6 texels), with the share of rays that
 *   reached the sky in alpha;
 * - hit distance and its square (14x14). Shading uses it to stop a probe
 *   behind a wall from lighting the room (Chebyshev test, as in variance
 *   shadow maps).
 *
 * Probes trace against the zone. At load, every static instance's coarsest
 * model is flattened into one world-space triangle list and built into one
 * acceleration structure (gi_flatten). Each triangle gets an albedo (its
 * texture at its center, coarse, times vertex color, times 2 for MODULATE2X)
 * and a normal facing the way its vertex normals do.
 *
 * Each frame a share of the probes (1 in stride) casts rays. A hit is lit by
 * the sun and moon (one shadow ray each), the light pool's lamps (no shadow)
 * and, for later bounces, the probes themselves. A ray that reaches the sky
 * brings no light, since the game's ambient stands in for the sky, but counts
 * toward the sky share. Results blend into the maps with hysteresis. A probe
 * whose rays mostly hit backfaces is inside geometry and is not used.
 *
 * The grid follows the camera in whole cells. Each probe's storage slot is
 * fixed by its world cell (mod grid size), so a probe that stays in the grid is
 * never moved or retraced. Incoming cells are cleared (gi_scroll) and unused
 * until first traced. Each frame traces up to twice the round robin's share of
 * untraced probes before it, so a new area lights within a few frames.
 *
 * The zone and characters add probe irradiance where they add ambient (times
 * vertex color). With scene_gi_sky they also darken the ambient by the sky
 * share. Lookup is per vertex, since bounce light is smooth and per pixel costs
 * about 1 ms at 1080p in the zone pass. Scene 2 at quality 3 looks up per
 * pixel.
 */

#define GI_IRR 6 /* irradiance map texels across, inside the border */
#define GI_DIS 14 /* distance map texels across */

static const char GI_KERNELS_MSL[] =
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"using namespace metal::raytracing;\n" GI_MSL
	"struct GL { float4 pos, diffuse, ambient, att; };\n" /* GfxWorldLight */
	/* shadow uniforms (ShU, SH in SHADOW_MSL) */
	"struct SH { float4x4 m[4]; float4 cas[4]; float4 cbox[4]; float4 dir; float4 cam; float4 info; float4x4 cm[4];\n"
	"            float4 ctx; float4 pk; float4 sdir; };\n"
	/*
	 * Sun or moon shadow at X (normal n) from the zone's cascades, one
	 * texel read. 1 lit, 0 shadowed, -1 outside the cascades (use a ray).
	 */
	"static float gi_cascade(constant SH& S, depth2d_array<float> zm, float3 X, float3 n) {\n"
	"  float d = length(X - S.cam.xyz);\n"
	"  for (uint c = 0; c < uint(S.info.x); ++c) {\n"
	"    if (S.cas[c].w == 0.0 || d > S.cas[c].x) continue;\n"
	"    float t = S.cas[c].y;\n"
	"    float4 h = S.m[c] * float4(X + n * (2.0 * t) + S.sdir.xyz * t, 1.0);\n"
	"    if (abs(h.x) > 0.99 || abs(h.y) > 0.99) continue;\n"
	"    float w = float(zm.get_width());\n"
	"    uint2 px = uint2(clamp(float2(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5) * w, 0.0, w - 1.0));\n"
	"    return h.z <= zm.read(px, c) ? 1.0 : 0.0;\n"
	"  }\n"
	"  return -1.0;\n"
	"}\n"
	"struct FI { float4x4 world, inv; uint first, count, prim, tri; uint flags, level, pad0, pad1; };\n"
	/*
	 * Flattened zone: triangle t of an item in world space, with albedo and
	 * normal. The normal faces the way the vertex normals do, with the
	 * corners reordered to match. flags: 1 textured, 2 two-sided.
	 */
	"kernel void gi_flatten(device const uchar* vb [[buffer(0)]], constant FI& I [[buffer(1)]],\n"
	"                       device packed_float3* pos [[buffer(2)]], device uint2* attr [[buffer(3)]],\n"
	"                       texture2d<float> tx [[texture(0)]], uint t [[thread_position_in_grid]]) {\n"
	"  if (t >= I.count) return;\n"
	"  constexpr sampler rs(coord::normalized, filter::linear, mip_filter::linear, address::repeat);\n"
	"  uint v0 = I.first + (I.prim == 5u ? t : 3u * t), vi[3] = { v0, v0 + 1u, v0 + 2u };\n"
	/* odd triangles of a strip wind the other way */
	"  if (I.prim == 5u && (t & 1u)) { vi[0] = v0 + 1u; vi[1] = v0; }\n"
	"  float3 p[3], n = float3(0.0);\n"
	"  float4 vc = float4(0.0), tc = float4(0.0);\n"
	"  float2 uvc = float2(0.0);\n"
	"  for (int k = 0; k < 3; ++k) {\n"
	"    device const uchar* v = vb + vi[k] * 36u;\n"
	"    device const float* f = (device const float*)v;\n"
	"    p[k] = (I.world * float4(f[0], f[1], f[2], 1.0)).xyz;\n"
	"    n += (float4(f[3], f[4], f[5], 0.0) * I.inv).xyz;\n"
	"    uchar4 c = *(device const uchar4*)(v + 24);\n"
	"    vc += float4(c.z, c.y, c.x, c.w) / 255.0;\n"
	"    float2 uv = float2(f[7], f[8]);\n"
	"    uvc += uv;\n"
	"    if (I.flags & 1u) tc += tx.sample(rs, uv, level(float(I.level)));\n"
	"  }\n"
	"  uvc /= 3.0;\n"
	"  if (I.flags & 1u) tc = (tc + tx.sample(rs, uvc, level(float(I.level)))) * 0.25;\n"
	"  else tc = float4(0.5);\n"
	"  vc /= 3.0;\n"
	"  float3 fn = cross(p[1] - p[0], p[2] - p[0]);\n"
	"  if (dot(fn, n) < 0.0) { float3 x = p[1]; p[1] = p[2]; p[2] = x; fn = -fn; }\n"
	"  float fl = length(fn);\n"
	/* degenerate triangle that no ray hits */
	"  if (!(fl > 1e-12)) p[1] = p[2] = p[0];\n"
	"  fn = fl > 1e-12 ? fn / fl : float3(0.0, -1.0, 0.0);\n"
	"  uint o = I.tri + t;\n"
	"  pos[3u * o] = packed_float3(p[0]);\n"
	"  pos[3u * o + 1u] = packed_float3(p[1]);\n"
	"  pos[3u * o + 2u] = packed_float3(p[2]);\n"
	"  float3 alb = min(2.0 * tc.rgb * vc.rgb, float3(0.9));\n"
	"  attr[o] = uint2(pack_float_to_unorm4x8(float4(alb, float(I.flags & 2u) / 255.0)),\n"
	"                  pack_float_to_unorm2x16(gi_oct(fn) * 0.5 + 0.5));\n"
	"}\n"
	/* probe l's world cell */
	"static int3 gi_cell(constant GU& G, uint l) {\n"
	"  int3 s = int3(int(l) % G.dims.x, (int(l) / G.dims.x) % G.dims.y, int(l) / (G.dims.x * G.dims.y));\n"
	"  return G.base.xyz + gi_slot(G, s - G.base.xyz);\n"
	"}\n"
	/*
	 * Ray r of n: a spherical Fibonacci direction, turned by this update's
	 * rotation.
	 */
	"static float3 gi_ray(constant GU& G, uint r) {\n"
	"  float n = float(G.n.x), z = 1.0 - (2.0 * float(r) + 1.0) / n, s = sqrt(saturate(1.0 - z * z));\n"
	"  float ph = 6.2831853 * fract(float(r) * 0.6180340);\n"
	"  return normalize((G.rot * float4(cos(ph) * s, sin(ph) * s, z, 0.0)).xyz);\n"
	"}\n"
	/*
	 * Cells new to the grid: cleared, unused until traced. Every untraced
	 * probe goes on the new-probe list (NL, see gi_new_args).
	 */
	"kernel void gi_scroll(constant GU& G [[buffer(0)]], device uint* PS [[buffer(1)]], device int4* PC [[buffer(2)]],\n"
	"                      device atomic_uint* NL [[buffer(8)]], uint l [[thread_position_in_grid]]) {\n"
	"  if (l >= uint(G.dims.w)) return;\n"
	"  int3 c = gi_cell(G, l);\n"
	"  if (any(PC[l].xyz != c) || PC[l].w == 0) { PC[l] = int4(c, 1); PS[l] = 0u; }\n"
	"  if ((PS[l] & 1u) == 0u) {\n"
	"    uint i = atomic_fetch_add_explicit(NL, 1u, memory_order_relaxed);\n"
	"    atomic_store_explicit(NL + 16u + i, l, memory_order_relaxed);\n"
	"  }\n"
	"}\n"
	/*
	 * After gi_scroll: takes up to X.y probes from the list for this
	 * frame, writes the indirect arguments for their trace (X.z groups of
	 * rays a probe) and maps, and empties the list for the next frame.
	 * NL words: 0 the count, 1 last frame's count (the CPU reads it), 2
	 * probes taken, 4-6 and 8-10 the arguments, 16 on the list.
	 */
	"kernel void gi_new_args(constant uint4& X [[buffer(7)]], device uint* NL [[buffer(8)]],\n"
	"                        uint t [[thread_position_in_grid]]) {\n"
	"  if (t != 0u) return;\n"
	"  uint n = NL[0], m = min(n, X.y);\n"
	"  NL[0] = 0u; NL[1] = n; NL[2] = m;\n"
	"  NL[4] = X.z; NL[5] = m; NL[6] = 1u;\n"
	"  NL[8] = m; NL[9] = 1u; NL[10] = 1u;\n"
	"}\n"
	/*
	 * Ray r of probe l. Returns light (rgb) and distance (a; < 0 for a
	 * backface, 1e4 for sky).
	 */
	"static float4 gi_shoot(constant GU& G, const device uint* PS, device const uint2* attr, constant GL* LT,\n"
	"                       primitive_acceleration_structure as, constant SH& S, texture2d<float> ir,\n"
	"                       texture2d<float> ds, depth2d_array<float> zm, uint r, uint l) {\n"
	"  float3 o = float3(gi_cell(G, l)) * G.org.w, d = gi_ray(G, r);\n"
	"  intersector<triangle_data> is;\n"
	"  is.assume_geometry_type(geometry_type::triangle);\n"
	"  is.force_opacity(forced_opacity::opaque);\n"
	"  ray ry(o, d, 0.0, G.tr.x);\n"
	"  auto h = is.intersect(ry, as);\n"
	"  float4 res = float4(0.0, 0.0, 0.0, 1e4);\n"
	"  if (h.type != intersection_type::none) {\n"
	"    uint2 at = attr[h.primitive_id];\n"
	"    float4 alb = unpack_unorm4x8_to_float(at.x);\n"
	"    float3 n = gi_unoct(unpack_unorm2x16_to_float(at.y) * 2.0 - 1.0);\n"
	"    float t = h.distance;\n"
	"    res = float4(0.0, 0.0, 0.0, -t);\n"
	/* two-sided: lit from the side the ray came from */
	"    if (dot(n, d) > 0.0 && alb.a > 0.0) n = -n;\n"
	"    if (dot(n, d) <= 0.0) {\n"
	"      float3 X = o + d * t + n * 0.05;\n"
	"      float3 E = G.amb.rgb * G.tr.w;\n"
	"      intersector<triangle_data> sh;\n"
	"      sh.assume_geometry_type(geometry_type::triangle);\n"
	"      sh.force_opacity(forced_opacity::opaque);\n"
	"      sh.accept_any_intersection(true);\n"
	"      for (int k = 0; k < 2; ++k) {\n"
	"        float4 L = k ? G.sun2_dir : G.sun_dir;\n"
	"        float nl = dot(n, L.xyz);\n"
	"        if (L.w <= 0.0 || nl <= 0.0) continue;\n"
	"        float v = G.org.y > 0.5 && dot(L.xyz, S.dir.xyz) > 0.98 ? gi_cascade(S, zm, X, n) : -1.0;\n"
	"        if (v < 0.0) { ray sr(X, L.xyz, 0.0, 2000.0); v = sh.intersect(sr, as).type == intersection_type::none ? 1.0 : 0.0; }\n"
	"        E += (k ? G.sun2_col.rgb : G.sun_col.rgb) * (nl * v);\n"
	"      }\n"
	"      for (uint i = 0; i < G.n.w; ++i) {\n"
	"        GL l = LT[i];\n"
	"        float3 v = l.pos.xyz - X;\n"
	"        float dist = length(v);\n"
	"        if (dist >= l.pos.w) continue;\n"
	"        float q = dist / l.pos.w, win = saturate(1.0 - q * q * q * q);\n" /* the range's edge, smoothed */
	"        float a = win * win / max(l.att.x + l.att.y * dist + l.att.z * dist * dist, 1e-6);\n"
	"        E += l.ambient.rgb * a + l.diffuse.rgb * a * max(dot(n, v / max(dist, 1e-6)), 0.0);\n"
	"      }\n"
	"      if (G.tr.z > 0.0) E += gi_at(G, PS, ir, ds, X, n).rgb * G.tr.z;\n" /* the bounces before */
	"      res = float4(alb.rgb * E, t);\n"
	"    }\n"
	"  }\n"
	"  return res;\n"
	"}\n"
	/* ray id.x of this update's probe id.y */
	"kernel void gi_trace(constant GU& G [[buffer(0)]], const device uint* PS [[buffer(1)]],\n"
	"                     device const uint2* attr [[buffer(2)]], constant GL* LT [[buffer(3)]], device float4* RB [[buffer(4)]],\n"
	"                     primitive_acceleration_structure as [[buffer(5)]], constant SH& S [[buffer(6)]],\n"
	"                     texture2d<float> ir [[texture(0)]], texture2d<float> ds [[texture(1)]],\n"
	"                     depth2d_array<float> zm [[texture(2)]], uint2 id [[thread_position_in_grid]]) {\n"
	"  uint r = id.x, u = id.y, l = u * G.n.y + G.n.z;\n"
	"  if (r >= G.n.x || l >= uint(G.dims.w)) return;\n"
	"  RB[u * G.n.x + r] = gi_shoot(G, PS, attr, LT, as, S, ir, ds, zm, r, l);\n"
	"}\n"
	/* ray id.x of the new-probe list's probe id.y */
	"kernel void gi_trace_new(constant GU& G [[buffer(0)]], const device uint* PS [[buffer(1)]],\n"
	"                         device const uint2* attr [[buffer(2)]], constant GL* LT [[buffer(3)]],\n"
	"                         device float4* RB [[buffer(4)]], primitive_acceleration_structure as [[buffer(5)]],\n"
	"                         constant SH& S [[buffer(6)]], device const uint* NL [[buffer(8)]],\n"
	"                         texture2d<float> ir [[texture(0)]], texture2d<float> ds [[texture(1)]],\n"
	"                         depth2d_array<float> zm [[texture(2)]], uint2 id [[thread_position_in_grid]]) {\n"
	"  uint r = id.x, u = id.y;\n"
	"  if (r >= G.n.x || u >= NL[2]) return;\n"
	"  RB[u * G.n.x + r] = gi_shoot(G, PS, attr, LT, as, S, ir, ds, zm, r, NL[16u + u]);\n"
	"}\n"
	/*
	 * Builds a probe's map (TS texels a side, plus a one-texel border) from
	 * its rays: texel tid of update slot gid. The border copies the inside
	 * as the octahedron folds, so bilinear lookups wrap across edges. dis
	 * selects the distance map (mean and square, sharp weights), else
	 * irradiance (cosine-weighted, plus sky share). The irradiance pass
	 * also marks the probe traced, and marks it inside geometry when a
	 * quarter of its rays hit backfaces.
	 *
	 * PS bits 8 up count a probe's updates. A probe with none takes its
	 * rays as they are. After that the blend is a plain mean of its
	 * updates until that mean weighs the past less than the hysteresis
	 * does, so a new probe settles in a few updates, not dozens. The
	 * warm-up's early passes (org.z) leave the count at 0.
	 *
	 * Where an irradiance texel's brightness changes more than 2x either
	 * way, it moves at least halfway (X.x 1). A lamp lit or a door opened
	 * then shows in an update or two, while small noise stays damped.
	 *
	 * lst takes the probes from the new-probe list instead of the phase.
	 */
	"template <int TS, bool dis, bool lst>\n"
	"static void gi_blend(constant GU& G, device uint* PS, device const float4* RB, constant uint4& X,\n"
	"                     device const uint* NL, texture2d<float, access::read_write> m, uint2 tid, uint2 gid,\n"
	"                     threadgroup float4* tg) {\n"
	"  const int N = TS - 2;\n"
	"  uint u = gid.x, l = u * G.n.y + G.n.z;\n"
	"  if (lst) l = u < NL[2] ? NL[16u + u] : 0xffffffffu;\n"
	"  if (l >= uint(G.dims.w)) return;\n"
	"  int3 s = int3(int(l) % G.dims.x, (int(l) / G.dims.x) % G.dims.y, int(l) / (G.dims.x * G.dims.y));\n"
	"  uint2 org = uint2(uint(s.x + G.dims.x * s.y), uint(s.z)) * uint(TS);\n"
	"  uint cnt = PS[l] >> 8;\n"
	"  float h = min(G.tr.y, float(cnt) / float(cnt + 1u));\n"
	"  if (tid.x >= 1u && tid.y >= 1u && tid.x <= uint(N) && tid.y <= uint(N)) {\n"
	"    float3 dir = gi_unoct(((float2(tid) - 0.5) / float(N)) * 2.0 - 1.0);\n"
	"    float4 sum = float4(0.0);\n"
	"    float ws = 0.0;\n"
	"    for (uint r = 0; r < G.n.x; ++r) {\n"
	"      float4 R = RB[u * G.n.x + r];\n"
	"      float c = max(dot(dir, gi_ray(G, r)), 0.0);\n"
	"      if (dis) {\n"
	"        float w = pow(c, 50.0), dd = min(abs(R.w), G.tr.x);\n"
	"        sum += float4(dd, dd * dd, 0.0, 0.0) * w;\n"
	"        ws += w;\n"
	"      } else {\n"
	"        if (R.w < 0.0) continue;\n" /* backfaces bring nothing */
	"        sum += float4(R.rgb, R.w >= 1e3 ? 1.0 : 0.0) * c;\n"
	"        ws += c;\n"
	"      }\n"
	"    }\n"
	"    float4 nv = ws > 1e-6 ? sum / ws : float4(0.0);\n"
	"    float4 old = m.read(org + tid);\n"
	"    float hh = h;\n"
	"    if (!dis && (X.x & 1u) != 0u) {\n"
	"      const float3 lw = float3(0.2126, 0.7152, 0.0722);\n"
	"      float a = dot(nv.rgb, lw) + 0.01, b = dot(old.rgb, lw) + 0.01;\n"
	"      if (max(a, b) > 2.0 * min(a, b)) hh = min(h, 0.5);\n"
	"    }\n"
	"    tg[tid.y * TS + tid.x] = cnt == 0u ? nv : mix(nv, old, hh);\n"
	"  }\n"
	"  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
	"  uint x = tid.x, y = tid.y, e = uint(TS - 1);\n"
	"  uint sx = x, sy = y;\n"
	"  if ((x == 0u || x == e) && (y == 0u || y == e)) sx = x == 0u ? uint(N) : 1u, sy = y == 0u ? uint(N) : 1u;\n"
	"  else if (y == 0u || y == e) sx = e - x, sy = y == 0u ? 1u : uint(N);\n"
	"  else if (x == 0u || x == e) sx = x == 0u ? 1u : uint(N), sy = e - y;\n"
	"  m.write(tg[sy * TS + sx], org + tid);\n"
	"  if (!dis && x == 0u && y == 0u) {\n"
	"    uint bf = 0u;\n"
	"    for (uint r = 0; r < G.n.x; ++r) bf += RB[u * G.n.x + r].w < 0.0 ? 1u : 0u;\n"
	"    uint nc = min(cnt + (G.org.z > 0.5 ? 0u : 1u), 255u);\n"
	"    PS[l] = 1u | (bf * 4u > G.n.x ? 2u : 0u) | (nc << 8);\n"
	"  }\n"
	"}\n"
	"#define GI_BLEND(name, TS, dis, lst)\\\n"
	"kernel void name(constant GU& G [[buffer(0)]], device uint* PS [[buffer(1)]], device const float4* RB [[buffer(4)]],\\\n"
	"                 constant uint4& X [[buffer(7)]], device const uint* NL [[buffer(8)]],\\\n"
	"                 texture2d<float, access::read_write> m [[texture(0)]], uint2 tid [[thread_position_in_threadgroup]],\\\n"
	"                 uint2 gid [[threadgroup_position_in_grid]]) {\\\n"
	"  threadgroup float4 tg[TS * TS];\\\n"
	"  gi_blend<TS, dis, lst>(G, PS, RB, X, NL, m, tid, gid, tg);\\\n"
	"}\n"
	"GI_BLEND(gi_blend_irr, 8, false, false)\n"
	"GI_BLEND(gi_blend_dis, 16, true, false)\n"
	"GI_BLEND(gi_blend_irr_new, 8, false, true)\n"
	"GI_BLEND(gi_blend_dis_new, 16, true, true)\n";

/* GU of GI_MSL */
typedef struct GiU {
	/*
	 * org: x 1 for per-pixel lookup (scene 2), y 1 when the shadows' zone
	 * layer exists, z 1 for a warm-up pass that does not count, w world
	 * units between probes.
	 */
	float org[4];
	int32_t base[4]; /* lowest cell (world cells); w 1 if grid exists */
	int32_t dims[4]; /* cells each way; w all of them */
	float k[4]; /* strength, sky share on ambient, debug, normal offset */
	float inv[4]; /* 1 / atlas sizes: irradiance w, h, distance w, h */
	float tr[4]; /* reach, hysteresis, bounce weight, hit ambient weight */
	uint32_t n[4]; /* rays per probe, trace 1 in n, update phase, lamps */
	float sun_dir[4], sun_col[4], sun2_dir[4], sun2_col[4], amb[4];
	float rot[16]; /* this update's ray rotation (columns) */
} GiU;

static struct {
	int tried;
	id<MTLLibrary> lib;
	id<MTLComputePipelineState> flatten, scroll, trace, birr, bdis;
	id<MTLComputePipelineState> args, trace_new, birr_new, bdis_new;
	/* the zone */
	id<MTLBuffer> pos, attr;
	id<MTLAccelerationStructure> as;
	uint32_t ntri;
	/* the probes */
	id<MTLTexture> irr, dis;
	id<MTLBuffer> ps, pc, rb;
	id<MTLBuffer> nl; /* the new-probe list (gi_new_args) */
	int clear; /* clear PS and PC on the GPU in the next update */
	uint32_t quality, stride;
	uint64_t updated; /* frame each was last traced */
	uint32_t phase;
	uint32_t seed;
	int warm; /* trace every probe before the next frame draws */
	int32_t last[3]; /* the grid's lowest cell when last traced */
	int on; /* this batch's zone and characters use bounce light */
	GiU u;
} g_gi;

/* new-probe list words (gi_new_args): trace and map arguments, the list */
#define GI_NL_TRACE 4
#define GI_NL_MAPS 8
#define GI_NL_LIST 16

/* Debug switches that turn a fix off for A/B checks. Each is off unless set. */
enum {
	GI_CPU_CLEAR = 1, /* FFXI_GI_CPU_CLEAR: clear the probes on the CPU */
	GI_NO_NEW_FIRST = 2, /* FFXI_GI_NO_NEW_FIRST: no new-probe pass */
	GI_FIXED_HYST = 4, /* FFXI_GI_FIXED_HYST: hysteresis not by rate */
	GI_NO_FAST_BLEND = 8, /* FFXI_GI_NO_FAST_BLEND: no cap on big changes */
	GI_NO_GAP_WARM = 16, /* FFXI_GI_NO_GAP_WARM: no warm-up after a gap */
	GI_ZONE_WAIT = 32, /* FFXI_GI_ZONE_WAIT: wait for the zone's build */
};

static unsigned gi_off(void)
{
	static const char *const names[] = {
		"FFXI_GI_CPU_CLEAR",   "FFXI_GI_NO_NEW_FIRST",
		"FFXI_GI_FIXED_HYST",  "FFXI_GI_NO_FAST_BLEND",
		"FFXI_GI_NO_GAP_WARM", "FFXI_GI_ZONE_WAIT",
	};
	static int got;
	static unsigned m;

	if (got)
		return m;
	got = 1;
	for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) {
		const char *v = getenv(names[i]);

		if (v && *v && strcmp(v, "0")) {
			m |= 1u << i;
			fprintf(stderr,
				"[recomp] gfx: scene bounce light: %s set\n",
				names[i]);
		}
	}
	return m;
}

static int gi_init(void)
{
	if (g_gi.tried)
		return g_gi.trace != nil;
	g_gi.tried = 1;
	if (![g_dev supportsFamily:MTLGPUFamilyApple6] ||
	    !g_dev.supportsRaytracing ||
	    g_dev.readWriteTextureSupport < MTLReadWriteTextureTier2) {
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: this GPU has no ray queries or read-write textures\n");
		return 0;
	}
	g_gi.lib = compile(GI_KERNELS_MSL);
	if (!g_gi.lib)
		return 0;
	id<MTLComputePipelineState> *pp[9] = { &g_gi.flatten,	&g_gi.scroll,
					       &g_gi.trace,	&g_gi.birr,
					       &g_gi.bdis,	&g_gi.args,
					       &g_gi.trace_new, &g_gi.birr_new,
					       &g_gi.bdis_new };
	NSString *names[9] = { @"gi_flatten",	   @"gi_scroll",
			       @"gi_trace",	   @"gi_blend_irr",
			       @"gi_blend_dis",	   @"gi_new_args",
			       @"gi_trace_new",	   @"gi_blend_irr_new",
			       @"gi_blend_dis_new" };
	for (int i = 0; i < 9; ++i) {
		NSError *err = nil;
		id<MTLFunction> fn = [g_gi.lib newFunctionWithName:names[i]];
		*pp[i] =
			fn ? [made(FX_MADE_PIPELINE, "GI")
				     newComputePipelineStateWithFunction:fn
								   error:&err] :
			     nil;
		[fn release];
		if (!*pp[i]) {
			__atomic_fetch_add(&g_failures, 1, __ATOMIC_RELAXED);
			fprintf(stderr,
				"[recomp] gfx: scene bounce light: %s failed: %s\n",
				[names[i] UTF8String],
				err ? [[err localizedDescription] UTF8String] :
				      "?");
			g_gi.trace = nil;
			return 0;
		}
	}
	return 1;
}

/* a compute pass times itself (ts_mark for compute) */
static void gi_ts_mark(MTLComputePassDescriptor *cp, int pass)
{
	frame_begin();
	if (g_ts_n >= TS_MAX)
		return;
	id<MTLCounterSampleBuffer> b = ts_buffer();
	if (!b)
		return;
	MTLComputePassSampleBufferAttachmentDescriptor *a =
		cp.sampleBufferAttachments[0];
	a.sampleBuffer = b;
	a.startOfEncoderSampleIndex = 2 * g_ts_n;
	a.endOfEncoderSampleIndex = 2 * g_ts_n + 1;
	g_ts_cb[g_frame][g_ts_n] = g_ts_cbid;
	g_ts_pass[g_frame][g_ts_n++] = (uint8_t)pass;
}

/* An acceleration structure encoder on cb, timed as pass when it can be. */
static id<MTLAccelerationStructureCommandEncoder>
gi_as_enc(id<MTLCommandBuffer> cb, int pass)
{
	id<MTLCounterSampleBuffer> b;

	frame_begin();
	b = g_ts_n < TS_MAX ? ts_buffer() : nil;
	if (!b)
		return [cb accelerationStructureCommandEncoder];
	if (@available(macOS 13.0, iOS 16.0, *)) {
		MTLAccelerationStructurePassDescriptor *d =
			[MTLAccelerationStructurePassDescriptor
				accelerationStructurePassDescriptor];

		d.sampleBufferAttachments[0].sampleBuffer = b;
		d.sampleBufferAttachments[0].startOfEncoderSampleIndex =
			2 * g_ts_n;
		d.sampleBufferAttachments[0].endOfEncoderSampleIndex =
			2 * g_ts_n + 1;
		g_ts_cb[g_frame][g_ts_n] = g_ts_cbid;
		g_ts_pass[g_frame][g_ts_n++] = (uint8_t)pass;
		return [cb accelerationStructureCommandEncoderWithDescriptor:d];
	}
	return [cb accelerationStructureCommandEncoder];
}

/*
 * The zone's structure while the GPU builds and then compacts it. Frames go on
 * without bounce light meanwhile; gi_zone_poll picks the result up.
 */
static struct {
	id<MTLCommandBuffer> cb; /* the build, then the compaction */
	id<MTLAccelerationStructure> as, small; /* built; compacted */
	id<MTLBuffer> csz, scratch;
	uint32_t nitem, ntri, csize;
	NSUInteger full; /* the structure's size before compaction */
	uint64_t t0;
	double gpu, cpu; /* ms */
	int timed; /* its passes are timed: it is waited for */
} g_gi_pend;

static void gi_pend_drop(void)
{
	[g_gi_pend.cb release], [g_gi_pend.as release];
	[g_gi_pend.small release], [g_gi_pend.csz release];
	[g_gi_pend.scratch release];
	memset(&g_gi_pend, 0, sizeof g_gi_pend);
}

/* The build is done: use it, and start compacting it. */
static void gi_zone_built(void)
{
	id<MTLCommandBuffer> cc;
	id<MTLAccelerationStructureCommandEncoder> ce;

	g_gi_pend.gpu +=
		(g_gi_pend.cb.GPUEndTime - g_gi_pend.cb.GPUStartTime) * 1e3;
	[g_gi_pend.cb release], g_gi_pend.cb = nil;
	[g_gi_pend.scratch release], g_gi_pend.scratch = nil;
	/* The triangle corners are freed; the structure keeps its own copy. */
	[g_gi.pos release], g_gi.pos = nil;
	g_gi_pend.csize = *(const uint32_t *)[g_gi_pend.csz contents];
	[g_gi_pend.csz release], g_gi_pend.csz = nil;
	g_gi.as = g_gi_pend.as, g_gi_pend.as = nil;
	g_gi.ntri = g_gi_pend.ntri;
	/* Compacted, since the build size is only a bound. */
	if (!g_gi_pend.csize)
		return;
	g_gi_pend.small =
		[g_dev newAccelerationStructureWithSize:g_gi_pend.csize];
	if (!g_gi_pend.small)
		return;
	cc = [g_queue commandBuffer];
	ce = g_gi_pend.timed ? gi_as_enc(cc, GFX_PASS_GI) :
			       [cc accelerationStructureCommandEncoder];
	[ce copyAndCompactAccelerationStructure:g_gi.as
			toAccelerationStructure:g_gi_pend.small];
	[ce endEncoding];
	[cc commit];
	g_gi_pend.cb = [cc retain];
}

/* The compaction is done, or there was none: the zone's structure is final. */
static void gi_zone_done(void)
{
	if (g_gi_pend.cb) {
		g_gi_pend.gpu +=
			(g_gi_pend.cb.GPUEndTime - g_gi_pend.cb.GPUStartTime) *
			1e3;
		[g_gi.as release];
		g_gi.as = g_gi_pend.small, g_gi_pend.small = nil;
	}
	fprintf(stderr,
		"[recomp] gfx: scene bounce light: the zone's structure: %u items, %u triangles, %.1f MB (%.1f MB "
		"before compaction) + %.1f MB the triangles' colours and normals, GPU %.1f ms, %.1f ms on the game's "
		"thread, ready after %.1f ms\n",
		g_gi_pend.nitem, g_gi_pend.ntri,
		(double)(g_gi_pend.csize ? g_gi_pend.csize : g_gi_pend.full) /
			1048576.0,
		(double)g_gi_pend.full / 1048576.0,
		(double)g_gi_pend.ntri * 8.0 / 1048576.0, g_gi_pend.gpu,
		g_gi_pend.cpu, (double)(gfx_now_ns() - g_gi_pend.t0) / 1e6);
	gi_pend_drop();
}

/* Take the zone's structure once the GPU has built it (gfx_gi_frame). */
static void gi_zone_poll(void)
{
	if (!g_gi_pend.cb ||
	    g_gi_pend.cb.status < MTLCommandBufferStatusCompleted)
		return;
	if (g_gi_pend.cb.status == MTLCommandBufferStatusError) {
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: building the zone's structure failed\n");
		if (g_gi_pend.as)
			[g_gi.pos release], g_gi.pos = nil;
		gi_pend_drop();
		return;
	}
	if (g_gi_pend.as) {
		gi_zone_built();
		if (g_gi_pend.cb)
			return;
	}
	gi_zone_done();
}

void gfx_gi_zone(const GfxGiZone *z)
{
	if (!g_dev)
		return;
	@autoreleasepool {
		gi_pend_drop();
		[g_gi.as release], [g_gi.pos release], [g_gi.attr release];
		g_gi.as = nil, g_gi.pos = g_gi.attr = nil, g_gi.ntri = 0;
		g_gi.updated = 0;
		/*
		 * Retrace every probe. The clear goes in the next update's
		 * command buffer, so frames in flight still read whole probes.
		 */
		if (g_gi.ps && (gi_off() & GI_CPU_CLEAR))
			memset([g_gi.ps contents], 0, [g_gi.ps length]),
				memset([g_gi.pc contents], 0, [g_gi.pc length]);
		else
			g_gi.clear = 1;
		g_gi.warm = 1;
		if (!z || !z->nitem || !gi_init())
			return;
		uint64_t t0 = gfx_now_ns();
		uint32_t ntri = 0;
		for (uint32_t i = 0; i < z->nitem; ++i)
			if (z->item[i].vb && z->item[i].inst < z->nworld)
				ntri += z->item[i].count;
		if (!ntri)
			return;
		g_gi.pos = [g_dev
			newBufferWithLength:(NSUInteger)ntri * 36
				    options:MTLResourceStorageModePrivate];
		g_gi.attr = [g_dev
			newBufferWithLength:(NSUInteger)ntri * 8
				    options:MTLResourceStorageModePrivate];
		if (!g_gi.pos || !g_gi.attr)
			return;
		/*
		 * Timed passes only when waited for. Otherwise the frame's
		 * timestamps may be read before the build is done.
		 */
		int timed = (gi_off() & GI_ZONE_WAIT) != 0;
		id<MTLCommandBuffer> cb = [g_queue commandBuffer];
		MTLComputePassDescriptor *fp =
			[MTLComputePassDescriptor computePassDescriptor];
		if (timed) {
			ts_apart(1); /* until the end: it waits for both */
			gi_ts_mark(fp, GFX_PASS_GI);
		}
		id<MTLComputeCommandEncoder> e =
			[cb computeCommandEncoderWithDescriptor:fp];
		[e setComputePipelineState:g_gi.flatten];
		[e setBuffer:g_gi.pos offset:0 atIndex:2];
		[e setBuffer:g_gi.attr offset:0 atIndex:3];
		struct {
			float world[16], inv[16];
			uint32_t first, count, prim, tri, flags, level, pad[2];
		} fi;
		uint32_t at = 0;
		for (uint32_t i = 0; i < z->nitem; ++i) {
			const GfxWorldItem *it = &z->item[i];
			if (!it->vb || it->inst >= z->nworld)
				continue;
			memcpy(fi.world, z->world + 16 * (size_t)it->inst, 64);
			memcpy(fi.inv, z->world_inv + 16 * (size_t)it->inst,
			       64);
			fi.first = it->first, fi.count = it->count,
			fi.prim = it->prim, fi.tri = at;
			fi.flags = (it->flags & GFX_WORLD_TWOSIDED) ? 2u : 0u,
			fi.level = 0;
			const GfxTex *t = it->tex;
			if (t && t->view) {
				fi.flags |= 1u;
				/*
				 * a mip about 8 texels across, when the chain
				 * is complete
				 */
				uint32_t lv = 0, w = t->w < t->h ? t->w : t->h;
				while (w > 8 && lv + 1 < t->levels)
					w >>= 1, ++lv;
				fi.level =
					t->levels > 1 && t->levels < 32 &&
							t->filled ==
								(1u
								 << t->levels) -
									1 ?
						lv :
						0;
				[e setTexture:t->view atIndex:0];
			}
			[e setBuffer:it->vb->b offset:0 atIndex:0];
			[e setBytes:&fi length:sizeof fi atIndex:1];
			[e dispatchThreads:MTLSizeMake(it->count, 1, 1)
				threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			at += it->count;
		}
		[e endEncoding];
		MTLAccelerationStructureTriangleGeometryDescriptor *g =
			[MTLAccelerationStructureTriangleGeometryDescriptor
				descriptor];
		g.vertexBuffer = g_gi.pos;
		g.vertexStride = 12;
		g.vertexFormat = MTLAttributeFormatFloat3;
		g.triangleCount = ntri;
		g.opaque = YES;
		MTLPrimitiveAccelerationStructureDescriptor *pd =
			[MTLPrimitiveAccelerationStructureDescriptor descriptor];
		pd.geometryDescriptors = @[g];
		MTLAccelerationStructureSizes sz =
			[g_dev accelerationStructureSizesWithDescriptor:pd];
		g_gi.as = [g_dev newAccelerationStructureWithSize:
					 sz.accelerationStructureSize];
		id<MTLBuffer> scratch = [g_dev
			newBufferWithLength:sz.buildScratchBufferSize
				    options:MTLResourceStorageModePrivate];
		if (!g_gi.as || !scratch) {
			ts_apart(0);
			[scratch release];
			[cb commit];
			[g_gi.as release], g_gi.as = nil;
			fprintf(stderr,
				"[recomp] gfx: scene bounce light: no room for the zone's structure (%u triangles)\n",
				ntri);
			return;
		}
		id<MTLBuffer> csz = [g_dev
			newBufferWithLength:4
				    options:MTLResourceStorageModeShared];
		id<MTLAccelerationStructureCommandEncoder> ae =
			timed ? gi_as_enc(cb, GFX_PASS_GI) :
				[cb accelerationStructureCommandEncoder];
		[ae buildAccelerationStructure:g_gi.as
				    descriptor:pd
				 scratchBuffer:scratch
			   scratchBufferOffset:0];
		[ae writeCompactedAccelerationStructureSize:g_gi.as
						   toBuffer:csz
						     offset:0];
		[ae endEncoding];
		[cb commit];
		g_gi_pend.cb = [cb retain], g_gi_pend.as = g_gi.as;
		g_gi_pend.csz = csz, g_gi_pend.scratch = scratch;
		g_gi_pend.nitem = z->nitem, g_gi_pend.ntri = ntri;
		g_gi_pend.full = sz.accelerationStructureSize;
		g_gi_pend.t0 = t0, g_gi_pend.timed = timed;
		g_gi.as = nil;
		g_gi_pend.cpu = (double)(gfx_now_ns() - t0) / 1e6;
		if (!timed)
			return;
		[cb waitUntilCompleted]; /* once per zone, while it loads */
		gi_zone_built();
		if (g_gi_pend.cb)
			[g_gi_pend.cb waitUntilCompleted];
		g_gi_pend.cpu = (double)(gfx_now_ns() - t0) / 1e6;
		gi_zone_done();
		ts_apart(0);
	}
}

/*
 * Grid for quality q: cells each way, world units between probes, rays per
 * probe, 1 in how many traced per frame, hysteresis. The hysteresis is set
 * for the preset's own rate and scaled for another, so light responds in the
 * same time at every rate.
 */
static void gi_preset(uint32_t q, int32_t d[3], float *sp, uint32_t *rays,
		      uint32_t *stride, float *hyst)
{
	uint32_t base;

	if (q >= 2)
		d[0] = 32, d[1] = 12, d[2] = 32, *sp = 3.0f, *rays = 64,
		*stride = 12, *hyst = 0.9f;
	else
		d[0] = 24, d[1] = 8, d[2] = 24, *sp = 4.0f, *rays = 32,
		*stride = 16, *hyst = 0.85f;
	base = *stride;
	if (g_fxs.scene_gi_rate >= 1.0f) /* the rate key wins */
		*stride = g_fxs.scene_gi_rate > 64.0f ?
				  64 :
				  (uint32_t)g_fxs.scene_gi_rate;
	if (!(gi_off() & GI_FIXED_HYST))
		*hyst = powf(*hyst, (float)*stride / (float)base);
}

static int gi_probes(uint32_t q)
{
	int32_t d[3];
	float sp, hyst;
	uint32_t rays, stride;
	gi_preset(q, d, &sp, &rays, &stride, &hyst);
	if (g_gi.irr && g_gi.quality == q && g_gi.stride == stride)
		return 1;
	[g_gi.irr release], [g_gi.dis release], [g_gi.ps release],
		[g_gi.pc release], [g_gi.rb release], [g_gi.nl release];
	g_gi.irr = g_gi.dis = nil, g_gi.ps = g_gi.pc = g_gi.rb = nil;
	g_gi.nl = nil;
	uint32_t np = (uint32_t)(d[0] * d[1] * d[2]);
	/* the new-probe pass traces up to twice the round robin's share */
	uint32_t nrb = 2 * ((np + stride - 1) / stride);
	for (int k = 0; k < 2; ++k) {
		uint32_t ts = k ? GI_DIS + 2 : GI_IRR + 2;
		MTLTextureDescriptor *td = [MTLTextureDescriptor
			texture2DDescriptorWithPixelFormat:
				k ? MTLPixelFormatRG16Float :
				    MTLPixelFormatRGBA16Float
						     width:(NSUInteger)(d[0] *
									d[1]) *
							   ts
						    height:(NSUInteger)d[2] * ts
						 mipmapped:NO];
		td.usage = MTLTextureUsageShaderRead |
			   MTLTextureUsageShaderWrite;
		td.storageMode = MTLStorageModePrivate;
		*(k ? &g_gi.dis : &g_gi.irr) =
			[made(FX_MADE_TEXTURE, "GI probes")
				newTextureWithDescriptor:td];
	}
	g_gi.ps = [g_dev newBufferWithLength:np * 4
				     options:MTLResourceStorageModeShared];
	g_gi.pc = [g_dev newBufferWithLength:np * 16
				     options:MTLResourceStorageModeShared];
	g_gi.rb = [g_dev newBufferWithLength:(NSUInteger)nrb * rays * 16
				     options:MTLResourceStorageModePrivate];
	g_gi.nl = [g_dev newBufferWithLength:(GI_NL_LIST + np) * 4
				     options:MTLResourceStorageModeShared];
	if (!g_gi.irr || !g_gi.dis || !g_gi.ps || !g_gi.pc || !g_gi.rb ||
	    !g_gi.nl)
		return 0;
	memset([g_gi.ps contents], 0, np * 4),
		memset([g_gi.pc contents], 0, np * 16);
	memset([g_gi.nl contents], 0, (GI_NL_LIST + np) * 4);
	g_gi.quality = q, g_gi.stride = stride, g_gi.updated = 0,
	g_gi.phase = 0, g_gi.warm = 1;
	fprintf(stderr,
		"[recomp] gfx: scene bounce light: %dx%dx%d probes %.1f apart, %u rays, 1 in %u a frame, %.1f MB\n",
		d[0], d[1], d[2], (double)sp, rays, stride,
		(double)((d[0] * d[1] * 8) * (d[2] * 8) * 8 +
			 (d[0] * d[1] * 16) * (d[2] * 16) * 4 + np * 24 +
			 nrb * rays * 16) /
			1048576.0);
	return 1;
}

static uint32_t gi_rand(void)
{
	g_gi.seed = g_gi.seed * 1664525u + 1013904223u;
	return g_gi.seed;
}

/* random rotation (random unit quaternion) into u->rot, as columns */
static void gi_rotation(float *m)
{
	float r[3];
	for (int i = 0; i < 3; ++i)
		r[i] = (float)(gi_rand() >> 8) / 16777216.0f;
	float a = sqrtf(1.0f - r[0]), b = sqrtf(r[0]), t1 = 6.2831853f * r[1],
	      t2 = 6.2831853f * r[2];
	float x = a * sinf(t1), y = a * cosf(t1), z = b * sinf(t2),
	      w = b * cosf(t2);
	float R[9] = { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w),
		       2 * (x * z + y * w),	2 * (x * y + z * w),
		       1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
		       2 * (x * z - y * w),	2 * (y * z + x * w),
		       1 - 2 * (x * x + y * y) };
	memset(m, 0, 64);
	for (int c = 0; c < 3; ++c)
		for (int rr = 0; rr < 3; ++rr)
			m[c * 4 + rr] = R[rr * 3 + c];
	m[15] = 1.0f;
}

/*
 * Passes over every probe when they start over (a new zone, a new grid, or a
 * jump of half the grid or more). Each pass adds a bounce, so the first frame
 * drawn has settled light instead of light that builds up over seconds. Only
 * the last pass counts as an update.
 */
#define GI_WARM 4

/* groups as given, or from the new-probe list's arguments at word at */
static void gi_dispatch(id<MTLComputeCommandEncoder> e, int list, int at,
			MTLSize groups, MTLSize tg)
{
	if (list)
		[e dispatchThreadgroupsWithIndirectBuffer:g_gi.nl
				     indirectBufferOffset:(NSUInteger)at * 4
				    threadsPerThreadgroup:tg];
	else
		[e dispatchThreadgroups:groups threadsPerThreadgroup:tg];
	[e memoryBarrierWithScope:MTLBarrierScopeBuffers |
				  MTLBarrierScopeTextures];
}

/*
 * One update of the probes in phase u->n[2], or of those taken from the
 * new-probe list: trace, then the distance and irradiance maps. Buffers 1 to 8
 * and texture 2 are bound already.
 */
static void gi_update(id<MTLComputeCommandEncoder> e, const GiU *u,
		      uint32_t slots, int list)
{
	uint32_t rays = u->n[0], tw = rays < 64 ? rays : 64;

	[e setBytes:u length:sizeof *u atIndex:0];
	[e setComputePipelineState:list ? g_gi.trace_new : g_gi.trace];
	[e setTexture:g_gi.irr atIndex:0];
	[e setTexture:g_gi.dis atIndex:1];
	gi_dispatch(e, list, GI_NL_TRACE,
		    MTLSizeMake((rays + tw - 1) / tw, slots, 1),
		    MTLSizeMake(tw, 1, 1));
	/* irradiance last: its pass marks the probes traced */
	[e setComputePipelineState:list ? g_gi.bdis_new : g_gi.bdis];
	[e setTexture:g_gi.dis atIndex:0];
	gi_dispatch(e, list, GI_NL_MAPS, MTLSizeMake(slots, 1, 1),
		    MTLSizeMake(GI_DIS + 2, GI_DIS + 2, 1));
	[e setComputePipelineState:list ? g_gi.birr_new : g_gi.birr];
	[e setTexture:g_gi.irr atIndex:0];
	gi_dispatch(e, list, GI_NL_MAPS, MTLSizeMake(slots, 1, 1),
		    MTLSizeMake(GI_IRR + 2, GI_IRR + 2, 1));
}

/*
 * For a frame trace: the probes in the grid's inner half (a quarter of it in
 * from each side) not traced for their cell, and those with fewer than 3
 * updates. PS and PC are shared; the GPU may be writing them.
 */
static void gi_trace_count(const GiU *u)
{
	const uint32_t *ps = (const uint32_t *)[g_gi.ps contents];
	const int32_t *pc = (const int32_t *)[g_gi.pc contents];
	const int32_t *d = u->dims, *b = u->base;
	uint32_t cold = 0, young = 0;

	for (int32_t z = d[2] / 4; z < d[2] - d[2] / 4; ++z)
		for (int32_t y = d[1] / 4; y < d[1] - d[1] / 4; ++y)
			for (int32_t x = d[0] / 4; x < d[0] - d[0] / 4; ++x) {
				int32_t c[3] = { b[0] + x, b[1] + y, b[2] + z };
				uint32_t l = 0;

				for (int a = 2; a >= 0; --a)
					l = l * (uint32_t)d[a] +
					    (uint32_t)(((c[a] % d[a]) + d[a]) %
						       d[a]);
				const int32_t *p = pc + 4 * l;

				if (p[0] != c[0] || p[1] != c[1] ||
				    p[2] != c[2] || !p[3] || !(ps[l] & 1u))
					++cold;
				else if (ps[l] >> 8 < 3)
					++young;
			}
	gfx_trace.scene.gi_cold = (float)cold;
	gfx_trace.scene.gi_young = (float)young;
}

/* frames without an update after which the probes are too old to blend into */
#define GI_GAP 30

/*
 * Sets g_gi.warm when the grid at base jumped half its size, or a quarter
 * with more new probes than the new-probe pass takes in two frames, or when
 * the probes were not updated for GI_GAP frames (GI off, or no zone).
 */
static void gi_need_warm(const int32_t *base, const int32_t d[3],
			 uint32_t stride)
{
	uint32_t np = (uint32_t)(d[0] * d[1] * d[2]);
	uint32_t slots = (np + stride - 1) / stride, kept = 1;
	int quarter = 0;

	for (int a = 0; a < 3; ++a) {
		int32_t s = abs(base[a] - g_gi.last[a]);

		if (s * 2 >= d[a])
			g_gi.warm = 1;
		quarter |= s * 4 >= d[a];
		kept *= s < d[a] ? (uint32_t)(d[a] - s) : 0;
	}
	if (quarter && !(gi_off() & GI_NO_NEW_FIRST)) {
		/* last frame's list, less what that frame traced */
		uint32_t left = ((const uint32_t *)[g_gi.nl contents])[1];

		left = left > 2 * slots ? left - 2 * slots : 0;
		if (np - kept + left > 4 * slots)
			g_gi.warm = 1;
	}
	if (g_gi.updated && g_gi.updated + GI_GAP < g_serial &&
	    !(gi_off() & GI_NO_GAP_WARM))
		g_gi.warm = 1;
}

void gfx_gi_frame(const GfxGiFrame *f)
{
	g_gi.on = 0;
	if (g_dev)
		gi_zone_poll();
	if (!g_dev || !f || f->strength <= 0.0f || !g_gi.as || !gi_init())
		return;
	@autoreleasepool {
		uint32_t q = f->quality >= 2 ? 2 : 1;
		g_gi.u.org[0] = f->quality >= 3 ? 1.0f : 0.0f;
		if (!gi_probes(q))
			return;
		GiU *u = &g_gi.u;
		int32_t d[3];
		float sp, hyst;
		uint32_t rays, stride;
		gi_preset(q, d, &sp, &rays, &stride, &hyst);
		u->org[3] = sp;
		for (int a = 0; a < 3; ++a)
			u->dims[a] = d[a],
			u->base[a] = (int32_t)floorf(f->cam[a] / sp + 0.5f) -
				     d[a] / 2;
		u->base[3] = 1, u->dims[3] = d[0] * d[1] * d[2];
		gi_need_warm(u->base, d, stride);
		u->k[0] = f->strength, u->k[1] = f->sky, u->k[2] = f->debug,
		u->k[3] = 0.25f * sp;
		u->inv[0] = 1.0f / (float)(d[0] * d[1] * (GI_IRR + 2)),
		u->inv[1] = 1.0f / (float)(d[2] * (GI_IRR + 2));
		u->inv[2] = 1.0f / (float)(d[0] * d[1] * (GI_DIS + 2)),
		u->inv[3] = 1.0f / (float)(d[2] * (GI_DIS + 2));
		if (g_gi.updated !=
		    g_serial) /* the probes traced once a frame, at its first batch */
		{
			u->tr[0] = 16.0f * sp, u->tr[1] = hyst,
			u->tr[2] = f->bounce, u->tr[3] = f->ambient_bounce;
			/*
			 * Sun visibility at a hit comes from the shadows' zone
			 * layer when present (one read), else from a ray.
			 */
			u->org[1] = g_shd.on && g_shd.zmap ? 1.0f : 0.0f;
			uint32_t nl = f->nlight < 64 ? f->nlight : 64;
			u->n[0] = rays, u->n[1] = stride, u->n[2] = g_gi.phase,
			u->n[3] = nl;
			memcpy(u->sun_dir, f->sun_dir, 16),
				memcpy(u->sun_col, f->sun_col, 16);
			memcpy(u->sun2_dir, f->sun2_dir, 16),
				memcpy(u->sun2_col, f->sun2_col, 16),
				memcpy(u->amb, f->ambient, 16);
			gi_rotation(u->rot);
			g_gi.phase = (g_gi.phase + 1) % stride;
			g_gi.updated = g_serial;
			memcpy(g_gi.last, u->base, sizeof g_gi.last);
			if (gfx_tracing)
				gi_trace_count(u);
			int warm = g_gi.warm;
			g_gi.warm = 0;
			static uint32_t told;
			if (++told % 2000 == 1)
				fprintf(stderr,
					"[recomp] gfx: scene bounce light: grid at (%d, %d, %d), %u lamps, sun %.2f %.2f %.2f, second %.2f %.2f %.2f, "
					"ambient %.2f %.2f %.2f, zone layer %s\n",
					u->base[0], u->base[1], u->base[2], nl,
					u->sun_col[0] * u->sun_dir[3],
					u->sun_col[1] * u->sun_dir[3],
					u->sun_col[2] * u->sun_dir[3],
					u->sun2_col[0] * u->sun2_dir[3],
					u->sun2_col[1] * u->sun2_dir[3],
					u->sun2_col[2] * u->sun2_dir[3],
					u->amb[0], u->amb[1], u->amb[2],
					u->org[1] > 0.0f ? "read" :
							   "not there");
			uint32_t np = (uint32_t)u->dims[3],
				 slots = (np + stride - 1) / stride;
			id<MTLBuffer> lb;
			NSUInteger lo;
			GfxWorldLight none;
			memset(&none, 0, sizeof none);
			memcpy(ring((nl ? nl : 1) * sizeof(GfxWorldLight), 256,
				    &lb, &lo),
			       nl ? f->light : &none,
			       (nl ? nl : 1) * sizeof(GfxWorldLight));
			/*
			 * Own command buffer, committed now, ahead of the
			 * frame's draws (like the shadows' zone layer).
			 */
			id<MTLCommandBuffer> cb = [g_queue commandBuffer];
			if (g_gi.clear) {
				id<MTLBlitCommandEncoder> be =
					[cb blitCommandEncoder];
				[be fillBuffer:g_gi.ps
					 range:NSMakeRange(0, [g_gi.ps length])
					 value:0];
				[be fillBuffer:g_gi.pc
					 range:NSMakeRange(0, [g_gi.pc length])
					 value:0];
				[be endEncoding];
				g_gi.clear = 0;
			}
			MTLComputePassDescriptor *cp =
				[MTLComputePassDescriptor computePassDescriptor];
			ts_apart(1);
			gi_ts_mark(cp, GFX_PASS_GI);
			ts_apart(0);
			id<MTLComputeCommandEncoder> e =
				[cb computeCommandEncoderWithDescriptor:cp];
			/*
			 * X: x 1 for the cap on big changes, y how many new
			 * probes to take, z trace groups a probe.
			 */
			uint32_t tw = rays < 64 ? rays : 64, X[4] = { 0 };

			X[0] = gi_off() & GI_NO_FAST_BLEND ? 0 : 1;
			if (!warm && !(gi_off() & GI_NO_NEW_FIRST))
				X[1] = 2 * slots;
			X[2] = (rays + tw - 1) / tw;
			[e setBytes:X length:sizeof X atIndex:7];
			[e setBuffer:g_gi.nl offset:0 atIndex:8];
			[e setBytes:u length:sizeof *u atIndex:0];
			[e setBuffer:g_gi.ps offset:0 atIndex:1];
			[e setBuffer:g_gi.pc offset:0 atIndex:2];
			[e setComputePipelineState:g_gi.scroll];
			[e dispatchThreads:MTLSizeMake(np, 1, 1)
				threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			[e memoryBarrierWithScope:MTLBarrierScopeBuffers];
			[e setComputePipelineState:g_gi.args];
			[e dispatchThreads:MTLSizeMake(1, 1, 1)
				threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
			[e memoryBarrierWithScope:MTLBarrierScopeBuffers];
			[e setBuffer:g_gi.attr offset:0 atIndex:2];
			[e setBuffer:lb offset:lo atIndex:3];
			[e setBuffer:g_gi.rb offset:0 atIndex:4];
			[e setAccelerationStructure:g_gi.as atBufferIndex:5];
			[e setBytes:&g_shd.u length:sizeof g_shd.u atIndex:6];
			[e setTexture:g_shd.zmap atIndex:2];
			if (warm) {
				uint32_t ph = u->n[2];
				for (int p = 0; p < GI_WARM; ++p) {
					u->org[2] = p < GI_WARM - 1 ? 1.0f :
								      0.0f;
					for (uint32_t k = 0; k < stride; ++k)
						u->n[2] = k,
						gi_update(e, u, slots, 0);
					gi_rotation(u->rot);
				}
				u->org[2] = 0.0f, u->n[2] = ph;
			} else {
				/* new probes first: new areas light at once */
				if (X[1])
					gi_update(e, u, slots, 1);
				gi_update(e, u, slots, 0);
			}
			[e endEncoding];
			if (warm)
				[cb addCompletedHandler:^(
					    id<MTLCommandBuffer> done) {
					fprintf(stderr,
						"[recomp] gfx: scene bounce light: traced every probe %d times, GPU %.1f ms\n",
						GI_WARM,
						(done.GPUEndTime -
						 done.GPUStartTime) *
							1e3);
				}];
			if (gfx_pass_timing_on())
				[cb addCompletedHandler:^(
					    id<MTLCommandBuffer> done) {
					uint64_t ns =
						(uint64_t)((done.GPUEndTime -
							    done.GPUStartTime) *
							   1e9);
					atomic_fetch_add(&g_gpu_ns, ns);
					gfx_pass_gpu(ns);
				}];
			gt_count(cb, 1);
			[cb commit];
		}
		g_gi.on = 1;
	}
}

/*
 * Binds bounce light for a batch's draws: GU at buffer 8, probes at 9, textures
 * 4 and 5, both stages. 0 when off.
 */
static int gi_bind(id<MTLRenderCommandEncoder> e)
{
	if (!g_gi.on)
		return 0;
	[e setVertexBytes:&g_gi.u length:sizeof g_gi.u atIndex:8];
	[e setFragmentBytes:&g_gi.u length:sizeof g_gi.u atIndex:8];
	[e setVertexBuffer:g_gi.ps offset:0 atIndex:9];
	[e setFragmentBuffer:g_gi.ps offset:0 atIndex:9];
	[e setVertexTexture:g_gi.irr atIndex:4];
	[e setFragmentTexture:g_gi.irr atIndex:4];
	[e setVertexTexture:g_gi.dis atIndex:5];
	[e setFragmentTexture:g_gi.dis atIndex:5];
	return 1;
}
