/*
 * Characters on GX, PS2-style.
 *
 * The PC client skins every character vertex on the CPU into dynamic vertex
 * buffers each frame (f_1002f1d0). The PS2 kept meshes static and skinned them
 * on the VU1. Here each mesh is read once into a host cache (gxchars_core.c)
 * and skinned natively; the cache drops a mesh when the game frees, releases
 * or rewrites its memory, or past the cap.
 *
 * FFXI_GX_CHARS (2 on the Wii, 0 elsewhere):
 * - 1, stage A: at mesh_draw's wrap the mesh is skinned into a ring of
 *   per-frame arrays, then the game's own draw (f_1002dc10) runs with its
 *   skin skipped and its draws handed to the back end with our arrays
 *   (d3d8.c's native tag, gfx_gx.c's external draw).
 * - 2, stage B: the mesh's command stream is compiled once
 *   (gxc_compile) and walked here as f_1002dc10 walks it: each record's state
 *   set from the host (d3d8_host_*), each segment drawn as one group
 *   (d3d8_native_group). Passes the walk does not take (shine, projection,
 *   unknown shaders, a refused stream) fall back to stage A, counted.
 * A mesh left to the game whose draw would skip its skin is drawn with its
 * skin forced from the actor's palette.
 *
 * The palette skin (FFXI_GX_PALSKIN, on with stage B on the Wii) skins a
 * stage B mesh on GX's matrix palette instead of the CPU.
 *
 * Checks: FFXI_GX_CHARS_DRY=1 compares the game's skinned buffers with ours,
 * FFXI_GX_CHARS_BDRY=1 runs the walk without drawing and compares the device
 * state at each draw, FFXI_GX_PALSKIN_DRY=N checks one mesh draw in N.
 * FFXI_GX_CHARS_LOG=1 logs a line every 2 s; =<frame> (or v<visit>+<k> on the
 * Wii) also logs that frame's walk. FFXI_GX_CHARS_KB (1536) caps the cache,
 * FFXI_GX_CHARS_RING_KB (1024) a frame's arrays.
 */
#include "gxchars.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "d3d8.h"
#include "gfx.h"
#include "gwin.h" /* (gheap_alloc) */
#include "gxchars_core.h"
#include "runtime.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#if defined(FFXI_WRAP_MESH_DRAW) && defined(FFXI_SCENE_SKIN_FORCE) && \
	defined(FFXI_SCENE_PALETTE) && defined(FFXI_SCENE_BONES)
#define HAVE_GXCHARS 1
extern const GuestFn rt_orig_mesh_draw;
/*
 * stage B: the walk's addresses (recomp/meta/wii.json's chars_b_*, the scene's)
 */
#if defined(FFXI_CHARS_B_VS) && defined(FFXI_CHARS_B_HALF) &&             \
	defined(FFXI_CHARS_B_DOUBLE) && defined(FFXI_SCENE_DEV) &&        \
	defined(FFXI_SCENE_TINT) && defined(FFXI_SCENE_ACTOR_LIGHTS) &&   \
	defined(FFXI_SCENE_ACTOR_AMBIENT) && defined(FFXI_SCENE_SHINE) && \
	defined(FFXI_SCENE_SHADOW_MODE) && defined(FFXI_SCENE_ENV_TEX) && \
	defined(FFXI_SCENE_TEX_MGR) && defined(FFXI_SCENE_TEX_FIND) &&    \
	defined(FFXI_SCENE_LIGHT_FACTOR)
#define HAVE_STAGEB 1
#include "gthread.h" /* (guest_thiscall) */
/*
 * the silhouette pass: f_10033800 and
 * f_10033a70's addresses (recomp/meta/wii.json chars_b_sil_*)
 */
#if defined(FFXI_CHARS_B_SIL_BEGIN) && defined(FFXI_CHARS_B_SIL_END)
#define HAVE_SIL 1
#endif
#endif
#endif

static int g_mode; /* FFXI_GX_CHARS: 0 off, 1 stage A, 2 stage B */
static int g_bdry; /* FFXI_GX_CHARS_BDRY: stage B's dry check */
/*
 * the charssil lever (FFXI_GX_CHARS_SIL): the silhouette pass in stage B
 */
static int g_sil;
static int g_dry; /* FFXI_GX_CHARS_DRY */
static int g_log; /* FFXI_GX_CHARS_LOG */
/* FFXI_GX_CHARS_LOG=<frame> above 1: that frame's walk logged */
static long g_log_frame = -1;
#if defined(FFXI_WII)
#define GXC_LOG_NOW()         \
	(g_log_frame != -1 && \
	 (long)gfx_gx_frames() == gfx_gx_frame_abs(g_log_frame))
#else
#define GXC_LOG_NOW() (g_log_frame >= 0 && (long)g_frame == g_log_frame)
#endif
static int g_ready; /* the cache made */
static int g_paused; /* gxchars_pause (host/levers.inc's gxchars lever) */
/*
 * while paused: the meshes the game has drawn since (its skinned buffers its
 * own again), an open-addressed set; past its room, every mesh's skin forced on
 * a level-of-detail frame (right, only dearer)
 */
static uint32_t g_paused_seen[4096];
static uint32_t g_paused_nseen;
static struct GxcCache g_cache;
static uint32_t g_frame;

/*
 * the ring of a frame's arrays: two halves, a frame each (g_half_gpu: the GPU
 * frame each was last drawn in; a half the GPU may still read is not used:
 * g_half_ok 0, the frame's arrays from the heap)
 */
static uint8_t *g_ring;
static uint32_t g_ring_half, g_ring_at, g_ring_peak;
static uint32_t g_half_gpu[2];
static uint8_t g_half_ok = 1, g_half_had[2];

/*
 * blocks from the heap for what the ring cannot hold, freed once no frame in
 * flight reads them
 */
struct Spill {
	struct Spill *next;
	uint8_t *mem;
	uint32_t bytes, at, frame, gpu;
};
/* this frame's first (the one taken from), then older ones */
static struct Spill *g_spill;
static uint32_t g_spill_held;
enum { SPILL_BYTES = 64u << 10 };

/*
 * the palette of the actor drawn last, converted (an actor's meshes are drawn
 * together, after its posing): kept for the same palette, model and frame only
 * (a palette buffer two actors share would be posed again between them)
 */
static float g_pal[128 * 16];
static uint32_t g_pal_at, g_pal_nb, g_pal_model, g_pal_frame = ~0u;
/*
 * its conversions counted: the palette skin's composition keeps an actor's
 * bones' terms by it
 */
static uint32_t g_pal_gen;

/* the dry check's arrays */
static float *g_dry_buf;
static uint32_t g_dry_cap;

/* a mesh draw's passes' arrays */
static struct GfxNative g_pass[2];
static float g_boxes[2][6];
static uint8_t g_committed[2];

static struct {
	uint32_t meshes, taken, draws, built, skinned, mirrored;
	/*
	 * why left: kind or flags, buffers, mirror buffers, cache (refused or
	 * full), arrays (no memory), palette
	 */
	uint32_t left[6];
	/*
	 * of those, drawn with the game's skin forced from the actor's own
	 * palette
	 */
	uint32_t forced;
	/*
	 * the game's draws of a taken mesh's index buffer from streams not its
	 * passes' (d3d8.c)
	 */
	uint32_t missed;
	/* the game's current palette another actor's (ours used) */
	uint32_t pal_stale;
	/* arrays from the heap; frames whose half the GPU might still read */
	uint32_t spilled_kb, half_busy;
	/*
	 * blocks taken from the heap; of those, taken at the mesh's own size
	 * after a refused 64 KB
	 */
	uint32_t spill_blocks, spill_small;
	/*
	 * arrays wanted from the heap (ring's half busy, ring full) and, of
	 * those, refused: the mesh left to the game
	 */
	uint32_t arr_why[2], arr_fail[2];
	uint32_t dry_meshes, dry_skipped, dry_lod;
	/* the largest differences from the game's skinned buffers */
	float dry_pos, dry_nrm;
	/*
	 * ... on its level of detail's frames (its buffers from before, ours
	 * from the actor's palette)
	 */
	float dry_lod_pos, dry_lod_nrm;
	uint64_t since, skin_ns;
} g_n;

/*
 * the walk's own clock: the walks' time with
 * their groups' calls out, the groups, and the mesh draws' checks before it
 * (b_why), for the back end's [cpkt] line (gxchars_cpkt_clock)
 */
static struct {
	int on;
	uint64_t walk_ns, group_ns, groups, mesh_ns, meshes;
	/*
	 */
	uint64_t t_mesh;
} g_cpkc;

static int env_int(const char *k, int def)
{
	const char *e = getenv(k);

	return e && e[0] ? atoi(e) : def;
}

static void release_list(void *list)
{
	const struct D3d8NativeBackend *be = d3d8_native_backend_get();

	if (be && be->release)
		be->release(list);
}

static void buffer_hook(uint32_t iface)
{
	if (g_ready)
		gxc_cache_buffer(&g_cache, iface);
}

#ifdef HAVE_GXCHARS
/*
 * G1 count: counted where a mesh's stream is compiled, what character
 * skinning on GX's matrix palette would need. Changes nothing: with it alone
 * the game draws as it does.
 */
/*
 * FFXI_GX_G1COUNT: 1 the counter, 2 with the second level
 */
static int g_g1;
static int g_g1lvl;
/*
 * ... with no other switch: the cache for the count, every draw left to the
 * game
 */
static int g_g1only;
struct G1Rec {
	uint32_t res, sk2, used;
	struct GxcG1 c;
	/* level 2 */
	struct GxcG1b c2;
	/*
	 * the skeleton's rest records' hash at the mesh's first draw, and its
	 * bones
	 */
	uint32_t rest_hash, nrest;
	/*
	 * the frame (g_g2_frame_no) it was last drawn in: a frame's working set
	 */
	uint64_t seen;
	/*
	 * a material record with an env word, with a reflection factor; the
	 * mesh draws a mirrored half
	 */
	uint8_t envw, refl, mirror;
};
static struct G1Rec *g_g1_tab;
static uint32_t g_g1_cap, g_g1_n;
struct G1Acc {
	/*
	 * frames with a mesh draw, mesh draws, passes of them (a mirrored mesh
	 * twice)
	 */
	uint64_t frames, draws, passes;
	/* what the skin does, by pass */
	/*
	 * vertices of the buffers, rigid and weighted sources, multiply-adds
	 * (21 and 42)
	 */
	uint64_t verts, rig, wgt, madd_old;
	/*
	 * palette entries by pass: a mesh's own, and an actor's shared across
	 * its meshes in a frame
	 */
	uint64_t slot_mesh, env_mesh, slot_actor, env_actor, compose_actor,
		actors, bones_actor;
	/*
	 * the weighted vertices of the drawn meshes (a draw: once, not a pass)
	 */
	uint64_t wsrc, wdeg, wcmp, wok[GXC_G1_EPS], nok[GXC_G1_EPS], wno;
	uint64_t seg, seg_slots, seg_env, pk, pk_slots, pk_env, pk_lb, dl_bytes,
		tri;
};
static struct G1Acc g_g1w; /* this window */
/* the meshes counted once (unique), since the start */
static struct G1Acc g_g1u;
static uint64_t g_g1u_meshes, g_g1u_noprog, g_g1u_norest, g_g1u_envmesh,
	g_g1u_pairs, g_g1u_envq;
/* a frame's (actor, slot) hashes: the actor's palette entries */
static uint64_t g_g1_set[1 << 16];
static uint32_t g_g1_set_n, g_g1_frame_draws;
static uint64_t g_g1_since;

static int g1_set_new(uint64_t h)
{
	h |= 1; /* (0 is empty) */
	uint32_t cap = (uint32_t)(ARRAY_SIZE(g_g1_set));

	if (g_g1_set_n * 2 > cap)
		/*
		 * (full: counted as new, an overcount of what the actor shares)
		 */
		return 1;
	for (uint32_t i = (uint32_t)(h >> 29) & (cap - 1); 1;
	     i = (i + 1) & (cap - 1)) {
		if (!g_g1_set[i])
			return g_g1_set[i] = h, ++g_g1_set_n, 1;
		if (g_g1_set[i] == h)
			return 0;
	}
}

static uint32_t g1_sk2(uint32_t mesh, uint32_t model)
{
	for (uint32_t part = rd32(model + 0x44), k = 0; part && k < 16;
	     part = rd32(part + 4), ++k)
		for (uint32_t mm = rd32(part + 0x20), j = 0; mm && j < 256;
		     mm = rd32(mm + 4), ++j)
			if (mm == mesh) {
				uint32_t h = rd32(part + 0xc);

				return h ? rd32(h) : 0;
			}
	return 0;
}

static struct G1Rec *g1_find(uint32_t res)
{
	if (g_g1_n * 2 >= g_g1_cap) {
		uint32_t cap = g_g1_cap ? 2 * g_g1_cap : 1024;
		struct G1Rec *t = (struct G1Rec *)calloc(cap, sizeof(*t));

		if (!t)
			return NULL;
		for (uint32_t i = 0; i < g_g1_cap; ++i)
			if (g_g1_tab[i].used)
				for (uint32_t j =
					     (g_g1_tab[i].res * 2654435761u >>
					      8) &
					     (cap - 1);
				     ; j = (j + 1) & (cap - 1))
					if (!t[j].used) {
						t[j] = g_g1_tab[i];
						break;
					}
		free(g_g1_tab);
		g_g1_tab = t;
		g_g1_cap = cap;
	}
	for (uint32_t j = (res * 2654435761u >> 8) & (g_g1_cap - 1); 1;
	     j = (j + 1) & (g_g1_cap - 1)) {
		if (!g_g1_tab[j].used)
			return &g_g1_tab[j];
		if (g_g1_tab[j].res == res)
			return &g_g1_tab[j];
	}
}

static void g1_add_mesh(struct G1Acc *a, const struct GxcG1 *c)
{
	a->wsrc += c->nw, a->wdeg += c->wdeg, a->wcmp += c->wcmp,
		a->wno += c->wnorest;
	for (int e = 0; e < GXC_G1_EPS; ++e) {
		a->wok[e] += c->wok[e];
		a->nok[e] += c->nok[e];
	}
	a->seg += c->nseg, a->seg_slots += c->seg_slots,
		a->seg_env += c->seg_env, a->pk += c->npk,
		a->pk_slots += c->pk_slots;
	a->pk_env += c->pk_env, a->pk_lb += c->pk_lb,
		a->dl_bytes += c->dl_bytes, a->tri += c->ntri;
}

/*
 * level 2: sums over meshes (counted once) and over draws (a draw: its
 * mesh's counts once, whatever its halves)
 */
struct G2Sum {
	uint64_t meshes, mirrored, verts;
	uint64_t ncmp, vok[2], lena, lenb, lenr, gap[3];
	float vmax, gmax;
	/*
	 * slots: pass 0's keys, both halves', widened, without the mark;
	 * envelopes of the both-halves
	 */
	uint64_t n0, n2, nw, nm, nenv2;
	/* ... pass 0's and both halves' over the mirrored meshes alone */
	uint64_t m0, m2;
	uint64_t ninv, ninv_axis, seg_slots2, npk2, pk_slots2, nseg, ntri;
	uint64_t loads, nprim, nref, cut_list, cut_strip, resend, lit, unlit,
		cols, tab;
};
static struct G2Sum g_g2u, g_g2w;
/*
 * eligibility, by mesh half: the reasons a half would not be drawn by the
 * palette (bits of g1_why)
 */
enum {
	G2_ENV = 1,
	G2_POINT = 2,
	G2_FADE = 4,
	G2_ORDER = 8,
	G2_GAP = 16,
	G2_SKEL = 32,
	G2_NOREST = 64,
	G2_NREASON = 7,
	G2_FOUR = 15
};
static uint64_t g_g2_halves, g_g2_draws, g_g2_four, g_g2_all,
	g_g2_hit[G2_NREASON], g_g2_first[G2_NREASON], g_g2_frames;
static uint64_t g_g2_halves_u, g_g2_four_u, g_g2_all_u; /* (since the start) */
/*
 * a frame's working set: the distinct meshes drawn in it (lists lit, columns
 * and slot tables; unlit lists apart)
 */
static uint64_t g_g2_frame_no, g_g2_ws_meshes, g_g2_ws_kept, g_g2_ws_unlit;
static uint64_t g_g2_ws_sum, g_g2_ws_unlit_sum, g_g2_ws_mesh_sum, g_g2_ws_max,
	g_g2_ws_unlit_max, g_g2_ws_n;
static uint64_t g_g2_hit_u[G2_NREASON], g_g2_first_u[G2_NREASON];

static void g2_add(struct G2Sum *a, const struct GxcG1b *c, uint32_t nv,
		   int mirror, int uniq)
{
	++a->meshes;
	a->mirrored += (uint64_t)mirror;
	a->verts += nv;
	a->ncmp += c->ncmp, a->vok[0] += c->vok[0], a->vok[1] += c->vok[1],
		a->lena += c->lena_ok, a->lenb += c->lenb_ok,
		a->lenr += c->lenr_ok;
	a->gap[0] += c->gap_ok[0], a->gap[1] += c->gap_ok[1],
		a->gap[2] += c->gap_ok[2];
	a->vmax = c->vmax > a->vmax ? c->vmax : a->vmax,
	a->gmax = c->gmax > a->gmax ? c->gmax : a->gmax;
	a->n0 += c->nslot0, a->n2 += c->nslot2, a->nw += c->nslot_wide,
		a->nm += c->nslot2_nm, a->nenv2 += c->nenv2;
	if (mirror) {
		a->m0 += c->nslot0;
		a->m2 += c->nslot2;
	}
	a->ninv += c->ninv, a->ninv_axis += c->ninv_axis,
		a->seg_slots2 += c->seg_slots2, a->npk2 += c->npk2,
		a->pk_slots2 += c->pk_slots2;
	a->nseg += c->nseg, a->ntri += c->ntri, a->loads += c->loads,
		a->nprim += c->nprim, a->nref += c->nref,
		a->cut_list += c->cut_list;
	a->cut_strip += c->cut_strip, a->resend += c->resend,
		a->lit += c->list_lit, a->unlit += c->list_unlit,
		a->cols += c->cols, a->tab += c->tab;
	(void)uniq;
}

#ifdef HAVE_STAGEB
static int b_order_shows(void);
#endif
/*
 * the guest's rest records of a skeleton hashed (a mesh drawn with another
 * skeleton's would not share the first one's columns)
 */
static uint32_t g1_rest_hash(uint32_t sk2)
{
	if (!sk2)
		return 0;
	uint32_t n = rd16(sk2 + 0x32), h = 2166136261u;

	if (!n || n > 256)
		return 0;
	for (uint32_t i = 0; i < n * 0x1eu; ++i)
		h = (h ^ rd8(sk2 + 0x34u + i)) * 16777619u;
	return h | 1u;
}
/*
 * why a mesh's halves would not be drawn by the palette at this draw (section
 * 7: the four the step lists, then the gap, the skeleton and a missing rest
 * pose)
 */
static uint32_t g1_why(const struct G1Rec *r, uint32_t sk2)
{
	uint32_t w = 0;
#ifdef HAVE_STAGEB
	const uint32_t dev = rd32(FFXI_SCENE_DEV),
		       envp = rd32(FFXI_SCENE_ENV_TEX);
	if (rd8(dev + 0x921) == 1 &&
	    ((r->envw && envp && rd32(envp)) || r->refl))
		w |= G2_ENV;
	for (uint32_t k = 0; k < 4; ++k)
		if (rd32(FFXI_SCENE_ACTOR_LIGHTS + 0x68u * k) == 1)
			w |= G2_POINT;
	if (d3d8_native_needs_box())
		w |= G2_FADE;
	if (b_order_shows())
		w |= G2_ORDER;
#endif
	if (r->c2.ncmp && r->c2.gap_ok[2] < r->c2.ncmp)
		w |= G2_GAP;
	if (g1_rest_hash(sk2) != r->rest_hash)
		w |= G2_SKEL;
	if (!r->nrest)
		w |= G2_NOREST;
	(void)sk2;
	return w;
}

/*
 * a mesh drawn: counted once if new, and its palette entries added to the
 * window's
 */
static void g1_observe(Guest *g, struct GxcMesh *m, uint32_t res,
		       uint32_t model, uint32_t vbuf, int mirror)
{
	struct G1Rec *r = g1_find(res);

	if (!r)
		return;
	if (!r->used) {
		r->used = 1;
		r->res = res;
		r->sk2 = g1_sk2(g->ecx, model);
		static float rest[256 * 16];
		uint32_t nrest = gxc_g1_rest(r->sk2, rest, 256);
		int made = 0;

		if (!m->prog) {
			uint32_t ibsize = 0,
				 ibmem = d3d8_world_vmem(m->ib, &ibsize);
			made = ibmem && gxc_compile(m, res, ibmem, ibsize) ==
						GXC_COMPILE_OK;
		}
		if (!m->prog)
			++g_g1u_noprog;
		if (!nrest)
			++g_g1u_norest;
		gxc_g1_count(m, m->prog, nrest ? rest : NULL, nrest, &r->c);
		if (g_g1lvl >= 2) {
			r->mirror = (uint8_t)mirror, r->nrest = nrest,
			r->rest_hash = g1_rest_hash(r->sk2);
			if (m->prog)
				for (uint32_t i = 0; i < m->prog->nsteps; ++i)
					if (m->prog->steps[i].kind ==
					    GXC_STEP_MAT) {
						const uint32_t rec =
							m->prog->steps[i].at +
							2;
						r->envw |= rd16(rec + 0xe) != 0,
							r->refl |=
							rdf32(rec + 0x28) !=
							0.0f;
					}
			gxc_g1_count2(m, m->prog, nrest ? rest : NULL, nrest,
				      mirror, &r->c2);
			g2_add(&g_g2u, &r->c2, m->nr + m->nw, mirror, 1);
			rt_log("[g1count2] mesh %08x: %u rigid %u weighted%s, %u triangles; normals as vectors within 1e-4 %u 1e-3 %u of %u (largest %.2e), lengths follow the weights %u %u (ratio %u); gap under 1e-6 %u 1e-5 %u 1e-4 %u (largest %.2e); slots pass 0 %u, both halves %u (no mark %u, widened %u), mirror-invariant %u (seam %u); loads %u of %u, cuts %u+%u; lists %u/%u bytes, columns %u\n",
			       res, m->nr, m->nw, mirror ? " (mirrored)" : "",
			       r->c2.ntri, r->c2.vok[0], r->c2.vok[1],
			       r->c2.ncmp, (double)r->c2.vmax, r->c2.lena_ok,
			       r->c2.lenb_ok, r->c2.lenr_ok, r->c2.gap_ok[0],
			       r->c2.gap_ok[1], r->c2.gap_ok[2],
			       (double)r->c2.gmax, r->c2.nslot0, r->c2.nslot2,
			       r->c2.nslot2_nm, r->c2.nslot_wide, r->c2.ninv,
			       r->c2.ninv_axis, r->c2.loads, r->c2.pk_slots2,
			       r->c2.cut_list, r->c2.cut_strip, r->c2.list_lit,
			       r->c2.list_unlit, r->c2.cols);
		}
		if (made) {
			gxc_prog_free(m->prog, NULL);
			m->prog = NULL;
		}
		++g_g1_n;
		++g_g1u_meshes;
		g1_add_mesh(&g_g1u, &r->c);
		g_g1u.verts += m->total;
		g_g1u.rig += m->nr;
		g_g1u.wgt += m->nw;
		g_g1u_envmesh += r->c.nenv, g_g1u_pairs += r->c.npair,
			g_g1u_envq += r->c.nenv_q;
		g_g1u.slot_mesh += r->c.nslot;
		g_g1u.env_mesh += r->c.nenv;
		(void)vbuf;
	}
	const struct GxcG1 *c = &r->c;
	const uint32_t passes = 1u + (uint32_t)mirror;

	if (g_g1lvl >= 2) {
		/* (eligibility: the halves this draw would give the palette) */
		uint32_t why = g1_why(r, g1_sk2(g->ecx, model));

		g2_add(&g_g2w, &r->c2, m->nr + m->nw, mirror, 0);
		if (r->seen != g_g2_frame_no + 1)
			r->seen = g_g2_frame_no + 1, ++g_g2_ws_meshes,
			g_g2_ws_kept += (uint64_t)r->c2.list_lit + r->c2.cols +
					r->c2.tab,
			g_g2_ws_unlit += r->c2.list_unlit;
		++g_g2_draws;
		g_g2_halves += passes;
		g_g2_halves_u += passes;
		g_g2_four += (why & G2_FOUR) ? 0 : passes,
			g_g2_all += why ? 0 : passes;
		g_g2_four_u += (why & G2_FOUR) ? 0 : passes,
			g_g2_all_u += why ? 0 : passes;
		for (uint32_t b = 0; b < G2_NREASON; ++b)
			if (why & (1u << b)) {
				g_g2_hit[b] += passes;
				g_g2_hit_u[b] += passes;
				if (!(why & ((1u << b) - 1u)))
					g_g2_first[b] += passes,
						g_g2_first_u[b] += passes;
			}
	}
	struct G1Acc *w = &g_g1w;
	++w->draws;
	w->passes += passes;
	++g_g1_frame_draws;
	w->verts += (uint64_t)m->total * passes,
		w->rig += (uint64_t)m->nr * passes,
		w->wgt += (uint64_t)m->nw * passes;
	w->madd_old += ((uint64_t)m->nr * 21 + (uint64_t)m->nw * 42) * passes;
	w->slot_mesh += (uint64_t)c->nslot * passes,
		w->env_mesh += (uint64_t)c->nenv * passes;
	g1_add_mesh(w, c);
	for (uint32_t i = 0; i < c->nkeys; ++i) {
		uint64_t k = c->keys[i];
		int env = !(k >> 63);

		if (g1_set_new((k ^ ((uint64_t)model << 20)) *
			       0x9e3779b97f4a7c15ull)) {
			w->slot_actor += passes,
				w->env_actor += env ? passes : 0;
			if (env) {
				/*
				 * an envelope's two bones' Ma Ra^-1, made once
				 * for the actor
				 */
				for (int j = 0; j < 2; ++j) {
					uint64_t b = (k >> (8 * j)) & 0xff;

					if (g1_set_new(((uint64_t)model << 20 |
							1ull << 62 | b) *
						       0xc2b2ae3d27d4eb4full))
						w->compose_actor += passes;
				}
			}
		}
	}
	{
		/* (an actor counted once a frame: its bones) */
		if (g1_set_new(((uint64_t)model << 20 | 1ull << 61) *
			       0xff51afd7ed558ccdull))
			++w->actors;
	}
}

static void g1_frame(uint64_t now)
{
	if (g_g1_frame_draws) {
		++g_g1w.frames;
		++g_g2_frames;
		++g_g2_ws_n, g_g2_ws_sum += g_g2_ws_kept,
			g_g2_ws_unlit_sum += g_g2_ws_unlit,
			g_g2_ws_mesh_sum += g_g2_ws_meshes;
		g_g2_ws_max = g_g2_ws_kept > g_g2_ws_max ? g_g2_ws_kept :
							   g_g2_ws_max;
		g_g2_ws_unlit_max = g_g2_ws_unlit > g_g2_ws_unlit_max ?
					    g_g2_ws_unlit :
					    g_g2_ws_unlit_max;
	}
	++g_g2_frame_no;
	g_g2_ws_meshes = g_g2_ws_kept = g_g2_ws_unlit = 0;
	g_g1_frame_draws = 0;
	if (g_g1_set_n) {
		memset(g_g1_set, 0, sizeof(g_g1_set));
		g_g1_set_n = 0;
	}
	if (!g_g1_since)
		g_g1_since = now;
	if (now - g_g1_since < 2000000000ull)
		return;
	const struct G1Acc *w = &g_g1w;
	const struct G1Acc *u = &g_g1u;
	const double f = w->frames ? (double)w->frames : 1.0;

	rt_log("[g1count] window %.1f s, %llu frames with %.0f mesh draws a frame (%.0f passes); skin today a frame: %.0f vertices, %.0f rigid + %.0f weighted sources, %.0f madds; palette entries a frame (per pass): by mesh %.0f (%.0f envelopes), by actor %.0f (%.0f envelopes) in %.1f actors, Ma Ra^-1 composed %.0f; weighted sources drawn %.0f a frame: weight 0 on one side %.1f%%, not compared %.1f%%, within 1e-4 %.1f%%, 1e-3 %.1f%%, 1e-2 %.1f%%, 1e-1 %.1f%% of those compared; normals within 1e-3 %.1f%%, 1e-2 %.1f%%; segments %.0f (slots %.0f, envelopes %.0f), packets %.0f (slots %.0f, envelopes %.0f; lower bound %.0f), list %.0f KB, triangles %.0f\n",
	       (double)(now - g_g1_since) * 1e-9, (unsigned long long)w->frames,
	       w->draws / f, w->passes / f, w->verts / f, w->rig / f,
	       w->wgt / f, w->madd_old / f, w->slot_mesh / f, w->env_mesh / f,
	       w->slot_actor / f, w->env_actor / f, w->actors / f,
	       w->compose_actor / f, w->wsrc / f,
	       w->wsrc ? 100.0 * w->wdeg / w->wsrc : 0.0,
	       w->wsrc ? 100.0 * w->wno / w->wsrc : 0.0,
	       w->wcmp ? 100.0 * w->wok[0] / w->wcmp : 0.0,
	       w->wcmp ? 100.0 * w->wok[1] / w->wcmp : 0.0,
	       w->wcmp ? 100.0 * w->wok[2] / w->wcmp : 0.0,
	       w->wcmp ? 100.0 * w->wok[3] / w->wcmp : 0.0,
	       w->wcmp ? 100.0 * w->nok[1] / w->wcmp : 0.0,
	       w->wcmp ? 100.0 * w->nok[2] / w->wcmp : 0.0, w->seg / f,
	       w->seg_slots / f, w->seg_env / f, w->pk / f, w->pk_slots / f,
	       w->pk_env / f, w->pk_lb / f, w->dl_bytes / f / 1024.0,
	       w->tri / f);
	rt_log("[g1count] unique meshes %llu (no program %llu, no rest pose %llu): %llu vertices (%llu rigid, %llu weighted sources: weight 0 on one side %llu, compared %llu, within 1e-4 %llu, 1e-3 %llu, 1e-2 %llu, 1e-1 %llu; normals 1e-3 %llu 1e-2 %llu; not compared %llu); slots %llu (envelopes %llu exact, %llu with w in 1/64, %llu (a, b) pairs); segments %llu (slots %llu, envelopes %llu), packets %llu (slots %llu, envelopes %llu, lower bound %llu), list %llu KB, triangles %llu\n",
	       (unsigned long long)g_g1u_meshes,
	       (unsigned long long)g_g1u_noprog,
	       (unsigned long long)g_g1u_norest, (unsigned long long)u->verts,
	       (unsigned long long)u->rig, (unsigned long long)u->wgt,
	       (unsigned long long)u->wdeg, (unsigned long long)u->wcmp,
	       (unsigned long long)u->wok[0], (unsigned long long)u->wok[1],
	       (unsigned long long)u->wok[2], (unsigned long long)u->wok[3],
	       (unsigned long long)u->nok[1], (unsigned long long)u->nok[2],
	       (unsigned long long)u->wno, (unsigned long long)u->slot_mesh,
	       (unsigned long long)g_g1u_envmesh,
	       (unsigned long long)g_g1u_envq, (unsigned long long)g_g1u_pairs,
	       (unsigned long long)u->seg, (unsigned long long)u->seg_slots,
	       (unsigned long long)u->seg_env, (unsigned long long)u->pk,
	       (unsigned long long)u->pk_slots, (unsigned long long)u->pk_env,
	       (unsigned long long)u->pk_lb,
	       (unsigned long long)u->dl_bytes >> 10,
	       (unsigned long long)u->tri);
	memset(&g_g1w, 0, sizeof(g_g1w));
	g_g1_since = now;
	if (g_g1lvl >= 2) {
		static const char *const NAME[G2_NREASON] = {
			"env", "point",	   "fade",  "order",
			"gap", "skeleton", "norest"
		};
		const struct G2Sum *a = &g_g2w;
		const struct G2Sum *q = &g_g2u;
		const double hv = g_g2_halves ? (double)g_g2_halves : 1.0,
			     hu = g_g2_halves_u ? (double)g_g2_halves_u : 1.0;
		char buf[256];
		int n = 0;

		for (uint32_t b = 0; b < G2_NREASON; ++b)
			n += snprintf(buf + n, sizeof(buf) - (size_t)n,
				      " %s %.1f%%", NAME[b],
				      100.0 * (double)g_g2_hit[b] / hv);
		rt_log("[g1count2] window: %.0f mesh draws a frame (%.0f halves), eligible by the four reasons (env, point, fade, order) %.1f%% of halves, with the gap, the skeleton and a rest pose too %.1f%%; hit by:%s; slots a frame (by draw) pass 0 %.0f, both halves %.0f; lists (draws' meshes) lit %.0f KB unlit %.0f KB\n",
		       g_g2_frames ? (double)g_g2_draws / (double)g_g2_frames :
				     0.0,
		       g_g2_frames ? hv / (double)g_g2_frames : 0.0,
		       100.0 * (double)g_g2_four / hv,
		       100.0 * (double)g_g2_all / hv, buf,
		       g_g2_frames ? (double)a->n0 / (double)g_g2_frames : 0.0,
		       g_g2_frames ? (double)a->n2 / (double)g_g2_frames : 0.0,
		       g_g2_frames ?
			       (double)a->lit / (double)g_g2_frames / 1024.0 :
			       0.0,
		       g_g2_frames ?
			       (double)a->unlit / (double)g_g2_frames / 1024.0 :
			       0.0);
		n = 0;
		for (uint32_t b = 0; b < G2_NREASON; ++b)
			n += snprintf(buf + n, sizeof(buf) - (size_t)n,
				      " %s %.1f%%", NAME[b],
				      100.0 * (double)g_g2_hit_u[b] / hu);
		rt_log("[g1count2] working set of a frame (distinct meshes drawn in it): %.1f meshes, lists lit + columns + slot tables %.0f KB (largest %.0f KB), unlit lists of all of them %.0f KB (largest %.0f KB)\n",
		       g_g2_ws_n ?
			       (double)g_g2_ws_mesh_sum / (double)g_g2_ws_n :
			       0.0,
		       g_g2_ws_n ? (double)g_g2_ws_sum / (double)g_g2_ws_n /
					   1024.0 :
				   0.0,
		       (double)g_g2_ws_max / 1024.0,
		       g_g2_ws_n ? (double)g_g2_ws_unlit_sum /
					   (double)g_g2_ws_n / 1024.0 :
				   0.0,
		       (double)g_g2_ws_unlit_max / 1024.0);
		g_g2_ws_n = g_g2_ws_sum = g_g2_ws_unlit_sum = g_g2_ws_mesh_sum =
			g_g2_ws_max = g_g2_ws_unlit_max = 0;
		rt_log("[g1count2] since the start (%llu halves): eligible by the four %.2f%%, with gap, skeleton and rest %.2f%%; hit by:%s\n",
		       (unsigned long long)g_g2_halves_u,
		       100.0 * (double)g_g2_four_u / hu,
		       100.0 * (double)g_g2_all_u / hu, buf);
		rt_log("[g1count2] distinct meshes %llu (%llu mirrored), %llu source vertices; weighted compared %llu: normals as vectors within 1e-4 %.3f%% 1e-3 %.3f%% (largest %.2e), |na|/wa within 1e-3 of 1 %.3f%%, |nb|/wb %.3f%%, their ratio %.3f%%; gap under 1e-6 %.3f%% 1e-5 %.3f%% 1e-4 %.3f%% (largest %.2e); slots pass 0 %llu, both halves %llu (x%.3f; mirrored meshes alone %llu -> %llu, x%.3f), without the mark %llu, widened with the normals' lengths %llu; mirror-invariant vertices %llu (seam %llu); segments %llu, slots in them %llu, greedy packets %llu (%llu slots), triangles %llu; allocator loads %llu (packets' %llu), primitives %llu, references %llu, cuts %llu lists %llu strips (%llu vertices re-sent); lists lit %llu KB unlit %llu KB, columns %llu KB, slot tables %llu KB\n",
		       (unsigned long long)q->meshes,
		       (unsigned long long)q->mirrored,
		       (unsigned long long)q->verts,
		       (unsigned long long)q->ncmp,
		       q->ncmp ? 100.0 * (double)q->vok[0] / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->vok[1] / (double)q->ncmp :
				 0.0,
		       (double)q->vmax,
		       q->ncmp ? 100.0 * (double)q->lena / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->lenb / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->lenr / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->gap[0] / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->gap[1] / (double)q->ncmp :
				 0.0,
		       q->ncmp ? 100.0 * (double)q->gap[2] / (double)q->ncmp :
				 0.0,
		       (double)q->gmax, (unsigned long long)q->n0,
		       (unsigned long long)q->n2,
		       q->n0 ? (double)q->n2 / (double)q->n0 : 0.0,
		       (unsigned long long)q->m0, (unsigned long long)q->m2,
		       q->m0 ? (double)q->m2 / (double)q->m0 : 0.0,
		       (unsigned long long)q->nm, (unsigned long long)q->nw,
		       (unsigned long long)q->ninv,
		       (unsigned long long)q->ninv_axis,
		       (unsigned long long)q->nseg,
		       (unsigned long long)q->seg_slots2,
		       (unsigned long long)q->npk2,
		       (unsigned long long)q->pk_slots2,
		       (unsigned long long)q->ntri,
		       (unsigned long long)q->loads,
		       (unsigned long long)q->pk_slots2,
		       (unsigned long long)q->nprim,
		       (unsigned long long)q->nref,
		       (unsigned long long)q->cut_list,
		       (unsigned long long)q->cut_strip,
		       (unsigned long long)q->resend,
		       (unsigned long long)q->lit >> 10,
		       (unsigned long long)q->unlit >> 10,
		       (unsigned long long)q->cols >> 10,
		       (unsigned long long)q->tab >> 10);
		rt_log("[g1count2] first reason by half, since the start: env %llu point %llu fade %llu order %llu gap %llu skeleton %llu norest %llu\n",
		       (unsigned long long)g_g2_first_u[0],
		       (unsigned long long)g_g2_first_u[1],
		       (unsigned long long)g_g2_first_u[2],
		       (unsigned long long)g_g2_first_u[3],
		       (unsigned long long)g_g2_first_u[4],
		       (unsigned long long)g_g2_first_u[5],
		       (unsigned long long)g_g2_first_u[6]);
		memset(&g_g2w, 0, sizeof(g_g2w));
		g_g2_halves = g_g2_draws = g_g2_four = g_g2_all = g_g2_frames =
			0;
		memset(g_g2_hit, 0, sizeof(g_g2_hit));
		memset(g_g2_first, 0, sizeof(g_g2_first));
	}
}

/*
 * the palette skin's dry check: at each mesh draw (one in N), the mesh's
 * palette data built once (its stream compiled for it, the rest pose of its
 * skeleton) and, for the actor's bones now and the device's view, the palette's
 * lists and blocks computed and compared with the CPU path's skin times the
 * same matrices (gxc_pal_dry): the bound of 4.5, the triangle stream, the
 * seams, the recipes. Nothing is drawn by it: the game draws as it does.
 */
/* FFXI_GX_PALSKIN_DRY: 0 off, else one mesh draw in this many is checked */
static int g_psk;
#ifdef HAVE_STAGEB
static int g_pk_armed;
#define PK_ARMED() (g_pk_armed)
static void pk_setup(void);
#else
#define PK_ARMED() 0
#endif
struct PskRec {
	uint32_t res, src, desc, nr, nw, total, sk2, rest_hash;
	uint8_t used, mirror, built, why;
	struct GxcPal *pal;
	struct GxcPalRest *rest;
};
static struct PskRec *g_psk_tab;
static uint32_t g_psk_cap, g_psk_n;
static struct GxcPalDry g_psk_acc;
static uint64_t g_psk_cmp, g_psk_cmp_bad;
static uint64_t g_psk_since, g_psk_draws, g_psk_checked, g_psk_noprog,
	g_psk_skel, g_psk_badpal, g_psk_nodev, g_psk_built,
	g_psk_why[GXC_PAL_COUNT];
static uint64_t g_psk_bytes_max;

static struct PskRec *psk_find(uint32_t res)
{
	if (g_psk_n * 2 >= g_psk_cap) {
		uint32_t cap = g_psk_cap ? 2 * g_psk_cap : 256;
		struct PskRec *t = (struct PskRec *)calloc(cap, sizeof(*t));

		if (!t)
			return NULL;
		for (uint32_t i = 0; i < g_psk_cap; ++i)
			if (g_psk_tab[i].used)
				for (uint32_t j =
					     (g_psk_tab[i].res * 2654435761u >>
					      8) &
					     (cap - 1);
				     ; j = (j + 1) & (cap - 1))
					if (!t[j].used) {
						t[j] = g_psk_tab[i];
						break;
					}
		free(g_psk_tab);
		g_psk_tab = t;
		g_psk_cap = cap;
	}
	for (uint32_t j = (res * 2654435761u >> 8) & (g_psk_cap - 1); 1;
	     j = (j + 1) & (g_psk_cap - 1))
		if (!g_psk_tab[j].used || g_psk_tab[j].res == res)
			return &g_psk_tab[j];
}

/*
 * the device's world times view as GX's position matrix (3x4, column form) and
 * its normal matrix (the inverse transpose of the 3x3), and the projection's y
 * scale; 0 when the device has none to give
 */
static int psk_matrices(float P[12], float N[9], float *proj_y, float *znear)
{
	uint32_t wv[16], vw[16], pw[16];

	d3d8_host_get_transform(256, wv), d3d8_host_get_transform(2, vw),
		d3d8_host_get_transform(3, pw);
	double W[16], V[16], C[16];
	int any = 0;

	for (int i = 0; i < 16; ++i) {
		union {
			uint32_t u;
			float f;
		} a = { wv[i] }, b = { vw[i] };
		W[i] = a.f;
		V[i] = b.f;
		any |= vw[i] != 0;
		if (!isfinite(W[i]) || !isfinite(V[i]))
			return 0;
	}
	if (!any)
		return 0;
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
			C[4 * r + c] = W[4 * r] * V[c] +
				       W[4 * r + 1] * V[4 + c] +
				       W[4 * r + 2] * V[8 + c] +
				       W[4 * r + 3] * V[12 + c];
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 4; ++c)
			P[4 * r + c] = (float)C[4 * c + r];
	const double a = P[0], b = P[1], c = P[2], d = P[4], e = P[5], f = P[6],
		     g = P[8], h = P[9], k = P[10];
	const double det =
		a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
	if (!(fabs(det) > 1e-12))
		return 0;
	/* (the inverse transpose: N[r][c] = cofactor(r, c) / det) */
	N[0] = (float)((e * k - f * h) / det),
	N[1] = (float)((f * g - d * k) / det),
	N[2] = (float)((d * h - e * g) / det);
	N[3] = (float)((c * h - b * k) / det),
	N[4] = (float)((a * k - c * g) / det),
	N[5] = (float)((b * g - a * h) / det);
	N[6] = (float)((b * f - c * e) / det),
	N[7] = (float)((c * d - a * f) / det),
	N[8] = (float)((a * e - b * d) / det);
	union {
		uint32_t u;
		float f;
	} py = { pw[5] }, q = { pw[10] }, qn = { pw[14] };
	*proj_y = isfinite(py.f) ? py.f : 0.0f;
	/*
	 * (D3D's projection: m[2][2] = zf / (zf - zn), m[3][2] = -zn zf / (zf -
	 * zn): the near plane is -m[3][2] / m[2][2])
	 */
	*znear = isfinite(q.f) && isfinite(qn.f) && q.f != 0.0f &&
				 -qn.f / q.f > 0.0f ?
			 -qn.f / q.f :
			 0.0f;
	return 1;
}

static void psk_observe(Guest *g, struct GxcMesh *m, uint32_t res,
			uint32_t model, int mirror, uint32_t own, uint32_t pal,
			uint32_t nb)
{
	++g_psk_draws;
	if (g_psk > 1 && g_psk_draws % (uint64_t)g_psk)
		return;
	uint32_t cur = rd32(FFXI_SCENE_PALETTE);

	if (!own) {
		pal = cur;
		nb = rd32(FFXI_SCENE_BONES) & 0xff;
	}
	if (nb <= m->maxbone)
		nb = m->maxbone + 1;
	if (!pal || nb > 128)
		return (void)(++g_psk_badpal);
	struct PskRec *r = psk_find(res);

	if (!r)
		return;
	const uint32_t sk2 = g1_sk2(g->ecx, model);

	if (r->used && (r->src != m->src || r->desc != m->desc ||
			r->nr != m->nr || r->nw != m->nw ||
			r->total != m->total || r->mirror != (uint8_t)mirror)) {
		gxc_pal_free(r->pal);
		gxc_pal_rest_free(r->rest);
		memset(r, 0, sizeof(*r));
		--g_psk_n;
	}
	if (!r->used) {
		r->used = 1, r->res = res, r->src = m->src, r->desc = m->desc,
		r->nr = m->nr, r->nw = m->nw, r->total = m->total,
		r->mirror = (uint8_t)mirror;
		r->sk2 = sk2;
		r->rest_hash = g1_rest_hash(sk2);
		++g_psk_n;
		static float rest[256 * 16];
		const uint32_t nrest = gxc_g1_rest(sk2, rest, 256);

		r->rest = nrest ? gxc_pal_rest_make(rest, nrest) : NULL;
		if (!m->prog) {
			uint32_t ibsize = 0,
				 ibmem = d3d8_world_vmem(m->ib, &ibsize);
			if (ibmem)
				gxc_compile(m, res, ibmem, ibsize);
		}
		const int rc = m->prog ? gxc_pal_build(m, m->prog, r->rest,
						       mirror, 1e-4f, 0, 1,
						       &r->pal) :
					 GXC_PAL_NOPROG;
		r->why = (uint8_t)rc;
		r->built = rc == GXC_PAL_OK;
		++g_psk_why[rc];
		g_psk_built += r->built;
		if (r->built) {
			/*
			 */
			struct GxcG1b c2;

			if (gxc_g1_count2(m, m->prog, nrest ? rest : NULL,
					  nrest, mirror, &c2)) {
				uint32_t lit = 0, unlit = 0;

				for (uint32_t k = 0; k < r->pal->nsegs; ++k) {
					lit += r->pal->seg[k].bytes[0];
					unlit += r->pal->seg[k].bytes[1];
				}
				const int same = r->pal->nslots == c2.nslot2 &&
						 r->pal->loads == c2.loads &&
						 r->pal->nprim == c2.nprim &&
						 r->pal->nref == c2.nref &&
						 r->pal->ntri == c2.ntri &&
						 lit == c2.list_lit &&
						 unlit == c2.list_unlit;
				++g_psk_cmp;
				g_psk_cmp_bad += !same;
				if (!same)
					rt_log("[palskin] mesh %08x: the build's slots %u loads %u primitives %u references %u triangles %u lists %u/%u bytes, the counter's %u %u %u %u %u %u/%u\n",
					       res, r->pal->nslots,
					       r->pal->loads, r->pal->nprim,
					       r->pal->nref, r->pal->ntri, lit,
					       unlit, c2.nslot2, c2.loads,
					       c2.nprim, c2.nref, c2.ntri,
					       c2.list_lit, c2.list_unlit);
			}
		}
		if (!r->built)
			rt_log("[palskin] mesh %08x not taken: %s\n", res,
			       rc == GXC_PAL_NOREST ?
				       "no rest pose for a weighted vertex's bone" :
			       rc == GXC_PAL_GAP ?
				       "the rest pose does not bind it (gap)" :
			       rc == GXC_PAL_NOPROG ? "no compiled stream" :
						      "memory");
	}
	if (!r->built)
		return;
	if (!m->prog) {
		/*
		 * (the cache made this mesh again, without its stream's
		 * program: compiled again for the triangle check)
		 */
		uint32_t ibsize = 0, ibmem = d3d8_world_vmem(m->ib, &ibsize);

		if (!ibmem ||
		    gxc_compile(m, res, ibmem, ibsize) != GXC_COMPILE_OK)
			return (void)(++g_psk_noprog);
	}
	if (g1_rest_hash(sk2) != r->rest_hash)
		return (void)(++g_psk_skel);
	static float pm[128 * 16];

	gxc_palette(pal, nb, pm);
	for (uint32_t i = 0; i < 16 * nb; ++i)
		if (!isfinite(pm[i]) || fabsf(pm[i]) > 1e7f)
			return (void)(++g_psk_badpal);
	float P[12], N[9], py = 0, zn = 0;

	if (!psk_matrices(P, N, &py, &zn))
		return (void)(++g_psk_nodev);
	++g_psk_checked;
	g_psk_acc.znear = zn;
	gxc_pal_dry(m, m->prog, r->pal, pm, nb, P, N, py * 240.0f, &g_psk_acc);
}

static void psk_log(uint64_t now, int final_)
{
	if (!g_psk_since)
		g_psk_since = now;
	if (!final_ && now - g_psk_since < 2000000000ull)
		return;
	const struct GxcPalDry *a = &g_psk_acc;
	uint64_t kept = 0;

	for (uint32_t i = 0; i < g_psk_cap; ++i)
		if (g_psk_tab[i].used && g_psk_tab[i].pal)
			kept += g_psk_tab[i].pal->bytes;
	g_psk_bytes_max = kept > g_psk_bytes_max ? kept : g_psk_bytes_max;
	rt_log("[palskin] dry: mesh draws %llu (%llu checked: %llu halves, %llu vertex references, %llu distinct vertices); meshes built %llu (refused: stream %llu, rest %llu, gap %llu, memory %llu), %u KB held; skipped: stream %llu, skeleton %llu, palette %llu, no device %llu; beyond the bound: positions %llu, normals %llu; the largest: %.3g eye units (%.3g of the bound), %.3g px (%.3g px at 3 units or more), %.3g rad; beyond 1/64 px %llu (at 3 units or more %llu); triangles different %llu, seams different %llu, recipes wrong %llu, lists malformed %llu; against step 1's counter: %llu meshes, %llu different%s%s\n",
	       (unsigned long long)g_psk_draws,
	       (unsigned long long)g_psk_checked, (unsigned long long)a->halves,
	       (unsigned long long)a->refs, (unsigned long long)a->verts,
	       (unsigned long long)g_psk_built,
	       (unsigned long long)g_psk_why[GXC_PAL_NOPROG],
	       (unsigned long long)g_psk_why[GXC_PAL_NOREST],
	       (unsigned long long)g_psk_why[GXC_PAL_GAP],
	       (unsigned long long)g_psk_why[GXC_PAL_MEMORY],
	       (unsigned int)(kept >> 10), (unsigned long long)g_psk_noprog,
	       (unsigned long long)g_psk_skel, (unsigned long long)g_psk_badpal,
	       (unsigned long long)g_psk_nodev,
	       (unsigned long long)a->beyond_pos,
	       (unsigned long long)a->beyond_nrm, a->max_pos, a->max_ratio,
	       a->max_px, a->max_px3, a->max_ang,
	       (unsigned long long)a->beyond_px,
	       (unsigned long long)a->beyond_px3,
	       (unsigned long long)a->tris_diff,
	       (unsigned long long)a->seams_diff,
	       (unsigned long long)a->recipes_wrong,
	       (unsigned long long)a->bad_lists, (unsigned long long)g_psk_cmp,
	       (unsigned long long)g_psk_cmp_bad,
	       a->first[0] ? "; the first: " : "", a->first);
	if (!final_)
		g_psk_since = now;
}

#endif /* HAVE_GXCHARS */

/*
 * FFXI_GX_PALSKIN: on by default on the Wii; 0 arms it off (the lever can
 * turn it on). Off elsewhere; 1 arms it.
 */
static int pk_switch(void)
{
#if defined(FFXI_WII)
	return env_int("FFXI_GX_PALSKIN", 1);
#else
	return env_int("FFXI_GX_PALSKIN", 0);
#endif
}

/*
 * FFXI_GX_CPKT, the characters on the packet runtime (gfx_gx.c
 * cpkt_arm_env): on by default on the Wii, off elsewhere
 */
static int cpkt_switch(void)
{
#if defined(FFXI_WII)
	return env_int("FFXI_GX_CPKT", 1);
#else
	return env_int("FFXI_GX_CPKT", 0);
#endif
}

void gxchars_setup(int wrapped)
{
	/* stage B (2) by default on the Wii, off elsewhere */
#if defined(FFXI_WII)
	g_mode = env_int("FFXI_GX_CHARS", 2);
#else
	g_mode = env_int("FFXI_GX_CHARS", 0);
#endif
	g_dry = env_int("FFXI_GX_CHARS_DRY", 0);
	g_log = env_int("FFXI_GX_CHARS_LOG", 0);
	/* (the walk's clock for the [cpkt] line) */
	g_cpkc.on = cpkt_switch() && env_int("FFXI_GX_CPKT_LOG", 0);
	g_log_frame = g_log > 1 ? g_log : -1;
#if defined(FFXI_WII)
	{
		/*
		 * (FFXI_GX_CHARS_LOG=v<visit>+<k>: that frame of the crowd's
		 * visit, the 2 s line on too)
		 */
		const char *e = getenv("FFXI_GX_CHARS_LOG");

		if (e && (e[0] == 'v' || e[0] == 'V')) {
			const long key = gfx_gx_frame_parse(e);

			if (key < -1) {
				g_log = 1;
				g_log_frame = key;
			}
		}
	}
#endif
	(void)wrapped;
#ifdef HAVE_GXCHARS
	if (!wrapped)
#endif
	{
		if (g_mode || g_dry)
			rt_log("[gxchars] build %s has no mesh_draw wrap, skin or scene address: FFXI_GX_CHARS does nothing\n",
			       FFXI_BUILD);
		g_mode = g_dry = 0;
		return;
	}
#ifdef HAVE_GXCHARS
	g_bdry = env_int("FFXI_GX_CHARS_BDRY", 0);
	g_g1lvl = env_int("FFXI_GX_G1COUNT", 0);
	g_g1 = g_g1lvl != 0;
	g_psk = env_int("FFXI_GX_PALSKIN_DRY", 0);
	if (g_psk < 0)
		g_psk = 0;
	if (g_psk) {
		/*
		 * (the composition's paired singles against their C model, bit
		 * for bit, as skinps' self-test: a mismatch leaves the check
		 * off)
		 */
		char why[160];

		if (!gxc_pal_selftest(why, sizeof(why)))
			rt_log("[palskin] the paired-single blend does not match its model (%s): FFXI_GX_PALSKIN_DRY off\n",
			       why),
				g_psk = 0;
	}
#if defined(FFXI_WII)
	/* the silhouette pass: on by default on the Wii, =0 off */
	g_sil = env_int("FFXI_GX_CHARS_SIL", 1) != 0;
#else
	g_sil = env_int("FFXI_GX_CHARS_SIL", 0) != 0;
#endif
#ifndef HAVE_SIL
	if (g_sil)
		rt_log("[gxchars] FFXI_GX_CHARS_SIL: this binary has no silhouette code (build %s: no stage B or no chars_b_sil_* addresses in its build.h); the lever does nothing\n",
		       FFXI_BUILD),
			g_sil = 0;
#endif
#ifndef HAVE_STAGEB
	if (g_mode > 1 || g_bdry)
		rt_log("[gxchars] FFXI_GX_CHARS=2 / _BDRY: build %s has no stage B addresses; stage A (1) instead\n",
		       FFXI_BUILD),
			g_mode = g_mode > 1 ? 1 : g_mode, g_bdry = 0;
#endif
	if (g_mode > 2)
		g_mode = 1;
	if (g_bdry) {
		if (g_mode || g_dry)
			rt_log("[gxchars] FFXI_GX_CHARS_BDRY=1: stage B's dry check alone (the game draws)\n");
		g_mode = 0;
		g_dry = 0;
	}
	if (g_dry && g_mode)
		rt_log("[gxchars] FFXI_GX_CHARS_DRY=1 with FFXI_GX_CHARS=1: the dry check alone (the game draws)\n"),
			g_mode = 0;
	if (!g_mode && !g_dry && !g_bdry && !g_g1 && !g_psk)
		return;
	g_g1only = (g_g1 || g_psk) && !g_mode && !g_dry && !g_bdry;
	const int pk_want = g_mode == 2 && pk_switch() != 0;
	uint32_t kb = (uint32_t)env_int("FFXI_GX_CHARS_KB", 1536),
		 ring = (uint32_t)env_int("FFXI_GX_CHARS_RING_KB",
					  pk_want ? 640 : 1024);
	gxc_cache_init(&g_cache, kb << 10, release_list);
	if (g_mode) {
		g_ring_half = (ring << 10) & ~31u;
		g_ring = (uint8_t *)malloc(2 * (size_t)g_ring_half + 32);
		if (!g_ring) {
			rt_log("[gxchars] no memory for the arrays' ring (%u KB): off\n",
			       2 * ring);
			g_mode = 0;
			return;
		}
	}
	d3d8_set_buffer_hook(buffer_hook);
	g_ready = 1;
	g_n.since = rt_monotonic_ns();
#ifdef HAVE_STAGEB
	pk_setup();
#else
	if (getenv("FFXI_GX_PALSKIN"))
		rt_log("[palskin] FFXI_GX_PALSKIN: build %s has no stage B addresses: not armed\n",
		       FFXI_BUILD);
#endif
	if (g_g1)
		rt_log("[g1count] FFXI_GX_G1COUNT=%d: the palette skin's counts (envelopes, packets, list bytes%s) %s; nothing else changes\n",
		       g_g1lvl,
		       g_g1lvl >= 2 ?
			       ", the second level: normals as vectors, the gap, both halves' slots, the lists' loads, eligibility" :
			       "",
		       g_g1only ? "alone, every mesh draw left to the game" :
				  "beside the other switches");
	if (g_psk)
		rt_log("[palskin] FFXI_GX_PALSKIN_DRY=%d: the palette skin's lists and blocks computed beside today's skin for one mesh draw in %d and compared (%s); nothing is drawn by it\n",
		       g_psk, g_psk,
		       g_g1only ? "alone, every mesh draw left to the game" :
				  "beside the other switches");
	if (g_g1only)
		return;
	rt_log("[gxchars] %s: a cache of %u KB, arrays %u KB a frame\n",
	       g_mode == 2 ?
		       "the characters skinned here, their streams walked here and drawn as groups (stage B, FFXI_GX_CHARS=2)" :
	       g_mode ?
		       "the characters skinned here and drawn from our arrays (stage A, FFXI_GX_CHARS=1)" :
	       g_bdry ?
		       "stage B's dry check: the game draws, the walk's state compared with its (FFXI_GX_CHARS_BDRY=1)" :
		       "the dry check: the game draws, its skin compared with ours (FFXI_GX_CHARS_DRY=1)",
	       kb, g_mode ? ring : 0);
#endif
}

int gxchars_on(void)
{
	return g_ready;
}

int gxchars_pause(int paused)
{
	if (!g_ready || !g_mode)
		return -1;
	if (g_paused != !!paused)
		rt_log("[gxchars] stage A %s (a lever)\n",
		       paused ? "paused: the game skins and draws every mesh" :
				"back");
	if (paused && !g_paused)
		memset(g_paused_seen, 0, sizeof(g_paused_seen)),
			g_paused_nseen = 0;
	g_paused = !!paused;
	return 0;
}

/* res drawn by the game since the pause (1), or marked so now (0) */
static int paused_seen(uint32_t res)
{
	enum { N = ARRAY_SIZE(g_paused_seen) };
	if (!res || g_paused_nseen >= N / 2)
		return 0;
	for (uint32_t i = (res >> 4) * 2654435761u % N; 1; i = (i + 1) % N) {
		if (g_paused_seen[i] == res)
			return 1;
		if (!g_paused_seen[i]) {
			g_paused_seen[i] = res;
			g_paused_nseen++;
			return 0;
		}
	}
}

int gxchars_paused(void)
{
	return g_paused;
}

int gxchars_stage(int stage)
{
#ifdef HAVE_STAGEB
	if (!g_ready || !g_mode || (stage != 1 && stage != 2))
		return -1;
	if (g_mode != stage)
		rt_log("[gxchars] stage %s (a lever)\n",
		       stage == 2 ? "B: the streams walked here" :
				    "A: the game's draw with our arrays");
	g_mode = stage;
	return 0;
#else
	return (void)stage, -1;
#endif
}

int gxchars_stage_get(void)
{
	return g_ready ? g_mode : 0;
}

/*
 * the charssil lever: the silhouette pass (the player's projected shadow)
 * native in stage B (1) or left, with its mesh, to stage A (0). -1: no stage B
 * or no silhouette addresses in this build (recomp/meta/wii.json
 * chars_b_sil_*), or not set up at boot
 */
int gxchars_sil_set(int on)
{
#if defined(HAVE_STAGEB) && defined(FFXI_CHARS_B_SIL_BEGIN) && \
	defined(FFXI_CHARS_B_SIL_END)
	if (!g_ready || !g_mode)
		return -1;
	if (g_sil != !!on)
		rt_log("[gxchars] the silhouette pass %s (a lever)\n",
		       on ? "native in stage B" : "left to stage A");
	g_sil = !!on;
	return 0;
#else
	return (void)on, -1;
#endif
}
int gxchars_sil_get(void)
{
	return g_sil;
}

void gxchars_freed(uint32_t lo, uint32_t hi)
{
	if (g_ready)
		gxc_cache_freed(&g_cache, lo, hi);
}

static uint32_t gpu_frame(void)
{
	const struct D3d8NativeBackend *be = d3d8_native_backend_get();

	return be && be->gpu_frame ? be->gpu_frame() : 0;
}

/*
 * whether memory the GPU read in GPU frame f, our frame `frame`, may be written
 * again
 */
static int gpu_past(uint32_t f, uint32_t frame)
{
	const struct D3d8NativeBackend *be = d3d8_native_backend_get();

	if (be && be->gpu_retired)
		return be->gpu_retired(f);
	/* (no back end's word: two frames on) */
	return g_frame - frame >= GXC_GRAVE_FRAMES - 1;
}

#ifdef HAVE_GXCHARS
static float *spill_take(uint32_t bytes)
{
	struct Spill *s = g_spill;

	if (!s || s->frame != g_frame || s->at + bytes > s->bytes) {
		uint32_t size = bytes > SPILL_BYTES ? bytes : SPILL_BYTES;

		s = (struct Spill *)calloc(1, sizeof(*s));
		if (!s)
			return NULL;
		int small = 0;

		s->mem = (uint8_t *)gxc_alloc32(size);
		if (!s->mem && size > bytes) {
			/* the mesh's own size when no 64 KB is left */
			size = bytes;
			s->mem = (uint8_t *)gxc_alloc32(size);
			small = 1;
		}
		if (!s->mem)
			return free(s), NULL;
		g_n.spill_small += small;
		s->bytes = size, s->frame = g_frame, s->next = g_spill,
		g_spill = s;
		g_spill_held += size;
		++g_n.spill_blocks;
	}
	s->gpu = gpu_frame();
	float *p = (float *)(void *)(s->mem + s->at);

	s->at += bytes;
	g_n.spilled_kb += (bytes + 1023) >> 10;
	return p;
}

/*
 * a pass's arrays for this frame: the ring's half, else a block from the heap
 * (NULL: no memory)
 */
static float *ring_take(uint32_t bytes)
{
	bytes = (bytes + 31u) & ~31u;
	if (!g_half_ok || g_ring_at + bytes > g_ring_half) {
		/* (0: the half the GPU may still read, 1: the half full) */
		const int why = g_half_ok;
		float *p = spill_take(bytes);
		++g_n.arr_why[why];
		g_n.arr_fail[why] += !p;
		return p;
	}
	uint8_t *base =
		(uint8_t *)(((uintptr_t)g_ring + 31u) & ~(uintptr_t)31u) +
		(size_t)(g_frame & 1) * g_ring_half;
	float *p = (float *)(void *)(base + g_ring_at);

	g_ring_at += bytes;
	g_ring_peak = g_ring_at > g_ring_peak ? g_ring_at : g_ring_peak;
	g_half_gpu[g_frame & 1] = gpu_frame();
	g_half_had[g_frame & 1] = 1;
	return p;
}

#endif

/*
 * a new frame's arrays: the half the GPU is past, the blocks it is past freed
 */
static void ring_frame(void)
{
	g_ring_at = 0;
	uint32_t h = g_frame & 1;

	g_half_ok = !g_half_had[h] || gpu_past(g_half_gpu[h], g_frame - 2);
	g_n.half_busy += !g_half_ok;
	for (struct Spill **pp = &g_spill; *pp;) {
		struct Spill *s = *pp;

		if (s->frame != g_frame && g_frame - s->frame >= 2 &&
		    gpu_past(s->gpu, s->frame)) {
			*pp = s->next;
			g_spill_held -= s->bytes;
			gxc_free32(s->mem);
			free(s);
		} else
			pp = &s->next;
	}
}

#ifdef HAVE_GXCHARS
static void **slot(void *owner, uint32_t first, uint32_t count, uint32_t prim)
{
	return gxc_group((struct GxcMesh *)owner, first, count, prim);
}

/*
 * the palette for a mesh of an actor's: converted once for the actor's run of
 * meshes
 */
static const float *palette(uint32_t pal, uint32_t nb, uint32_t model)
{
	if (pal == g_pal_at && nb <= g_pal_nb && model == g_pal_model &&
	    g_pal_frame == g_frame)
		return g_pal;
	gxc_palette(pal, nb, g_pal);
	g_pal_at = pal, g_pal_nb = nb, g_pal_model = model,
	g_pal_frame = g_frame;
	if (++g_pal_gen == 0)
		g_pal_gen = 1;
	return g_pal;
}

/*
 * A mesh left to the game: its draw as the game makes it. When stage A is on
 * and that draw would skip its skin , its skin is forced for this draw, from
 * the actor's own palette. 1: drawn here; 0: the caller runs the game's draw as
 * it is.
 */
static int forced(Guest *g, uint32_t model, uint32_t own, int taken_before)
{
	if (!model)
		return 0;
	uint8_t sf = rd8(FFXI_SCENE_SKIN_FORCE);

	if (sf || rd8(model + 0xb8) != 1)
		return 0; /* (the game skins it itself) */
	uint32_t cur = rd32(FFXI_SCENE_PALETTE), pal = own	    ? own :
						       taken_before ? cur :
								      0;
	if (!pal)
		/*
		 * (never taken, its actor's palette not found: the game's own
		 * way)
		 */
		return 0;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr32(FFXI_SCENE_PALETTE, pal);
	rt_orig_mesh_draw(g);
	wr32(FFXI_SCENE_PALETTE, cur);
	wr8(FFXI_SCENE_SKIN_FORCE, sf);
	++g_n.forced;
	return 1;
}

static int left(Guest *g, uint32_t model, uint32_t own, int taken_before,
		int why)
{
	++g_n.left[why];
	return g_mode ? forced(g, model, own, taken_before) : 0;
}

/*
 * the dry check: the game's skinned buffers (its pass's position and normal
 * vertex buffers) against ours
 */
static void dry_compare(const struct GxcMesh *m, uint32_t vpos, uint32_t vnrm,
			const float *pos, const float *nrm, int lod)
{
	uint32_t ps = 0, ns = 0, pm = d3d8_world_vmem(vpos, &ps),
		 nm = d3d8_world_vmem(vnrm, &ns);
	if (!pm || !nm || ps < m->total * 12 || ns < m->total * 12) {
		++g_n.dry_skipped;
		return;
	}
	float *wp = lod ? &g_n.dry_lod_pos : &g_n.dry_pos;
	float *wn = lod ? &g_n.dry_lod_nrm : &g_n.dry_nrm;

	for (uint32_t i = 0; i < 3 * m->total; ++i) {
		float dp = fabsf(pos[i] - rdf32(pm + 4 * i)),
		      dn = fabsf(nrm[i] - rdf32(nm + 4 * i));
		if (dp > *wp || dp != dp)
			*wp = dp == dp ? dp : 1e30f;
		if (dn > *wn || dn != dn)
			*wn = dn == dn ? dn : 1e30f;
	}
	++*(lod ? &g_n.dry_lod : &g_n.dry_meshes);
}

#ifdef HAVE_STAGEB
/*
 * stage B: the walk f_1002dc10 as it runs with
 * its skin skipped, the device's state set from the host in its order, its
 * draws gathered into a packet a segment (both halves), its other writes as it
 * leaves them.
 */
static struct {
	uint32_t meshes, groups, ops, env, untextured, compiled,
		compile_why[GXC_COMPILE_COUNT];
	uint32_t windowed; /* lights given the windowed factor (b_light) */
	/*
	 * draw ops of no primitives (the game's DIP draws nothing): left out of
	 * the groups
	 */
	uint32_t empty;
	/*
	 * left to stage A: compile, shine, projection, silhouette, the device's
	 * double draw, the shader, indices not 16-bit, no device
	 */
	uint32_t why[8];
	/*
	 * groups the device did not draw (the game's would not have been:
	 * d3d8_native_group 0)
	 */
	uint32_t refused;
	uint32_t prog_kb;
	/*
	 * the charssil lever: meshes whose silhouette pass was made here, its
	 * groups and ops
	 */
	uint32_t sil_meshes, sil_groups, sil_ops;
	/* the B dry check */
	uint32_t dry_meshes, dry_draws, dry_bad, dry_skipped, dry_sil_meshes,
		dry_sil_draws;
	char dry_first[340];
} g_b;
static const char *const B_WHY[8] = { "compile",    "shine",	   "projection",
				      "silhouette", "double draw", "shader",
				      "indices",    "device" };

/*
 * the hide flags a mesh's header byte (+0x33) sets on its model (+0xa8 +
 * class), 1002dfa4's jump table
 */
static void b_hide_set(uint32_t model, uint8_t v)
{
	static const uint8_t classes[][6] = {
		{ 2, 1 },	   { 3, 1, 2 },
		{ 4, 1, 2, 3 },	   { 5, 1, 2, 3, 8, 4 },
		{ 6, 1, 2, 3, 8 }, { 0x12, 5 },
		{ 0x22, 7 },	   { 0x32, 6 }
	};
	for (size_t i = 0; i < ARRAY_SIZE(classes); ++i)
		if (classes[i][0] == v)
			for (int k = 1; k < 6 && classes[i][k]; ++k)
				wr8(model + 0xa8 + classes[i][k], 1);
}

/*
 * the windowed brightness factor (f_1000be50 through the SetLight wrapper
 * f_1000bf30), a channel's, for this frame: read from the game once a frame by
 * a grey light of 2^-10 (exact both ways), 0 when the game is not windowed
 */
static float g_wf[3];
static uint32_t g_wf_frame = ~0u, g_wf_scratch;
static void wf_frame(uint32_t dev)
{
	if (g_wf_frame == g_frame)
		return;
	g_wf_frame = g_frame;
	g_wf[0] = g_wf[1] = g_wf[2] = 0.0f;
	if (!g_wf_scratch)
		g_wf_scratch = gheap_alloc(0x68, 1);
	uint32_t l = g_wf_scratch;

	if (!l || !dev)
		return;
	for (uint32_t k = 0; k < 0x68; k += 4)
		wr32(l + k, 0);
	wr32(l, 3);
	for (uint32_t c = 0; c < 3; ++c)
		wrf32(l + 4 + 4 * c, 0.0009765625f);
	wrf32(l + 0x44, 1.0f);
	if (guest_thiscall(FFXI_SCENE_LIGHT_FACTOR, dev, 1, (uint32_t[]){ l }) &
	    0xff)
		for (uint32_t c = 0; c < 3; ++c)
			g_wf[c] = rdf32(l + 4 + 4 * c) * 1024.0f;
}

static inline float u2f_(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t f2u_(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/*
 * _ftol (f_1031326c): truncated toward zero to 64 bits, the low word (out of
 * range or NaN: 0)
 */
static uint32_t ftol32(double x)
{
	if (!(x > -9.2233720368547758e18 && x < 9.2233720368547758e18))
		return 0;
	return (uint32_t)(uint64_t)(int64_t)x;
}

/* the material's texture factor (1002e56f; scene.c tfactor) */
static uint32_t b_tfactor(uint32_t c, uint32_t t)
{
	uint32_t gg = (((c >> 7) & 0xfffffffeu) * (t >> 8)) & 0xff00u;
	uint32_t r = (((c >> 7) & 0xfffffe00u) * (t >> 16 & 0xffffu)) &
		     0xff0000u;
	uint32_t b = ((c * t) >> 7) & 0xffu;

	return gg | r | b | 0x80000000u;
}

/*
 * SetLight through f_1000bf30: a point light with a negative range or quadratic
 * term refused (its `fcomp 0.0; test ah,5; jp`: below 0 alone, 0 and NaN
 * taken), a directional one without a direction, any other type; the windowed
 * factor on the copy whose colours are all below 0.8
 */
static void b_light(uint32_t k, uint32_t *w)
{
	uint32_t type = w[0];

	if (type == 1) {
		if (u2f_(w[19]) < 0.0f || u2f_(w[23]) < 0.0f)
			return;
	} else if (type == 3) {
		if (u2f_(w[16]) == 0.0f && u2f_(w[17]) == 0.0f &&
		    u2f_(w[18]) == 0.0f)
			return;
	} else
		return;
	uint32_t c[26];

	memcpy(c, w, sizeof(c));
	float d[3] = { u2f_(c[1]), u2f_(c[2]), u2f_(c[3]) };

	if (g_wf[0] > 0.0f && d[0] < 0.8f && d[1] < 0.8f && d[2] < 0.8f) {
		++g_b.windowed;
		for (int i = 0; i < 3; ++i) {
			float p = d[i] * g_wf[i];

			c[1 + i] = f2u_(p < 1.0f ? p : 1.0f);
		}
	}
	d3d8_host_light(k, c);
}

/*
 * the B dry check's records: the walk's draws (and its end) and the game's, the
 * device's state at each
 */
struct BRec {
	uint8_t *st; /* n * d3d8_state_bytes() */
	uint32_t *dip; /* n * 3: prim, first index, primitives */
	/*
	 * n: 1 a draw of the silhouette pass (the walk's own; the game's are
	 * told by their state)
	 */
	uint8_t *sil;
	uint32_t n, cap;
};
static struct BRec g_rec_walk, g_rec_game;
#ifdef HAVE_SIL
/* the walk with the silhouette pass made at its end (charssil) */
static struct BRec g_rec_def;
#endif
static struct BRec *g_rec_to;
/* the walk is recording a silhouette draw (rec_dip's tag) */
static int g_rec_sil;
static void rec_dip(uint32_t prim, uint32_t start, uint32_t count)
{
	struct BRec *r = g_rec_to;

	if (!r)
		return;
	uint32_t sb = d3d8_state_bytes();

	if (r->n == r->cap) {
		uint32_t c = r->cap ? 2 * r->cap : 64;
		uint8_t *st = (uint8_t *)realloc(r->st, (size_t)c * sb);
		uint32_t *dip =
			st ? (uint32_t *)realloc(r->dip, (size_t)c * 12) : NULL;
		if (st)
			r->st = st;
		if (dip)
			r->dip = dip;
		uint8_t *sl = dip ? (uint8_t *)realloc(r->sil, c) : NULL;

		if (sl)
			r->sil = sl;
		if (!st || !dip || !sl)
			return;
		r->cap = c;
	}
	r->sil[r->n] = (uint8_t)g_rec_sil;
	d3d8_state_save(r->st + (size_t)r->n * sb);
	r->dip[3 * r->n] = prim, r->dip[3 * r->n + 1] = start,
		   r->dip[3 * r->n + 2] = count;
	r->n++;
}

/*
 * what the walk leaves in guest memory (written at its end, or compared with
 * the game's by the dry check)
 */
struct BOut {
	uint32_t prims, draws, a5, a6, tex0, tex1, vs, streams[4], strides[4],
		streams_set;
	uint32_t light[26], light_set;
};

void gxchars_cpkt_clock(double *walk_us, double *mesh_us, uint64_t *groups)
{
	*walk_us = g_cpkc.groups ? (double)(g_cpkc.walk_ns - g_cpkc.group_ns) /
					   (double)g_cpkc.groups / 1e3 :
				   0.0;
	*mesh_us = g_cpkc.meshes ? (double)g_cpkc.mesh_ns /
					   (double)g_cpkc.meshes / 1e3 :
				   0.0; /* (b_why's: the mesh's checks) */
	*groups = g_cpkc.groups;
	g_cpkc.walk_ns = g_cpkc.group_ns = g_cpkc.groups = g_cpkc.mesh_ns =
		g_cpkc.meshes = 0;
}

/*
 * the walk's ops of a segment (grown in b_why to the program's maxops: no 80 KB
 * array in every build)
 */
static struct GfxNativeOp *g_b_ops;
static uint32_t g_b_ops_cap;

/*
 * whether the order of the halves' draws shows where they overlap: blending
 * (ALPHABLENDENABLE), no depth test or write (ZENABLE, ZWRITEENABLE), a test
 * that always passes (ZFUNC D3DCMP_ALWAYS) or the stencil (STENCILENABLE); then
 * the group's ops are drawn in the game's order, op by op from both halves
 */
static int b_order_shows(void)
{
	uint32_t blend = 0, z = 1, zw = 1, zf = 4, st = 0;

	d3d8_get_render_state(27, &blend), d3d8_get_render_state(7, &z),
		d3d8_get_render_state(14, &zw);
	d3d8_get_render_state(23, &zf);
	d3d8_get_render_state(52, &st);
	return blend || !z || !zw || zf == 8 || st;
}

/*
 * the silhouette pass
 * The game's pass, after every op that is drawn (not hidden):
 * Begin (the textures kept, the target the model's shadow (cleared at the first
 * Begin of the frame: model+0x4c), TFACTOR 0x80ffffff, stage 0 the factor
 * alone, no lighting, fog or z, flat, the shadow's projection), the op's
 * streams and indices again, its DIP and the mirrored half's, End (everything
 * put back: the textures, the env mode's stage 1, TFACTOR). Its draws are
 * unlit, the same arrays and ranges the op's own draw gave. Here the ops of the
 * walk's segments are kept, and once the walk is over Begin runs once, each
 * segment's ops are one group (the segment's list slot: an unlit list beside
 * the lit one), End runs once: a mesh's silhouette is one target switch, not
 * one for each op. The silhouette's draws are all one colour, so their order
 * among themselves does not show unless the stencil is on (interleave then).
 * The game's Begin and End are called themselves (guest_thiscall), their
 * arguments the walk's: the texture records in the guest's own globals (the
 * walk writes them at its end; written first), the factor and the env mode (0
 * none, 1 reflect, 2 env: the game's local at [esp+0x20]) as at the mesh's last
 * op.
 */
#ifdef HAVE_SIL
struct SilSeg {
	uint32_t seg, nops, idx, off;
};
static struct GfxNativeOp *g_sil_ops;
static struct SilSeg *g_sil_segs;
static uint32_t g_sil_cap_ops, g_sil_cap_segs;

/*
 * room for a program's draw ops and segments (the most one mesh keeps): 1 made,
 * 0 no memory
 */
static int b_sil_room(const struct GxcProg *pr)
{
	if (pr->nsteps > g_sil_cap_ops) {
		uint32_t cap = (pr->nsteps + 63u) & ~63u;
		struct GfxNativeOp *o = (struct GfxNativeOp *)realloc(
			g_sil_ops, (size_t)cap * sizeof(*o));
		if (!o)
			return 0;
		g_sil_ops = o;
		g_sil_cap_ops = cap;
	}
	if (pr->nsegs > g_sil_cap_segs) {
		uint32_t cap = (pr->nsegs + 15u) & ~15u;
		struct SilSeg *q = (struct SilSeg *)realloc(
			g_sil_segs, (size_t)cap * sizeof(*q));
		if (!q)
			return 0;
		g_sil_segs = q;
		g_sil_cap_segs = cap;
	}
	return 1;
}

/*
 * the game's own gate (f_10033800's: the shadow mode 1, the distance under the
 * far one, the model's target)
 */
static int b_sil_gate(uint32_t model)
{
	return rd16(FFXI_SCENE_SHADOW_MODE) == 1 &&
	       rdf32(FFXI_CHARS_B_SHADOW_DIST) <
		       rdf32(FFXI_CHARS_B_SHADOW_FAR) &&
	       rd32(model + 0x48 + 8);
}

/* Begin (the game's): 1 it opened the pass */
static int b_sil_begin(uint32_t model, const struct BOut *o, uint32_t tf)
{
	wr32(FFXI_CHARS_B_TEX0, o->tex0);
	wr32(FFXI_CHARS_B_TEX1, o->tex1);
	return (guest_thiscall(FFXI_CHARS_B_SIL_BEGIN, model + 0x48, 2,
			       (uint32_t[]){ FFXI_CHARS_B_TEX0, tf }) &
		0xff) != 0;
}
static void b_sil_end(uint32_t model, uint32_t envmode)
{
	guest_thiscall(FFXI_CHARS_B_SIL_END, model + 0x48, 1,
		       (uint32_t[]){ envmode });
}

/*
 * the op's streams and indices as the game sets them before the silhouette's
 * DIP (1002f130 for streams 0 to 2, 3 not set when its cache holds none,
 * f_1002f1a0's shader, SetIndices)
 */
static void b_sil_streams(uint32_t vsh, const uint32_t *vb, uint32_t ib)
{
	if (vsh)
		d3d8_host_vs(vsh);
	d3d8_host_stream(0, vb[0], 12), d3d8_host_stream(1, vb[1], 12),
		d3d8_host_stream(2, vb[2], 8);
	d3d8_host_indices(ib, 0);
}

/*
 * the whole pass at the walk's end (rec 0: groups to the back end; 2, the dry
 * check's: each draw recorded, nothing drawn)
 */
static void b_sil_run(const struct GxcProg *pr, uint32_t model, uint32_t vsh,
		      const uint32_t *vb, uint32_t ib, struct GfxNative *pass,
		      int mirror, int rec, struct BOut *o, uint32_t tf,
		      uint32_t envmode, uint32_t nsegs)
{
	if (!b_sil_begin(model, o, tf))
		return;
	b_sil_streams(vsh, vb, ib);
	const uint32_t halves = mirror ? 2u : 1u;
	uint32_t st = 0;

	d3d8_get_render_state(52, &st);
	for (uint32_t k = 0; k < nsegs; ++k) {
		const struct SilSeg *sg = &g_sil_segs[k];

		if (rec) {
			/*
			 * (op by op, a half and then the mirrored one: the
			 * draws as recorded one by one; the streams of the
			 * mirrored half set as the game's, then put back)
			 */
			g_rec_sil = 1;
			for (uint32_t i = 0; i < sg->nops; ++i) {
				const struct GfxNativeOp *op =
					&g_sil_ops[sg->off + i];

				rec_dip(op->prim, op->first,
					op->count == 0 ? 0 :
					op->prim == 4  ? op->count / 3 :
							 op->count - 2);
				if (mirror) {
					d3d8_host_stream(0, vb[3], 12);
					d3d8_host_stream(1, vb[4], 12);
					rec_dip(op->prim, op->first,
						op->count == 0 ? 0 :
						op->prim == 4  ? op->count / 3 :
								 op->count - 2);
					d3d8_host_stream(0, vb[0], 12);
					d3d8_host_stream(1, vb[1], 12);
				}
			}
			g_rec_sil = 0;
			continue;
		}
		struct GfxNative grp = pass[0];

		grp.nops = sg->nops, grp.ops = &g_sil_ops[sg->off],
		grp.idx = pr->idx, grp.half = mirror ? &pass[1] : NULL;
		grp.list = &pr->segs[sg->seg].list;
		grp.pal_seg = sg->seg;
		grp.interleave = (uint8_t)(st != 0);
		grp.resend = (uint8_t)(k == 0);
		if (!d3d8_native_group(&grp, sg->nops * halves,
				       sg->idx * halves))
			++g_b.refused;
		++g_b.sil_groups;
		g_b.sil_ops += sg->nops;
	}
	if (mirror) {
		/* the game's silhouette leaves the mirrored half's */
		d3d8_host_stream(0, vb[3], 12);
		d3d8_host_stream(1, vb[4], 12);
	}
	b_sil_end(model, envmode);
}
#endif

/*
 * The walk. rec 0: drawn (groups given to the back end), the guest's state
 * written; 1 and 2 (the dry check): the device's state set as the game sets it,
 * each draw recorded (rec_dip), nothing drawn and the guest's counters and
 * caches left (in o); with the silhouette pass on (charssil), 1 runs it as the
 * game does, Begin and End around each op, and 2 as stage B does, once the walk
 * is over (the dry check compares the two, and the first with the game's).
 */
static void b_walk(struct GxcMesh *m, uint32_t res, uint32_t model,
		   uint32_t vbuf, struct GfxNative *pass, int mirror, int rec,
		   struct BOut *o)
{
	struct GxcProg *pr = m->prog;
	const uint32_t dev = rd32(FFXI_SCENE_DEV), envcfg = rd8(dev + 0x921),
		       tint = rd32(FFXI_SCENE_TINT);
	const int clog = !rec &&
			 GXC_LOG_NOW(); /* (FFXI_GX_CHARS_LOG=<frame>) */
	memset(o, 0, sizeof(*o));
	wf_frame(dev);
	/*
	 * the prologue (1002dc10): the vertex shader's cache 0, the skin's
	 * globals (read by its skin alone)
	 */
	o->vs = 0;
	wr32(FFXI_CHARS_B_SKIN_PALETTE, rd32(FFXI_SCENE_PALETTE));
	{
		uint32_t counts = rd32(res + 0x42), desc = rd32(res + 0x48);

		wr16(FFXI_CHARS_B_SKIN_COUNTS, rd16(counts));
		wr16(FFXI_CHARS_B_SKIN_COUNTS + 2, rd16(counts + 2));
		wr32(FFXI_CHARS_B_SKIN_DESC, desc);
		wr32(FFXI_CHARS_B_SKIN_WEIGHTED, desc + 4u * rd16(counts));
	}
	/* the mesh's state (1002de5c) */
	uint32_t tf = b_tfactor(rd32(FFXI_CHARS_B_COLOR), tint);

	d3d8_host_rs(60, tf);
	d3d8_host_texture(0, 0);
	o->tex0 = o->tex1 = 0;
	d3d8_host_tss(0, 2, 0);
	d3d8_host_tss(0, 5, 0);
	d3d8_host_tss(1, 1, 5), d3d8_host_tss(1, 3, 3), d3d8_host_tss(1, 4, 6),
		d3d8_host_tss(1, 6, 3);
	d3d8_host_tss(1, 0x18, 0);
	d3d8_host_tss(1, 0xb, 0);
	b_hide_set(model, rd8(res + 0x33));
	/* the stream */
	const uint32_t ib = rd32(vbuf + 0x40), vsh = rd32(vbuf + 0x64),
		       vb[5] = { rd32(vbuf + 0x44), rd32(vbuf + 0x48),
				 rd32(vbuf + 0x4c), rd32(vbuf + 0x50),
				 rd32(vbuf + 0x54) };
	int hidden = 0, have_tex = 0;
	/*
	 * (the walk's first group, or the first after a material record:
	 * struct GfxNative.resend)
	 */
	int fresh = 1;
	struct GfxNativeOp *const ops =
		g_b_ops; /* (b_why sized it: pr->maxops) */
	uint32_t nops = 0, seg = ~0u, seg_idx = 0;
#ifdef HAVE_SIL
	/*
	 * the silhouette pass (the lever; b_why made room for it): the
	 * segments' ops kept for the end of the walk
	 */
	const int sil = g_sil && b_sil_gate(model);
	uint32_t nsil = 0, nsilops = 0, envmode = 0;
	int sil_any = 0;
#endif
	for (uint32_t i = 0; i <= pr->nsteps; ++i) {
		const struct GxcStep *s = i < pr->nsteps ? &pr->steps[i] : NULL;

		if (nops && (!s || s->kind == GXC_STEP_MAT ||
			     s->kind == GXC_STEP_TEX)) {
			/*
			 * the segment's draws (the state now theirs): one
			 * packet, both halves
			 */
			if (!rec) {
				struct GfxNative grp = pass[0];

				grp.nops = nops, grp.ops = ops,
				grp.idx = pr->idx,
				grp.half = mirror ? &pass[1] : NULL;
				grp.list = &pr->segs[seg].list;
				grp.interleave = (uint8_t)b_order_shows();
				grp.pal_seg = seg;
				grp.resend = (uint8_t)fresh;
				const uint32_t halves = mirror ? 2u : 1u;

				if (clog)
					rt_log("[gxchars] grp: model %08x res %08x seg %u ops %u indices %u halves %u resend %u textured %d pos %08x/%08x nrm %08x/%08x\n",
					       model, res, seg, nops, seg_idx,
					       halves, fresh, have_tex, vb[0],
					       vb[3], vb[1], vb[4]);
				/*
				 */
				const uint64_t tg0 =
					g_cpkc.on ? rt_monotonic_ns() : 0;
				if (!d3d8_chars_group(&grp, nops * halves,
						      seg_idx * halves,
						      &pr->segs[seg].cpkt))
					++g_b.refused;
				if (tg0)
					g_cpkc.group_ns +=
						rt_monotonic_ns() - tg0,
						g_cpkc.groups++;
				++g_b.groups, g_b.ops += nops,
					g_b.untextured += !have_tex;
				fresh = 0;
			}
#ifdef HAVE_SIL
			if (sil && rec != 1) {
				if (nsil < g_sil_cap_segs &&
				    nsilops + nops <= g_sil_cap_ops) {
					struct SilSeg *sg = &g_sil_segs[nsil++];

					sg->seg = seg, sg->nops = nops,
					sg->idx = seg_idx, sg->off = nsilops;
					memcpy(&g_sil_ops[nsilops], ops,
					       (size_t)nops * sizeof(*ops));
					nsilops += nops;
				}
			}
#endif
			nops = 0;
			seg_idx = 0;
		}
		if (!s)
			break;
		const uint32_t p = s->at;

		if (s->kind == GXC_STEP_MAT) {
			const uint32_t r = p + 2;

			fresh = 1;
			uint32_t cls = (rd32(r + 0xc) >> 8) & 15;

			if (rd8(vbuf + 0x69) && rd16(r + 0x1c))
				cls = 8;
			hidden = rd8(model + 0xa8 + cls) != 0;
			const float f = rdf32(r + 0x10);

			for (uint32_t k = 0; k < 4; ++k) {
				const uint32_t L =
					FFXI_SCENE_ACTOR_LIGHTS + 0x68u * k;
				if (!rd32(L))
					continue;
				for (uint32_t w = 0; w < 26; ++w)
					o->light[w] = rd32(L + 4 * w);
				for (uint32_t c = 1; c <= 3; ++c)
					o->light[c] =
						f2u_(f * u2f_(o->light[c]));
				o->light_set = 1;
				b_light(k, o->light);
			}
			uint32_t amb = 0;

			for (uint32_t c = 0; c < 3; ++c) {
				uint32_t v = ftol32(
					(double)rd8(FFXI_SCENE_ACTOR_AMBIENT +
						    c) *
					(double)f);
				amb |= (v > 0xff ? 0xffu : v) << (8 * c);
			}
			amb |= (uint32_t)rd8(FFXI_SCENE_ACTOR_AMBIENT + 3)
			       << 24;
			d3d8_host_rs(139, amb);
			const uint32_t envp = rd32(FFXI_SCENE_ENV_TEX);
			const char *envpath = "none";
#ifdef HAVE_SIL
			envmode = 0;
#endif
			if (rd16(r + 0xe) && envp && rd32(envp) &&
			    envcfg == 1) {
				envpath = "env";
#ifdef HAVE_SIL
				envmode = 2;
#endif
				tf = (tf & 0xffffffu) |
				     ftol32((double)rdf32(r + 0x24) *
					    (double)rdf32(FFXI_CHARS_B_HALF))
					     << 24;
				d3d8_host_rs(60, tf);
				d3d8_host_tss(1, 1, 0x12),
					d3d8_host_tss(1, 3, 2),
					d3d8_host_tss(1, 4, 7),
					d3d8_host_tss(1, 6, 2);
				uint32_t xf[16];

				for (uint32_t w = 0; w < 16; ++w)
					xf[w] = rd32(FFXI_CHARS_B_ENV_XF +
						     4 * w);
				d3d8_host_transform(0x11, xf);
				d3d8_host_tss(1, 0x18, 3);
				d3d8_host_tss(1, 0xb, 0x10001);
				o->tex1 = 0;
				uint32_t t = rd32(rd32(envp) + 0x30);

				if (t)
					o->tex1 = t,
					d3d8_host_texture(
						1, rd32(t + 0x40) ?
							   rd32(t + 0x40) :
							   rd32(t + 0x44));
				++g_b.env;
			} else if (!(rdf32(r + 0x28) == 0.0f) && envcfg == 1) {
				envpath = "reflect";
#ifdef HAVE_SIL
				envmode = 1;
#endif
				tf = (tf & 0xffffffu) |
				     ftol32((double)rdf32(r + 0x24) *
					    (double)rdf32(FFXI_CHARS_B_HALF))
					     << 24;
				d3d8_host_rs(60, tf);
				d3d8_host_tss(1, 1, 0x12),
					d3d8_host_tss(1, 3, 2),
					d3d8_host_tss(1, 4, 7),
					d3d8_host_tss(1, 6, 2);
				uint32_t xf[16];

				for (uint32_t w = 0; w < 16; ++w)
					xf[w] = rd32(FFXI_CHARS_B_REFLECT_XF +
						     4 * w);
				d3d8_host_transform(0x11, xf);
				d3d8_host_tss(1, 0x18, 3);
				d3d8_host_tss(1, 0xb, 0x30001);
				uint32_t t = rd32(FFXI_CHARS_B_REFLECT_TEX);

				o->tex1 = t;
				if (t)
					d3d8_host_texture(
						1, rd32(t + 0x40) ?
							   rd32(t + 0x40) :
							   rd32(t + 0x44));
				++g_b.env;
			} else {
				d3d8_host_tss(1, 1, 5), d3d8_host_tss(1, 3, 3),
					d3d8_host_tss(1, 4, 6),
					d3d8_host_tss(1, 6, 3);
				d3d8_host_tss(1, 0x18, 0);
				d3d8_host_tss(1, 0xb, 0);
				tf = b_tfactor(rd32(r), tint);
				d3d8_host_rs(60, tf);
			}
			if (clog)
				rt_log("[gxchars] mat: model %08x res %08x r %08x word %08x f %.4f tint %08x tf %08x amb %08x class %u hidden %d env %s tex1 %08x\n",
				       model, res, r, rd32(r), (double)f, tint,
				       tf, amb, cls, hidden, envpath, o->tex1);
			continue;
		}
		if (s->kind == GXC_STEP_TEX) {
			d3d8_host_tss(0, 2, 2);
			d3d8_host_tss(0, 5, 2);
			if (!(rd8(p) & 1)) {
				/*
				 * resolved once by name, the result kept in the
				 * stream (as the game, and scene.c)
				 */
				uint32_t t = guest_thiscall(
					FFXI_SCENE_TEX_FIND,
					rd32(FFXI_SCENE_TEX_MGR), 2,
					(uint32_t[]){ p + 2, res });
				wr8(p, rd8(p) | 1);
				wr32(p + 2, t);
			}
			const uint32_t t = rd32(p + 2);

			if (t && t != o->tex0)
				o->tex0 = t,
				d3d8_host_texture(0, rd32(t + 0x40) ?
							     rd32(t + 0x40) :
							     rd32(t + 0x44));
			have_tex = 1;
			if (clog)
				rt_log("[gxchars] tex: model %08x res %08x t %08x va %08x (+0x40 %08x, +0x44 %08x)\n",
				       model, res, t,
				       t ? (rd32(t + 0x40) ? rd32(t + 0x40) :
							     rd32(t + 0x44)) :
					   0u,
				       t ? rd32(t + 0x40) : 0u,
				       t ? rd32(t + 0x44) : 0u);
			continue;
		}
		if (s->kind != GXC_STEP_DRAW)
			continue;
		const uint32_t n = s->n;

		if (!hidden) {
			/*
			 * (each as the game's: the shader, streams 0-2 (3
			 * cleared in its cache alone), the indices; then the
			 * mirrored half's streams 0 and 1)
			 */
			o->vs = vsh;
			if (vsh)
				d3d8_host_vs(vsh);
			const uint32_t strides[4] = { 12, 12, 8, 0 };

			for (uint32_t k = 0; k < 4; ++k) {
				o->streams[k] = k < 3 ? vb[k] : 0,
				o->strides[k] = strides[k];
				if (o->streams[k])
					d3d8_host_stream(k, o->streams[k],
							 strides[k]);
			}
			o->streams_set = 1;
			d3d8_host_indices(ib, 0);
			if (rec)
				rec_dip(s->prim, s->first, n);
			o->prims += n;
			o->draws += 1;
			if (mirror) {
				o->streams[0] = vb[3];
				o->streams[1] = vb[4];
				if (vb[3])
					d3d8_host_stream(0, vb[3], 12);
				if (vb[4])
					d3d8_host_stream(1, vb[4], 12);
				if (rec)
					rec_dip(s->prim, s->first, n);
				o->prims += n;
				o->draws += 1;
			}
#ifdef HAVE_SIL
			if (sil) {
				sil_any = 1;
				o->draws += mirror ? 2u : 1u;
				if (rec == 1 && b_sil_begin(model, o, tf)) {
					b_sil_streams(vsh, vb, ib);
					g_rec_sil = 1;
					rec_dip(s->prim, s->first, n);
					if (mirror) {
						d3d8_host_stream(0, vb[3], 12);
						d3d8_host_stream(1, vb[4], 12);
						rec_dip(s->prim, s->first, n);
					}
					g_rec_sil = 0;
					b_sil_end(model, envmode);
				}
			}
#endif
			if (!n) {
				/*
				 * (the game's DIP of no primitives draws
				 * nothing; the segment's other ops drawn:
				 * gfx_gx.c's group refuses a count of 0)
				 */
				++g_b.empty;
				goto counted;
			}
			if (!nops)
				seg = s->seg;
			ops[nops].prim = s->prim, ops[nops].first = s->first,
			ops[nops].count = s->count;
			ops[nops].lo = s->lo;
			ops[nops].hi = s->hi;
			++nops;
			seg_idx += s->count;
		}
counted:
		if (s->prim == 4)
			o->a5 += 3 * n;
		else
			o->a6 += n + 2;
	}
#ifdef HAVE_SIL
	if (sil && sil_any && rec != 1) {
		if (!rec)
			++g_b.sil_meshes;
		b_sil_run(pr, model, vsh, vb, ib, pass, mirror, rec, o, tf,
			  envmode, nsil);
	}
#endif
}

/* the walk's guest writes, as the game's draw leaves them */
static void b_out(const struct BOut *o, Guest *g, uint32_t model)
{
	wr32(FFXI_CHARS_B_VS, o->vs);
	wr32(FFXI_CHARS_B_TEX0, o->tex0);
	wr32(FFXI_CHARS_B_TEX1, o->tex1);
	if (o->streams_set)
		for (uint32_t k = 0; k < 4; ++k) {
			wr32(FFXI_CHARS_B_STREAMS + 4 * k, o->streams[k]);
			wr32(FFXI_CHARS_B_STRIDES + 4 * k, o->strides[k]);
		}
	if (o->light_set)
		for (uint32_t w = 0; w < 26; ++w)
			wr32(FFXI_CHARS_B_LIGHT_COPY + 4 * w, o->light[w]);
	wr32(FFXI_CHARS_B_PRIMS, rd32(FFXI_CHARS_B_PRIMS) + o->prims);
	wr32(FFXI_CHARS_B_DRAWS, rd32(FFXI_CHARS_B_DRAWS) + o->draws);
	uint32_t a5 = rt_arg(g, 4), a6 = rt_arg(g, 5);

	if (a5)
		wr32(a5, o->a5);
	if (a6)
		wr32(a6, o->a6);
	wr8(model + 0xb8, 1);
}

/*
 * why the mesh is left to stage A (B_WHY), -1 none: its program made (or made
 * again) here
 */
static int b_why(struct GxcMesh *m, uint32_t res, uint32_t model, uint32_t vbuf)
{
	const uint32_t dev = rd32(FFXI_SCENE_DEV);

	if (!dev)
		return 7;
	if (rd8(FFXI_SCENE_SHINE) && rd32(FFXI_CHARS_B_SHINE_TEX))
		return 1;
	if (rd8(FFXI_CHARS_B_PROJECT))
		return 2;
	/*
	 * the silhouette pass's gate open, and the charssil lever on: made here
	 * (room below)
	 */
	int sil = 0;

	if (rd16(FFXI_SCENE_SHADOW_MODE) == 1 &&
	    rdf32(FFXI_CHARS_B_SHADOW_DIST) < rdf32(FFXI_CHARS_B_SHADOW_FAR) &&
	    rd32(model + 0x48 + 8)) {
#ifdef HAVE_SIL
		if (!g_sil)
#endif
			return 3;
#ifdef HAVE_SIL
		sil = 1;
#endif
	}
	if (rd8(dev + 0x828)) {
		/*
		 * (the DIP wrapper f_1000cc00 draws twice when f_1000ca00 says
		 * so: device+0x828, the feature, and the target one of the
		 * second-target pair's; its answer asked of the game, a mesh's
		 * draws all into one target)
		 */
		static uint32_t out;

		if (!out)
			out = gheap_alloc(8, 1);
		if (!out || (guest_thiscall(FFXI_CHARS_B_DOUBLE, dev, 2,
					    (uint32_t[]){ out, out + 4 }) &
			     0xff))
			return 4;
	}
	if (!d3d8_native_shape_ok(rd32(vbuf + 0x64)))
		return 5;
	if (d3d8_world_index_size(m->ib) != 2)
		return 6;
	if (!m->prog && m->prog_refused &&
	    m->prog_refused == rd32(res + 0x36) &&
	    g_frame - m->prog_frame < GXC_REMARK_FRAMES)
		/* refused recently: not tried again for the same stream */
		return ++g_b.compile_why[m->prog_why], 0;
	if (!m->prog || !gxc_prog_same(m, res)) {
		if (m->prog)
			for (uint32_t i = 0; i < m->prog->nsegs; ++i)
				if (m->prog->segs[i].list)
					release_list(m->prog->segs[i].list),
						m->prog->segs[i].list = NULL;
		uint32_t ibsize = 0, ibmem = d3d8_world_vmem(m->ib, &ibsize);
		int r = ibmem ? gxc_cache_compile(&g_cache, m, res, ibmem,
						  ibsize) :
				GXC_COMPILE_RANGE;
		if (r != GXC_COMPILE_OK) {
			m->prog_refused = rd32(res + 0x36),
			m->prog_why = (uint8_t)(r < GXC_COMPILE_COUNT ? r : 0),
			m->prog_frame = g_frame;
			return ++g_b.compile_why[m->prog_why], 0;
		}
		m->prog_refused = 0;
		++g_b.compiled;
		g_b.prog_kb += (m->prog->bytes + 1023) >> 10;
	}
	if (m->prog->maxops > g_b_ops_cap) {
		uint32_t cap = (m->prog->maxops + 63u) & ~63u;
		struct GfxNativeOp *o = (struct GfxNativeOp *)realloc(
			g_b_ops, (size_t)cap * sizeof(*o));
		if (!o)
			return ++g_b.compile_why[GXC_COMPILE_MEMORY], 0;
		g_b_ops = o;
		g_b_ops_cap = cap;
	}
#ifdef HAVE_SIL
	if (sil && !b_sil_room(m->prog))
		return 3;
#endif
	(void)sil;
	return -1;
}

/*
 * the B dry check: the walk without drawing, then the game's draw, their draws'
 * states compared
 */
static void b_dry(Guest *g, struct GxcMesh *m, uint32_t res, uint32_t model,
		  uint32_t vbuf, int mirror)
{
	const uint32_t sb = d3d8_state_bytes();
	uint8_t *s0 = (uint8_t *)malloc(3 * (size_t)sb);

	if (!s0)
		return (void)rt_orig_mesh_draw(g);
	uint8_t *fin = s0 + sb;
#ifdef HAVE_SIL
	uint8_t *fin2 = s0 + 2 * (size_t)sb;
#endif
	d3d8_state_save(s0);
	/*
	 * (what the walk unbinds may have no other reference: kept for the put
	 * back)
	 */
	d3d8_state_hold(s0, 1);
	struct BOut o;
	/*
	 * (the hide flags the walk sets, put back before the game's draw and
	 * compared after it: the game's draw would otherwise obey the walk's)
	 */
	uint8_t hide0[16], hide_walk[16];

	for (uint32_t k = 0; k < 16; ++k)
		hide0[k] = rd8(model + 0xa8 + k);
	g_rec_walk.n = 0;
	g_rec_to = &g_rec_walk;
	b_walk(m, res, model, vbuf, NULL, mirror, 1, &o);
	g_rec_to = NULL;
	for (uint32_t k = 0; k < 16; ++k)
		hide_walk[k] = rd8(model + 0xa8 + k);
	d3d8_state_save(fin);
	char defwhat[240];

	defwhat[0] = 0;
#ifdef HAVE_SIL
	if (g_sil && b_sil_gate(model)) {
		/*
		 * (charssil) the walk again from the same state with stage B's
		 * form of the pass (once the walk is over: one Begin, one End),
		 * against the first, which runs the pass as the game does, an
		 * op at a time: the main draws' states the same (what End puts
		 * back is what the walk had), the silhouette's draws the same
		 * ranges and states (but for what an unlit draw of one colour
		 * cannot show: the textures bound, the lights and ambient, the
		 * op's own against the mesh's last: d3d8_state_diff_unlit), the
		 * end's state and the walk's outputs the same
		 */
		d3d8_state_load(s0);
		struct BOut o2;

		g_rec_def.n = 0;
		g_rec_to = &g_rec_def;
		b_walk(m, res, model, vbuf, NULL, mirror, 2, &o2);
		g_rec_to = NULL;
		d3d8_state_save(fin2);
		/* the two streams of draws compared kind by kind */
		for (int kind = 0; kind < 2 && !defwhat[0]; ++kind) {
			uint32_t a = 0, b = 0;

			for (; 1;) {
				/*
				 * (the silhouette's draws of no primitives, the
				 * game's DIP of nothing, are not made: left out
				 * of both)
				 */
				while (a < g_rec_walk.n &&
				       (g_rec_walk.sil[a] != kind ||
					(kind && !g_rec_walk.dip[3 * a + 2])))
					++a;
				while (b < g_rec_def.n &&
				       (g_rec_def.sil[b] != kind ||
					(kind && !g_rec_def.dip[3 * b + 2])))
					++b;
				if (a >= g_rec_walk.n || b >= g_rec_def.n) {
					if (a < g_rec_walk.n || b < g_rec_def.n)
						snprintf(
							defwhat,
							sizeof(defwhat),
							"deferred pass: %s draws differ in number",
							kind ? "silhouette" :
							       "main");
					break;
				}
				if (memcmp(g_rec_walk.dip + 3 * a,
					   g_rec_def.dip + 3 * b, 12)) {
					snprintf(
						defwhat, sizeof(defwhat),
						"deferred pass: %s draw (%u, %u, %u), an op at a time (%u, %u, %u)",
						kind ? "silhouette" : "main",
						g_rec_def.dip[3 * b],
						g_rec_def.dip[3 * b + 1],
						g_rec_def.dip[3 * b + 2],
						g_rec_walk.dip[3 * a],
						g_rec_walk.dip[3 * a + 1],
						g_rec_walk.dip[3 * a + 2]);
					break;
				}
				char d[120];

				if ((kind ? d3d8_state_diff_unlit :
					    d3d8_state_diff)(
					    g_rec_def.st + (size_t)b * sb,
					    g_rec_walk.st + (size_t)a * sb, d,
					    sizeof(d))) {
					snprintf(
						defwhat, sizeof(defwhat),
						"deferred pass: %s draw's state: %s (deferred/an op at a time)",
						kind ? "silhouette" : "main",
						d);
					break;
				}
				++a;
				++b;
			}
		}
		{
			char d[120];

			if (!defwhat[0] &&
			    d3d8_state_diff(fin2, fin, d, sizeof(d)))
				snprintf(
					defwhat, sizeof(defwhat),
					"deferred pass: the end's state: %s (deferred/an op at a time)",
					d);
			if (!defwhat[0] &&
			    (o2.prims != o.prims || o2.draws != o.draws ||
			     o2.a5 != o.a5 || o2.a6 != o.a6 ||
			     o2.tex0 != o.tex0 || o2.tex1 != o.tex1 ||
			     o2.vs != o.vs))
				snprintf(
					defwhat, sizeof(defwhat),
					"deferred pass: the outputs: draws %u/%u primitives %u/%u",
					o2.draws, o.draws, o2.prims, o.prims);
		}
		for (uint32_t k = 0; k < g_rec_walk.n; ++k)
			g_b.dry_sil_draws += g_rec_walk.sil[k];
		++g_b.dry_sil_meshes;
	}
#endif
	for (uint32_t k = 0; k < 16; ++k)
		wr8(model + 0xa8 + k, hide0[k]);
	d3d8_state_load(s0);
	d3d8_state_hold(s0, 0);
	const uint32_t p0 = rd32(FFXI_CHARS_B_PRIMS),
		       d0 = rd32(FFXI_CHARS_B_DRAWS);
	/* (read now: the game's draw returns with its arguments popped) */
	const uint32_t a5 = rt_arg(g, 4), a6 = rt_arg(g, 5);

	g_rec_game.n = 0;
	g_rec_to = &g_rec_game;
	d3d8_set_draw_trace(rec_dip);
	rt_orig_mesh_draw(g);
	d3d8_set_draw_trace(NULL);
	g_rec_to = NULL;
	char what[320];
	int bad = 0;

	what[0] = 0;
	if (g_rec_walk.n != g_rec_game.n)
		snprintf(what, sizeof(what), "draws %u, the game's %u",
			 g_rec_walk.n, g_rec_game.n),
			bad = 1;
	for (uint32_t i = 0; !bad && i < g_rec_walk.n; ++i) {
		if (memcmp(g_rec_walk.dip + 3 * i, g_rec_game.dip + 3 * i, 12))
			snprintf(
				what, sizeof(what),
				"draw %u: (%u, %u, %u), the game's (%u, %u, %u)",
				i, g_rec_walk.dip[3 * i],
				g_rec_walk.dip[3 * i + 1],
				g_rec_walk.dip[3 * i + 2],
				g_rec_game.dip[3 * i],
				g_rec_game.dip[3 * i + 1],
				g_rec_game.dip[3 * i + 2]),
				bad = 1;
		else {
			char d[120];

			if (d3d8_state_diff(g_rec_walk.st + (size_t)i * sb,
					    g_rec_game.st + (size_t)i * sb, d,
					    sizeof(d)))
				snprintf(
					what, sizeof(what),
					"draw %u's state: %s (the walk's/the game's)",
					i, d),
					bad = 1;
		}
	}
	if (!bad) {
		char d[120];

		d3d8_state_save(s0);
		if (d3d8_state_diff(fin, s0, d, sizeof(d)))
			snprintf(what, sizeof(what),
				 "the end's state: %s (the walk's/the game's)",
				 d),
				bad = 1;
	}
	if (!bad && defwhat[0]) {
		snprintf(what, sizeof(what), "%s", defwhat);
		bad = 1;
	}
	if (!bad) {
		if (rd32(FFXI_CHARS_B_PRIMS) - p0 != o.prims ||
		    rd32(FFXI_CHARS_B_DRAWS) - d0 != o.draws ||
		    (a5 && rd32(a5) != o.a5) || (a6 && rd32(a6) != o.a6) ||
		    rd32(FFXI_CHARS_B_TEX0) != o.tex0 ||
		    rd32(FFXI_CHARS_B_TEX1) != o.tex1 ||
		    rd32(FFXI_CHARS_B_VS) != o.vs)
			snprintf(
				what, sizeof(what),
				"the guest's: primitives %u/%u draws %u/%u a5 %u/%u a6 %u/%u textures %x/%x %x/%x shader %x/%x",
				rd32(FFXI_CHARS_B_PRIMS) - p0, o.prims,
				rd32(FFXI_CHARS_B_DRAWS) - d0, o.draws,
				a5 ? rd32(a5) : 0, o.a5, a6 ? rd32(a6) : 0,
				o.a6, rd32(FFXI_CHARS_B_TEX0), o.tex0,
				rd32(FFXI_CHARS_B_TEX1), o.tex1,
				rd32(FFXI_CHARS_B_VS), o.vs),
				bad = 1;
		for (uint32_t k = 0; !bad && o.streams_set && k < 4; ++k)
			if (rd32(FFXI_CHARS_B_STREAMS + 4 * k) !=
				    o.streams[k] ||
			    rd32(FFXI_CHARS_B_STRIDES + 4 * k) != o.strides[k])
				snprintf(what, sizeof(what),
					 "the guest's stream cache %u", k),
					bad = 1;
		for (uint32_t w = 0; !bad && o.light_set && w < 26; ++w)
			if (rd32(FFXI_CHARS_B_LIGHT_COPY + 4 * w) != o.light[w])
				snprintf(what, sizeof(what),
					 "the guest's light copy, word %u", w),
					bad = 1;
		for (uint32_t k = 0; !bad && k < 16; ++k)
			if (rd8(model + 0xa8 + k) != hide_walk[k])
				snprintf(
					what, sizeof(what),
					"the model's hide flag +0x%x: %u, the game's %u",
					0xa8 + k, hide_walk[k],
					rd8(model + 0xa8 + k)),
					bad = 1;
	}
	++g_b.dry_meshes;
	g_b.dry_draws += g_rec_game.n;
	if (bad) {
		if (!g_b.dry_bad++)
			snprintf(g_b.dry_first, sizeof(g_b.dry_first),
				 "resource %08x: %s", res, what);
	}
	free(s0);
}

/*
 * the palette skin
 *
 * A stage B mesh the palette takes is not skinned here: its palette data
 * (gxc_pal_build: the bind columns, the slot table, each segment's list in the
 * shapes asked) is built once and hung on the cached mesh (struct GxcMesh.palx,
 * freed with it), its passes' arrays are the bind columns (gfx.h struct
 * GfxNative.pal), and the walk runs as ever; the back end (gfx_gx_palskin.h)
 * asks this file for the segment's list of the shape it began, for the halves'
 * blocks composed with the position and normal matrices the draw loaded (ring
 * memory, written back; an actor's bones' terms shared across its meshes), and,
 * for a group the palette does not draw, for the CPU path's arrays (made then:
 * the rest of the mesh's groups take them too). Taken when stage B walks the
 * mesh, the lever is on, no point light is among the actor's four, the fading
 * actor's rectangle is not followed, the order does not show, no material of
 * its stream takes the environment or reflection map (dev+0x921 1), the mesh's
 * skeleton is the one its data was built with, and its data is built (the rest
 * pose binding every weighted vertex within FFXI_GX_PALSKIN_GAP; the build
 * budget FFXI_GX_PALSKIN_BUILD a frame, the MEM2 floor, the cap
 * FFXI_GX_PALSKIN_KB with the least recently drawn given up past it).
 * FFXI_GX_PALSKIN_DRY=N with the lever armed: one mesh draw in N has its blocks
 * checked as GX reads them against the CPU path's skin times the draw's own
 * matrices (gxc_pal_dry_blocks).
 */
#include "gxroom.h" /* (gxroom_low: the MEM2 floor) */

enum {
	PK_REST_MAX = 32,
	/* the (P, N) a mesh draw composes for: the walk's, the silhouette's */
	PK_SETS = 4,
};
enum {
	PKW_LEVER = 0,
	PKW_ENV,
	PKW_POINT,
	PKW_FADE,
	PKW_ORDER,
	PKW_GAP,
	PKW_SKEL,
	PKW_NOREST,
	PKW_ROOM,
	PKW_CAP,
	PKW_BUDGET,
	PKW_BUILD,
	PKW_COUNT
};
static const char *const PKW_NAME[PKW_COUNT] = {
	"lever",    "env",  "point", "fade", "order",  "gap",
	"skeleton", "rest", "room",  "cap",  "budget", "memory"
};

struct PkRest {
	uint32_t sk2, hash, refs, used;
	struct GxcPalRest *r;
};
struct PkMesh {
	struct GxcMesh *m;
	struct GxcPal *pal; /* NULL: a refused build (why, at refused) */
	struct PkRest *rest;
	/* the program it was built from (struct GxcProg.serial) */
	uint32_t serial;
	uint32_t sk2, hash; /* the skeleton and its rest records' hash */
	uint32_t last, freed, refused;
	uint8_t mirror, why;
	/* the held ones, the most recently drawn first; or the grave */
	struct PkMesh *prev, *next;
	struct GfxPalSkin gp;
};

static int g_pk_on, g_pk_log;
static uint32_t g_pk_cap = 640u << 10, g_pk_build_max = 8, g_pk_builds;
static float g_pk_gap = 1e-4f;
static struct PkRest *g_pk_rest;
static float *g_pk_rest_tmp;
static struct PkMesh *g_pk_head, *g_pk_tail, *g_pk_grave;
static uint32_t g_pk_held, g_pk_held_max, g_pk_dry_n, g_pk_frame0;
static struct GfxPalStats g_pk_st;
static struct GxcPalDry g_pk_dry;
static uint64_t g_pk_since;
static struct {
	uint64_t draws, halves, taken, why[PKW_COUNT], built, built_bytes,
		evicted, freed, stale, mixed, skinned, dropped;
	uint64_t sets, blocks, block_bytes, entries, compose_ns, shapes_made,
		dry_draws;
	struct GfxPalStats
		st0; /* (the back end's counts at the window's start) */
} g_pk;
static struct {
	uint32_t sk2, frame, hash;
} g_pk_hash[16];
/* the mesh draw the palette draws (the back end's callbacks run within it) */
static struct {
	struct GxcMesh *m;
	struct PkMesh *pm;
	const float *bones;
	uint32_t nb, gen, nsets;
	int mirror, skinned, dry;
	uint64_t groups0, fell0;
	struct {
		float P[12], N[9];
		int lit;
		const float *b[2];
	} set[PK_SETS];
	/* (the first set's blocks, taken before the walk: pk_walk) */
	float *pre[2];
} g_pd;

/*
 * tests: a bit each, 0 none: 0 the second half's block composed with the first
 * half's recipes; 1 the bones' number for the composition's kept terms never
 * changed (an actor's terms taken for the next actor's meshes); 2 every group
 * given segment 0's list; 3 the fallback's arrays of the first half for both
 */
uint32_t gxchars_palskin_mutation;

static uint32_t pk_rest_hash(uint32_t sk2)
{
	const uint32_t k = (sk2 >> 4) & 15u;

	if (g_pk_hash[k].sk2 == sk2 && g_pk_hash[k].frame == g_frame && sk2)
		return g_pk_hash[k].hash;
	g_pk_hash[k].sk2 = sk2, g_pk_hash[k].frame = g_frame,
	g_pk_hash[k].hash = g1_rest_hash(sk2);
	return g_pk_hash[k].hash;
}

/*
 * the rest table of a skeleton (its rest records' hash): kept while a mesh's
 * data uses it
 */
static struct PkRest *pk_rest(uint32_t sk2, uint32_t hash)
{
	struct PkRest *fr = NULL;

	for (uint32_t i = 0; i < PK_REST_MAX; ++i) {
		struct PkRest *r = &g_pk_rest[i];

		if (r->used && r->sk2 == sk2 && r->hash == hash)
			return ++r->refs, r;
		if (!fr && (!r->used || !r->refs))
			fr = r;
	}
	if (!fr || !sk2 || !hash)
		return NULL;
	if (fr->used) {
		gxc_pal_rest_free(fr->r);
		memset(fr, 0, sizeof(*fr));
	}
	const uint32_t n = gxc_g1_rest(sk2, g_pk_rest_tmp, 256);
	struct GxcPalRest *r = n ? gxc_pal_rest_make(g_pk_rest_tmp, n) : NULL;

	if (!r)
		return NULL;
	fr->used = 1;
	fr->sk2 = sk2;
	fr->hash = hash;
	fr->refs = 1;
	fr->r = r;
	return fr;
}

static void pk_unlink(struct PkMesh *pm)
{
	if (pm->prev)
		pm->prev->next = pm->next;
	else if (g_pk_head == pm)
		g_pk_head = pm->next;
	if (pm->next)
		pm->next->prev = pm->prev;
	else if (g_pk_tail == pm)
		g_pk_tail = pm->prev;
	pm->prev = pm->next = NULL;
}

static void pk_front(struct PkMesh *pm)
{
	if (g_pk_head == pm)
		return;
	pk_unlink(pm);
	pm->next = g_pk_head;
	if (g_pk_head)
		g_pk_head->prev = pm;
	g_pk_head = pm;
	if (!g_pk_tail)
		g_pk_tail = pm;
}

static void pk_free(struct PkMesh *pm)
{
	if (pm->rest && pm->rest->refs)
		--pm->rest->refs;
	gxc_pal_free(pm->pal);
	free(pm);
}

/*
 * (gxc_palx_free) the mesh freed: GX is past its last draw (the cache's grave)
 */
static void pk_palx_free(void *palx)
{
	struct PkMesh *pm = (struct PkMesh *)palx;

	if (pm->pal)
		g_pk_held -= pm->pal->bytes;
	pk_unlink(pm);
	++g_pk.freed;
	pk_free(pm);
}

/*
 * a mesh's data given up while the mesh stays (the cap, a stale program): freed
 * once GX is past its last call
 */
static void pk_drop(struct GxcMesh *m)
{
	struct PkMesh *pm = (struct PkMesh *)m->palx;

	if (!pm)
		return;
	m->palx = NULL;
	if (pm->pal)
		g_pk_held -= pm->pal->bytes;
	pk_unlink(pm);
	pm->freed = g_frame;
	pm->next = g_pk_grave;
	g_pk_grave = pm;
}

static void pk_frame(void)
{
	for (struct PkMesh **pp = &g_pk_grave; *pp;) {
		struct PkMesh *pm = *pp;

		if (g_frame - pm->freed >= GXC_GRAVE_FRAMES)
			*pp = pm->next, pk_free(pm);
		else
			pp = &pm->next;
	}
	g_pk_builds = 0;
}

static void pk_written(const void *p, uint32_t bytes)
{
	const struct D3d8NativeBackend *be = d3d8_native_backend_get();

	if (be && be->written && p && bytes)
		be->written(p, bytes);
}

static const void *pk_list(void *owner, uint32_t seg, uint32_t shape,
			   uint32_t *bytes, uint32_t *prims, uint32_t *refs);
static int pk_blocks(void *owner, const float P[12], const float N[9], int lit,
		     const float *out[2]);
static int pk_skin(void *owner, struct GfxNative *h0, struct GfxNative *h1);

/*
 * whether a material record of the mesh's stream takes the environment or the
 * reflection's map now (b_walk's tests)
 */
static int pk_env(const struct GxcProg *pr)
{
	const uint32_t dev = rd32(FFXI_SCENE_DEV),
		       envp = rd32(FFXI_SCENE_ENV_TEX);
	if (!dev || rd8(dev + 0x921) != 1)
		return 0;
	const int envmap = envp && rd32(envp);

	for (uint32_t i = 0; i < pr->nsteps; ++i)
		if (pr->steps[i].kind == GXC_STEP_MAT) {
			const uint32_t r = pr->steps[i].at + 2;

			if ((rd16(r + 0xe) && envmap) ||
			    !(rdf32(r + 0x28) == 0.0f))
				return 1;
		}
	return 0;
}

/* the mesh's data built (pm), or why not (PKW_*) */
static int pk_build(struct GxcMesh *m, int mirror, uint32_t sk2, uint32_t hash)
{
	struct PkMesh *pm = (struct PkMesh *)m->palx;

	if (pm && !pm->pal && pm->serial == m->prog->serial &&
	    pm->mirror == (uint8_t)mirror && pm->sk2 == sk2 &&
	    g_frame - pm->refused < GXC_REMARK_FRAMES)
		return pm->why; /* refused recently: not tried again */
	if (pm) {
		pk_drop(m);
		++g_pk.stale;
	}
	if (g_pk_builds >= g_pk_build_max)
		return PKW_BUDGET;
	if (gxroom_low())
		return PKW_ROOM;
	++g_pk_builds;
	pm = (struct PkMesh *)calloc(1, sizeof(*pm));
	if (!pm)
		return PKW_BUILD;
	pm->m = m, pm->serial = m->prog->serial, pm->mirror = (uint8_t)mirror,
	pm->sk2 = sk2, pm->hash = hash, pm->refused = g_frame;
	m->palx = pm;
	pm->rest = m->nw ? pk_rest(sk2, hash) : NULL;
	if (m->nw && !pm->rest)
		return pm->why = PKW_NOREST;
	const int rc = gxc_pal_build(m, m->prog, pm->rest ? pm->rest->r : NULL,
				     mirror, g_pk_gap,
				     7u /* (WL_GX_LIST_FORMAT) */, 0, &pm->pal);
	if (rc != GXC_PAL_OK)
		return pm->why = (uint8_t)(rc == GXC_PAL_GAP	? PKW_GAP :
					   rc == GXC_PAL_NOREST ? PKW_NOREST :
								  PKW_BUILD);
	/*
	 * the cap: the least recently drawn given up for it (not those of this
	 * frame, which GX may read now)
	 */
	while (g_pk_held + pm->pal->bytes > g_pk_cap && g_pk_tail &&
	       g_pk_tail->last != g_frame) {
		++g_pk.evicted;
		pk_drop(g_pk_tail->m);
	}
	if (g_pk_held + pm->pal->bytes > g_pk_cap) {
		gxc_pal_free(pm->pal);
		pm->pal = NULL;
		return pm->why = PKW_CAP;
	}
	struct GxcPal *p = pm->pal;

	pk_written(p->pos, 12u * p->nv);
	pk_written(p->nrm, 12u * p->nv);
	for (uint32_t k = 0; k < p->nsegs; ++k)
		pk_written(p->seg[k].list[GXC_PAL_SHAPE_LIT],
			   p->seg[k].bytes[GXC_PAL_SHAPE_LIT]);
	g_pk_held += p->bytes, g_pk_held_max = g_pk_held > g_pk_held_max ?
						       g_pk_held :
						       g_pk_held_max;
	++g_pk.built;
	g_pk.built_bytes += p->bytes;
	pm->gp.pos = (const uint32_t *)(const void *)p->pos,
	pm->gp.nrm = (const uint32_t *)(const void *)p->nrm;
	pm->gp.owner = &g_pd, pm->gp.list = pk_list, pm->gp.blocks = pk_blocks,
	pm->gp.skin = pk_skin, pm->gp.st = &g_pk_st;
	pk_front(pm);
	return -1;
}

/*
 * why the mesh is not drawn by the palette at this draw (PKW_*), -1 it is (its
 * data built)
 */
static int pk_why(Guest *g, struct GxcMesh *m, uint32_t model, int mirror)
{
	if (!g_pk_on)
		return PKW_LEVER;
	for (uint32_t k = 0; k < 4; ++k)
		if (rd32(FFXI_SCENE_ACTOR_LIGHTS + 0x68u * k) == 1)
			/*
			 * (a point light: its choice reads the arrays' box,
			 * b_light's type 1)
			 */
			return PKW_POINT;
	if (d3d8_native_needs_box())
		return PKW_FADE;
	if (b_order_shows())
		return PKW_ORDER;
	if (pk_env(m->prog))
		return PKW_ENV;
	const uint32_t sk2 = g1_sk2(g->ecx, model), hash = pk_rest_hash(sk2);
	struct PkMesh *pm = (struct PkMesh *)m->palx;

	if (!pm || !pm->pal || pm->serial != m->prog->serial ||
	    pm->mirror != (uint8_t)mirror) {
		const int w = pk_build(m, mirror, sk2, hash);

		if (w >= 0)
			return w;
		pm = (struct PkMesh *)m->palx;
	}
	if (m->nw && (pm->sk2 != sk2 || pm->hash != hash))
		/*
		 * (conservative: the composition uses the rest table the data
		 * was built with, exact for its columns)
		 */
		return PKW_SKEL;
	return -1;
}

static const void *pk_list(void *owner, uint32_t seg, uint32_t shape,
			   uint32_t *bytes, uint32_t *prims, uint32_t *refs)
{
	(void)owner;
	struct PkMesh *pm = g_pd.pm;
	struct GxcPal *p = pm ? pm->pal : NULL;
	struct GxcMesh *m = g_pd.m;

	if (gxchars_palskin_mutation & 4u)
		seg = 0;
	if (!p || seg >= p->nsegs || shape >= GXC_PAL_SHAPES)
		return NULL;
	if (!p->seg[seg].list[shape]) {
		/*
		 * (an unlit shape asked for the first time: the silhouette's;
		 * every segment's made, counted in the cap)
		 */
		int any = 0;

		for (uint32_t k = 0; k < p->nsegs; ++k)
			any |= p->seg[k].list[shape] != NULL;
		if (any || !m->prog || m->prog->serial != pm->serial)
			return NULL;
		const uint32_t before = p->bytes;

		if (!gxc_pal_add_shape(p, m, m->prog, (int)shape))
			return NULL;
		g_pk_held += p->bytes - before,
			g_pk_held_max = g_pk_held > g_pk_held_max ?
						g_pk_held :
						g_pk_held_max;
		for (uint32_t k = 0; k < p->nsegs; ++k)
			pk_written(p->seg[k].list[shape],
				   p->seg[k].bytes[shape]);
		++g_pk.shapes_made;
		if (!p->seg[seg].list[shape])
			return NULL;
	}
	*bytes = p->seg[seg].bytes[shape], *prims = p->seg[seg].nprim,
	*refs = p->seg[seg].nref;
	return p->seg[seg].list[shape];
}

static int pk_blocks(void *owner, const float P[12], const float N[9], int lit,
		     const float *out[2])
{
	static const float IDN[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	(void)owner;
	struct PkMesh *pm = g_pd.pm;
	struct GxcPal *p = pm ? pm->pal : NULL;

	if (!p || !p->nslots)
		return 0;
	const float *Nn = lit ? N : IDN;

	for (uint32_t k = 0; k < g_pd.nsets; ++k)
		if (g_pd.set[k].lit == lit &&
		    !memcmp(g_pd.set[k].P, P, sizeof(g_pd.set[k].P)) &&
		    !memcmp(g_pd.set[k].N, Nn, sizeof(g_pd.set[k].N))) {
			out[0] = g_pd.set[k].b[0];
			out[1] = g_pd.set[k].b[1];
			return 1;
		}
	const int halves = 1 + (g_pd.mirror != 0);
	const uint32_t bytes = 96u * p->nslots;
	const uint64_t t0 = rt_monotonic_ns();
	float *b[2] = { NULL, NULL };

	for (int h = 0; h < halves; ++h) {
		/*
		 * (the first set's blocks were taken by pk_walk before the
		 * walk, the others now)
		 */
		b[h] = g_pd.pre[h] ? g_pd.pre[h] : ring_take(bytes),
		g_pd.pre[h] = NULL;
		if (!b[h])
			return 0;
		gxc_pal_compose_ctx(p, g_pd.bones, g_pd.nb, P, Nn,
				    (gxchars_palskin_mutation & 1u) ? 0 : h,
				    b[h], g_pd.gen);
		pk_written(b[h], bytes);
	}
	g_pk.compose_ns += rt_monotonic_ns() - t0;
	++g_pk.sets, g_pk.blocks += (uint64_t)halves,
		g_pk.block_bytes += (uint64_t)bytes * (uint64_t)halves;
	g_pk.entries += (uint64_t)p->nslots * (uint64_t)halves;
	if (g_pd.dry && g_pd.m->prog) {
		/*
		 * (the console's dry check: the blocks GX reads, the lists of
		 * the shapes this draw's lit or unlit groups call)
		 */
		const float *bb[2] = { b[0], b[1] };
		uint32_t shapes = lit ? 1u << GXC_PAL_SHAPE_LIT : 0u;

		for (uint32_t k = GXC_PAL_SHAPE_UNLIT;
		     !lit && k < GXC_PAL_SHAPES; ++k)
			if (p->nsegs && p->seg[0].list[k])
				shapes |= 1u << k;
		if (shapes)
			gxc_pal_dry_blocks(g_pd.m, g_pd.m->prog, p, g_pd.bones,
					   g_pd.nb, P, Nn, bb, shapes, 0.0f,
					   &g_pk_dry);
	}
	if (g_pd.nsets < PK_SETS) {
		memcpy(g_pd.set[g_pd.nsets].P, P, sizeof(g_pd.set[0].P));
		memcpy(g_pd.set[g_pd.nsets].N, Nn, sizeof(g_pd.set[0].N));
		g_pd.set[g_pd.nsets].lit = lit,
		g_pd.set[g_pd.nsets].b[0] = b[0],
		g_pd.set[g_pd.nsets].b[1] = b[1];
		++g_pd.nsets;
	}
	out[0] = b[0];
	out[1] = b[1];
	return 1;
}

/*
 * the CPU path's arrays for the mesh draw, made at the first group the palette
 * leaves: that group's halves (h0, h1) and the mesh draw's passes (g_pass: the
 * walk's later groups copy them, so the rest of the mesh goes the CPU path)
 */
static int pk_skin(void *owner, struct GfxNative *h0, struct GfxNative *h1)
{
	(void)owner;
	struct GxcMesh *m = g_pd.m;
	const int passes = 1 + (g_pd.mirror != 0);

	if (!m)
		/* (asked outside a palette mesh draw: nothing to skin) */
		return 0;
	if (!g_pd.skinned) {
		const uint32_t part = (m->total * 12 + 31u) & ~31u;
		float *arr[2] = { NULL, NULL };

		for (int pass = 0; pass < passes; ++pass) {
			arr[pass] = ring_take(2 * part);
			if (!arr[pass])
				return 0;
		}
		const uint64_t t0 = rt_monotonic_ns();

		for (int pass = 0; pass < passes; ++pass) {
			float *pos = arr[pass];
			float *nrm = pos + part / 4;

			gxc_skin(m, g_pd.bones, g_pd.nb,
				 (gxchars_palskin_mutation & 8u) ? 0 : pass,
				 pos, nrm, g_boxes[pass]);
			struct GfxNative *x = &g_pass[pass];

			g_committed[pass] = 0;
			x->pos = (const uint32_t *)(const void *)pos,
			x->nrm = (const uint32_t *)(const void *)nrm,
			x->box = g_boxes[pass];
			x->committed = &g_committed[pass];
			x->pal = NULL;
		}
		g_n.skin_ns += rt_monotonic_ns() - t0;
		g_n.skinned += m->total * (uint32_t)passes,
			g_n.mirrored += (uint32_t)g_pd.mirror;
		g_pd.skinned = 1;
		++g_pk.skinned;
	}
	h0->pos = g_pass[0].pos, h0->nrm = g_pass[0].nrm,
	h0->box = g_pass[0].box, h0->committed = g_pass[0].committed;
	if (h1 && passes > 1)
		h1->pos = g_pass[1].pos, h1->nrm = g_pass[1].nrm,
		h1->box = g_pass[1].box, h1->committed = g_pass[1].committed;
	return 1;
}

/*
 * the mesh drawn by the palette (1: the walk ran, its writes made, the game's
 * draw skipped), or 0: the CPU path (counted)
 */
static int pk_walk(Guest *g, struct GxcMesh *m, uint32_t res, uint32_t model,
		   uint32_t vbuf, int mirror, uint32_t pal, uint32_t nb)
{
	const uint32_t halves = 1u + (uint32_t)mirror;
	++g_pk.draws;
	g_pk.halves += halves;
	const int why = pk_why(g, m, model, mirror);

	if (why >= 0) {
		g_pk.why[why] += halves;
		return 0;
	}
	struct PkMesh *pm = (struct PkMesh *)m->palx;

	memset(&g_pd, 0, sizeof(g_pd));
	g_pd.m = m, g_pd.pm = pm, g_pd.bones = palette(pal, nb, model),
	g_pd.nb = nb, g_pd.mirror = mirror;
	g_pd.gen = (gxchars_palskin_mutation & 2u) ? 1u : g_pal_gen;
	/*
	 * the blocks of the draw's first composition taken before the walk:
	 * with no memory for them (the ring full, the heap refusing) the mesh
	 * goes the CPU path unwalked, which leaves it to the game when its
	 * arrays cannot be had either, as the CPU path's path does; walked
	 * first, its groups would find no blocks and no arrays and not be drawn
	 * at all
	 */
	for (uint32_t h = 0; h < halves; ++h) {
		g_pd.pre[h] = ring_take(
			96u * (pm->pal->nslots ? pm->pal->nslots : 1u));
		if (!g_pd.pre[h]) {
			g_pd.m = NULL;
			g_pd.pm = NULL;
			g_pk.why[PKW_BUILD] += halves;
			return 0;
		}
	}
	g_pd.dry = g_psk && (++g_pk_dry_n % (uint32_t)g_psk) == 0;
	g_pk.dry_draws += (uint64_t)g_pd.dry;
	g_pd.groups0 = g_pk_st.groups;
	uint64_t fell = 0;

	for (int k = 0; k < GFX_PAL_FELL_COUNT; ++k)
		fell += g_pk_st.fell[k];
	g_pd.fell0 = fell;
	for (int pass = 0; pass < (int)halves; ++pass) {
		struct GfxNative *x = &g_pass[pass];

		x->pos = pm->gp.pos, x->nrm = pm->gp.nrm, x->tex = m->tex,
		x->nverts = m->total, x->box = NULL, x->list = NULL;
		x->committed = NULL;
		x->pal = &pm->gp;
		x->pal_seg = 0;
	}
	struct BOut o;
	++g_b.meshes;
	const uint64_t tw0 = g_cpkc.t_mesh ? rt_monotonic_ns() : 0;

	b_walk(m, res, model, vbuf, g_pass, mirror, 0, &o);
	if (tw0) {
		/*
		 * (the [cpkt] clock: the walk with its groups' calls out, and
		 * the mesh's checks before it)
		 */
		const uint64_t tw1 = rt_monotonic_ns();

		g_cpkc.walk_ns += tw1 - tw0,
			g_cpkc.mesh_ns += tw0 - g_cpkc.t_mesh, g_cpkc.meshes++;
	}
	b_out(&o, g, model);
	++g_n.taken;
	++g_pk.taken;
	fell = 0;
	for (int k = 0; k < GFX_PAL_FELL_COUNT; ++k)
		fell += g_pk_st.fell[k];
	g_pk.mixed += g_pk_st.groups != g_pd.groups0 && fell != g_pd.fell0;
	pm->last = g_frame;
	pk_front(pm);
	g_pd.m = NULL;
	g_pd.pm = NULL;
	rt_return(g, 0, 0x18);
	return 1;
}

static void pk_setup(void)
{
	const int want = pk_switch();

	g_pk_log = env_int("FFXI_GX_PALSKIN_LOG", 0);
	/*
	 * (a setup again, the tests': the cache made again, every mesh's data
	 * with the old one)
	 */
	g_pk_armed = g_pk_on = 0;
	g_pk_head = g_pk_tail = g_pk_grave = NULL;
	g_pk_held = g_pk_held_max = 0;
	g_pk_since = 0;
	memset(&g_pk, 0, sizeof(g_pk)), memset(&g_pk_st, 0, sizeof(g_pk_st)),
		memset(&g_pk_dry, 0, sizeof(g_pk_dry));
	memset(g_pk_hash, 0, sizeof(g_pk_hash));
	if (!want && !getenv("FFXI_GX_PALSKIN"))
		return;
	if (g_mode != 2) {
		rt_log("[palskin] FFXI_GX_PALSKIN=%d needs stage B (FFXI_GX_CHARS=2): not armed\n",
		       want);
		return;
	}
	char why[160];

	if (!gxc_pal_selftest(why, sizeof(why))) {
		rt_log("[palskin] the paired-single blend does not match its model (%s): not armed\n",
		       why);
		return;
	}
	if (!g_pk_rest)
		g_pk_rest = (struct PkRest *)calloc(PK_REST_MAX,
						    sizeof(*g_pk_rest));
	else
		/* (the tables of the setup before left: the tests') */
		memset(g_pk_rest, 0, PK_REST_MAX * sizeof(*g_pk_rest));
	if (!g_pk_rest_tmp)
		g_pk_rest_tmp = (float *)malloc(256 * 16 * sizeof(float));
	if (!g_pk_rest || !g_pk_rest_tmp) {
		free(g_pk_rest), free(g_pk_rest_tmp), g_pk_rest = NULL,
						      g_pk_rest_tmp = NULL;
		rt_log("[palskin] no memory for its tables: not armed\n");
		return;
	}
	const int kb = env_int("FFXI_GX_PALSKIN_KB", 640),
		  bm = env_int("FFXI_GX_PALSKIN_BUILD", 8);
	g_pk_cap = (uint32_t)(kb > 0 ? kb : 640) << 10,
	g_pk_build_max = (uint32_t)(bm > 0 ? bm : 8);
	const char *gap = getenv("FFXI_GX_PALSKIN_GAP");

	if (gap && gap[0] && atof(gap) > 0)
		g_pk_gap = (float)atof(gap);
	gxc_palx_free = pk_palx_free;
	g_pk_armed = 1;
	g_pk_on = want != 0;
	rt_log("[palskin] armed (FFXI_GX_PALSKIN=%d, %s): a stage B mesh the palette takes is skinned by GX's matrix palette; lists and columns under %u KB, %u builds a frame, the gap %g%s\n",
	       want, g_pk_on ? "on" : "off until the lever sets it",
	       g_pk_cap >> 10, g_pk_build_max, (double)g_pk_gap,
	       g_psk ? "; the dry check on the blocks GX reads" : "");
}

static void pk_log(uint64_t now)
{
	if (!g_pk_armed || !(g_pk_log || g_log))
		return;
	if (!g_pk_since) {
		g_pk_since = now;
		g_pk_frame0 = g_frame;
	}
	if (now - g_pk_since < 2000000000ull)
		return;
	const double sec = (double)(now - g_pk_since) * 1e-9;
	const uint32_t frames = g_frame - g_pk_frame0 ? g_frame - g_pk_frame0 :
							1;
	g_pk_frame0 = g_frame;
	struct GfxPalStats d;

	d.groups = g_pk_st.groups - g_pk.st0.groups,
	d.halves = g_pk_st.halves - g_pk.st0.halves;
	d.calls = g_pk_st.calls - g_pk.st0.calls,
	d.refs = g_pk_st.refs - g_pk.st0.refs;
	d.nothing = g_pk_st.nothing - g_pk.st0.nothing,
	d.skin_failed = g_pk_st.skin_failed - g_pk.st0.skin_failed;
	for (int k = 0; k < GFX_PAL_FELL_COUNT; ++k)
		d.fell[k] = g_pk_st.fell[k] - g_pk.st0.fell[k];
	uint64_t composes, kept, terms, entries;

	gxc_pal_compose_counts(&composes, &kept, &terms, &entries);
	char why[400];
	int n = 0;

	for (int k = 0; k < PKW_COUNT && n >= 0 && (size_t)n < sizeof(why); ++k)
		n += snprintf(why + n, sizeof(why) - (size_t)n, "%s%s %llu",
			      k ? ", " : "", PKW_NAME[k],
			      (unsigned long long)g_pk.why[k]);
	const double f = (double)frames;
	uint64_t left = 0;

	for (int k = 0; k < PKW_COUNT; ++k)
		left += g_pk.why[k];
	rt_log("[palskin] %s: %.1f s (%u frames): mesh draws %.1f a frame (%.1f halves), by the palette %.1f (%.1f%% of halves); halves left: %s; groups by the palette %.1f (%.1f halves, %.1f list calls, %.0f references), left to the old way: point %.1f, decl %.1f, order %.1f, begin %.1f, list %.1f, block %.1f, call %.1f, not drawn %.1f; nothing %.1f; meshes skinned for them %.1f, mixed %.1f; built %llu (%llu KB), unlit shapes %llu, evicted %llu, stale %llu, freed %llu; held %u KB (most %u) of %u; blocks %.1f a frame (%.1f entries, %.0f KB), compose %.0f us a frame; terms since the start %llu for %llu entries (%llu of %llu composes kept the actor's)\n",
	       g_pk_on ? "on" : "off", sec, frames, (double)g_pk.draws / f,
	       (double)g_pk.halves / f, (double)g_pk.taken / f,
	       g_pk.halves ? 100.0 * (double)(g_pk.halves - left) /
				     (double)g_pk.halves :
			     0.0,
	       why, (double)d.groups / f, (double)d.halves / f,
	       (double)d.calls / f, (double)d.refs / f, (double)d.fell[0] / f,
	       (double)d.fell[1] / f, (double)d.fell[2] / f,
	       (double)d.fell[3] / f, (double)d.fell[4] / f,
	       (double)d.fell[5] / f, (double)d.fell[6] / f,
	       (double)d.skin_failed / f, (double)d.nothing / f,
	       (double)g_pk.skinned / f, (double)g_pk.mixed / f,
	       (unsigned long long)g_pk.built,
	       (unsigned long long)(g_pk.built_bytes >> 10),
	       (unsigned long long)g_pk.shapes_made,
	       (unsigned long long)g_pk.evicted, (unsigned long long)g_pk.stale,
	       (unsigned long long)g_pk.freed, g_pk_held >> 10,
	       g_pk_held_max >> 10, g_pk_cap >> 10, (double)g_pk.blocks / f,
	       (double)g_pk.entries / f, (double)g_pk.block_bytes / f / 1024.0,
	       (double)g_pk.compose_ns / f / 1000.0, (unsigned long long)terms,
	       (unsigned long long)entries, (unsigned long long)kept,
	       (unsigned long long)composes);
	if (g_psk) {
		const struct GxcPalDry *a = &g_pk_dry;

		rt_log("[palskin] dry: mesh draws checked %llu (one in %d): halves %llu, vertex references %llu (%llu distinct); beyond the bound: positions %llu, normals %llu; the largest: %.3g units (%.3g of the bound), %.3g rad; triangles different %llu, seams different %llu, recipes wrong %llu, lists malformed %llu%s%s\n",
		       (unsigned long long)g_pk.dry_draws, g_psk,
		       (unsigned long long)a->halves,
		       (unsigned long long)a->refs,
		       (unsigned long long)a->verts,
		       (unsigned long long)a->beyond_pos,
		       (unsigned long long)a->beyond_nrm, a->max_pos,
		       a->max_ratio, a->max_ang,
		       (unsigned long long)a->tris_diff,
		       (unsigned long long)a->seams_diff,
		       (unsigned long long)a->recipes_wrong,
		       (unsigned long long)a->bad_lists,
		       a->first[0] ? "; the first: " : "", a->first);
	}
	const struct GfxPalStats st0 = g_pk_st;

	memset(&g_pk, 0, sizeof(g_pk));
	g_pk.st0 = st0;
	g_pk_since = now;
}

int gxchars_palskin_set(int on)
{
	if (!g_pk_armed || !g_ready || g_mode != 2)
		return -1;
	if (g_pk_on != !!on) {
		rt_log("[palskin] %s (a lever)\n",
		       on ? "on: the meshes it takes skinned by GX's matrix palette" :
			    "off: every mesh skinned by the processor");
		/* (the [palskin] window starts again: one state a window) */
		const struct GfxPalStats st0 = g_pk_st;

		memset(&g_pk, 0, sizeof(g_pk));
		g_pk.st0 = st0;
		g_pk_since = 0;
	}
	g_pk_on = !!on;
	return 0;
}
int gxchars_palskin_get(void)
{
	return g_pk_armed ? g_pk_on : 0;
}
#endif

int gxchars_mesh_draw(Guest *g, uint32_t res, uint32_t model, uint32_t pal,
		      uint32_t nb)
{
	if (!g_ready)
		return 0;
	if (g_mode && !d3d8_native_backend_get()) {
		/*
		 * (asked at the first draw: the back end is made after the
		 * setup)
		 */
		rt_log("[gxchars] FFXI_GX_CHARS=1: this back end does not draw the arrays (the Wii's GX alone): off; FFXI_GX_CHARS_DRY=1 checks the skin on any\n");
		g_mode = 0;
		g_ready = 0;
		return 0;
	}
	/* (the actor's own palette, scene.c's search) */
	const uint32_t own = pal && nb ? pal : 0;

	if (g_paused) {
		/*
		 * (host/levers.inc's gxchars lever: the game's own way. A mesh
		 * stage A took has skinned buffers the game never wrote: one
		 * still in the cache is given up and drawn this once with its
		 * skin forced, from the pose stage A used; one the cache lost
		 * before the pause (an eviction, a stale buffer) is not known
		 * as taken, so each mesh's first draw since the pause has its
		 * skin forced as stage A's left() would, from the actor's
		 * palette (only on a level-of-detail frame: forced() leaves the
		 * others to the game, which skins them itself)
		 */
		if (gxc_cache_drop(&g_cache, res))
			return paused_seen(res), forced(g, model, own, 1);
		if (paused_seen(res))
			return 0;
		return forced(g, model, own, 0);
	}
	++g_n.meshes;
	if (!res || rd8(res + 0x30) > 1 || (rd8(res + 0x32) & 0x7f))
		return left(g, model, own, 0, 0);
	uint32_t vbuf = rd32(res + 0x5e);

	if (!vbuf || !rd32(res + 0x36) || !rd32(res + 0x42) ||
	    !rd8(vbuf + 0x68) || !rd32(vbuf + 0x40) || !rd32(vbuf + 0x4c) ||
	    !rd32(vbuf + 0x44) || !rd32(vbuf + 0x48))
		return left(g, model, own, 0, 1);
	int mirror = rd8(res + 0x34) & 1;

	if (mirror && (!rd32(vbuf + 0x50) || !rd32(vbuf + 0x54)))
		/* (the game draws nothing of it: 1002ddc2) */
		return left(g, model, own, 0, 2);
	uint32_t uvsize = 0,
		 uvmem = d3d8_world_vmem(rd32(vbuf + 0x4c), &uvsize);
	int built = 0;
	struct GxcMesh *m =
		gxc_cache_get(&g_cache, res, uvmem, uvsize, g_frame, &built);
	if (!m)
		return left(g, model, own, 0, 3);
	g_n.built += (uint32_t)built;
	if (built && g_mode) {
		/*
		 * (its coordinates written back for GX now, whatever this draw
		 * does: a later find is not built)
		 */
		const struct D3d8NativeBackend *be = d3d8_native_backend_get();

		if (be && be->written)
			be->written(m->tex, m->total * 8);
	}
	if (g_g1 || g_psk) {
		if (g_g1)
			g1_observe(g, m, res, model, vbuf, mirror);
		if (g_psk && !PK_ARMED())
			/*
			 * (the palette skin armed: its own dry check, on the
			 * draw's blocks)
			 */
			psk_observe(g, m, res, model, mirror, own, pal, nb);
		if (g_g1only)
			return 0; /* (the game draws as it does) */
	}
	uint32_t cur = rd32(FFXI_SCENE_PALETTE);

	if (!own) {
		pal = cur;
		nb = rd32(FFXI_SCENE_BONES) & 0xff;
	} else if (pal != cur)
		++g_n.pal_stale;
	if (nb <= m->maxbone)
		/* (the game's skin reads them, whatever the skeleton says) */
		nb = m->maxbone + 1;
	if (!pal || nb > 128)
		return left(g, model, own, !built, 5);
#ifdef HAVE_STAGEB
	int bwhy = -2; /* (b_why's answer, asked once: -2 not yet) */

	if (g_mode == 2 && !g_dry && !g_bdry && g_pk_armed) {
		/*
		 * the palette skin: the mesh walked with its bind columns,
		 * nothing skinned here
		 */
		g_cpkc.t_mesh = g_cpkc.on ? rt_monotonic_ns() : 0;
		bwhy = b_why(m, res, model, vbuf);
		if (bwhy < 0 &&
		    pk_walk(g, m, res, model, vbuf, mirror, pal, nb))
			return 1;
	}
#endif
	uint64_t t0 = rt_monotonic_ns();
	int passes = 1 + mirror;

	if (g_dry) {
		/*
		 * the game skins and draws; then its buffers against ours, from
		 * the palette it used
		 */
		uint8_t sf = rd8(FFXI_SCENE_SKIN_FORCE), b8 = rd8(model + 0xb8);
		uint32_t vb[4] = { rd32(vbuf + 0x44), rd32(vbuf + 0x48),
				   rd32(vbuf + 0x50), rd32(vbuf + 0x54) };
		uint32_t gpal = cur,
			 gnb = (rd32(FFXI_SCENE_BONES) & 0xff) > m->maxbone ?
				       rd32(FFXI_SCENE_BONES) & 0xff :
				       m->maxbone + 1;
		rt_orig_mesh_draw(g);
		/*
		 * (its level of detail: not skinned this frame, its buffers
		 * from before drawn)
		 */
		int lod = !sf && b8 == 1;

		if (lod && !own)
			return ++g_n.dry_skipped, 1;
		if (g_dry_cap < m->total * 6) {
			free(g_dry_buf);
			g_dry_cap = m->total * 6 + 4096;
			g_dry_buf = (float *)malloc(g_dry_cap * 4);
			if (!g_dry_buf)
				return g_dry_cap = 0, 1;
		}
		float box[6];
		/* (the game posed it just now, or not at all: read again) */
		g_pal_frame = ~0u;
		if (lod)
			gpal = pal, gnb = nb;
		const float *P = palette(gpal, gnb > 128 ? 128 : gnb, model);

		for (int pass = 0; pass < passes; ++pass) {
			gxc_skin(m, P, gnb > 128 ? 128 : gnb, pass, g_dry_buf,
				 g_dry_buf + 3 * m->total, box);
			dry_compare(m, vb[2 * pass], vb[2 * pass + 1],
				    g_dry_buf, g_dry_buf + 3 * m->total, lod);
		}
		g_n.skin_ns += rt_monotonic_ns() - t0;
		g_n.skinned += m->total * (uint32_t)passes,
			g_n.mirrored += (uint32_t)mirror;
		return 1;
	}
#ifdef HAVE_STAGEB
	if (g_bdry) {
		/*
		 * stage B's dry check: the walk without drawing, then the
		 * game's own draw (its skin too), compared
		 */
		int why = b_why(m, res, model, vbuf);

		if (why >= 0) {
			++g_b.why[why];
			++g_b.dry_skipped;
			rt_orig_mesh_draw(g);
			return 1;
		}
		b_dry(g, m, res, model, vbuf, mirror);
		return 1;
	}
#endif
	/*
	 * stage A: our arrays for each pass (pos then nrm, one block: written
	 * back for GX by the back end at the first draw that reads them by
	 * index, `committed`)
	 */
	struct GfxNative *const pass_arrays = g_pass;
	float (*const boxes)[6] = g_boxes;
	uint8_t *const committed = g_committed;
	float *arrays[2];
	/* (the normals 32-byte aligned too) */
	const uint32_t part = (m->total * 12 + 31u) & ~31u;

	for (int pass = 0; pass < passes; ++pass) {
		arrays[pass] = ring_take(2 * part);
		if (!arrays[pass])
			return left(g, model, own, !built, 4);
	}
	const float *P = palette(pal, nb, model);

	for (int pass = 0; pass < passes; ++pass) {
		float *pos = arrays[pass];
		float *nrm = pos + part / 4;

		gxc_skin(m, P, nb, pass, pos, nrm, boxes[pass]);
		struct GfxNative *x = &pass_arrays[pass];

		committed[pass] = 0;
		x->pos = (const uint32_t *)(const void *)pos,
		x->nrm = (const uint32_t *)(const void *)nrm, x->tex = m->tex;
		x->nverts = m->total, x->box = boxes[pass], x->list = NULL,
		x->committed = &committed[pass];
		x->pal = NULL;
		x->pal_seg = 0;
	}
	g_n.skin_ns += rt_monotonic_ns() - t0;
	g_n.skinned += m->total * (uint32_t)passes,
		g_n.mirrored += (uint32_t)mirror;
#ifdef HAVE_STAGEB
	if (g_mode == 2) {
		/* stage B: the stream walked here, a packet a segment */
		const uint64_t tm0 = g_cpkc.on ? rt_monotonic_ns() : 0;
		int why = bwhy != -2 ? bwhy : b_why(m, res, model, vbuf);

		if (why < 0) {
			struct BOut o;
			++g_b.meshes;
			const uint64_t tw0 = tm0 ? rt_monotonic_ns() : 0;

			b_walk(m, res, model, vbuf, pass_arrays, mirror, 0, &o);
			if (tw0) {
				const uint64_t tw1 = rt_monotonic_ns();

				g_cpkc.walk_ns += tw1 - tw0,
					g_cpkc.mesh_ns += tw0 - tm0,
					g_cpkc.meshes++;
			}
			b_out(&o, g, model);
			++g_n.taken;
			rt_return(g, 0, 0x18);
			return 1;
		}
		++g_b.why[why];
	}
#endif
	struct D3d8NativeTag tag;

	memset(&tag, 0, sizeof(tag));
	tag.ib = m->ib;
	tag.vb[0] = rd32(vbuf + 0x44),
	tag.vb[1] = mirror ? rd32(vbuf + 0x50) : 0;
	tag.pass[0] = &pass_arrays[0],
	tag.pass[1] = mirror ? &pass_arrays[1] : NULL;
	tag.owner = m;
	tag.slot = slot;
	/*
	 * the game's draw with its skin skipped (its own level of detail's
	 * branch, 1002dcb2): it walks the mesh, sets every state, and draws
	 * from "its skinned buffers", which the tag gives the back end as ours
	 */
	uint8_t sf = rd8(FFXI_SCENE_SKIN_FORCE);

	wr8(FFXI_SCENE_SKIN_FORCE, 0);
	wr8(model + 0xb8, 1);
	d3d8_native_tag(&tag);
	rt_orig_mesh_draw(g);
	d3d8_native_tag(NULL);
	wr8(FFXI_SCENE_SKIN_FORCE, sf);
	++g_n.taken;
	g_n.draws += tag.draws;
	g_n.missed += tag.missed;
	return 1;
}
#else
int gxchars_mesh_draw(Guest *g, uint32_t res, uint32_t model, uint32_t pal,
		      uint32_t nb)
{
	(void)g;
	(void)res;
	(void)model;
	(void)pal;
	(void)nb;
	return 0;
}
#endif
#ifndef HAVE_STAGEB
int gxchars_palskin_set(int on)
{
	return (void)on, -1;
}
int gxchars_palskin_get(void)
{
	return 0;
}
#endif

void gxchars_frame(void)
{
	if (!g_ready)
		return;
	++g_frame;
#ifdef HAVE_GXCHARS
	if (g_g1)
		g1_frame(rt_monotonic_ns());
	if (g_psk && !PK_ARMED())
		psk_log(rt_monotonic_ns(), 0);
#endif
#ifdef HAVE_STAGEB
	if (g_pk_armed) {
		pk_frame();
		pk_log(rt_monotonic_ns());
	}
#endif
	if (!g_g1only)
		ring_frame();
	gxc_cache_frame(&g_cache, g_frame);
	if (g_g1only)
		return;
	uint64_t now = rt_monotonic_ns();

	if (!g_log || now - g_n.since < 2000000000ull)
		return;
	double s = (double)(now - g_n.since) * 1e-9;

	rt_log("[gxchars] %.1f s: mesh draws %u, taken %u (%u of the game's draws given our arrays, %u of their index buffers from other streams), left: kind %u, buffers %u, mirror buffers %u, cache %u, arrays %u, palette %u (of the left, %u drawn with their skin forced); built %u, kept %u (%u KB of %u, stage B's programs %u KB), dropped: freed %u, buffers %u, stale %u, evicted %u, bitmap scans %u; vertices skinned %u (%u mirrored meshes) in %.1f ms; ring peak %u KB of %u, %u KB from the heap (%u KB held, %u blocks, %u of them at the mesh's size), halves the GPU still read %u; arrays wanted from the heap: half busy %u (refused %u), ring full %u (refused %u); palettes another actor's %u",
	       s, g_n.meshes, g_n.taken, g_n.draws, g_n.missed, g_n.left[0],
	       g_n.left[1], g_n.left[2], g_n.left[3], g_n.left[4], g_n.left[5],
	       g_n.forced, g_n.built, g_cache.n, g_cache.bytes >> 10,
	       g_cache.cap_bytes >> 10, g_cache.prog_bytes >> 10,
	       g_cache.dropped_free, g_cache.dropped_buffer, g_cache.stale,
	       g_cache.evicted, g_cache.scans, g_n.skinned, g_n.mirrored,
	       (double)g_n.skin_ns * 1e-6, g_ring_peak >> 10, g_ring_half >> 10,
	       g_n.spilled_kb, g_spill_held >> 10, g_n.spill_blocks,
	       g_n.spill_small, g_n.half_busy, g_n.arr_why[0], g_n.arr_fail[0],
	       g_n.arr_why[1], g_n.arr_fail[1], g_n.pal_stale);
	if (gxc_skinps_get()) {
		struct GxcSkinPsStats ps;

		gxc_skinps_stats(&ps);
		rt_log("; skinps on");
		if (ps.dry_passes)
			rt_log(" (dry: %u passes, %u values beyond max(1e-6, 1e-5 of the magnitude), the largest difference position %g, normal %g)",
			       ps.dry_passes, ps.dry_mismatch,
			       (double)ps.dry_pos, (double)ps.dry_nrm);
	}
	if (g_dry)
		rt_log("; dry: %u passes compared (%u skipped), the largest difference from the game's skin: position %g, normal %g; on its level of detail's frames %u passes (its buffers from before against the actor's palette now): position %g, normal %g\n",
		       g_n.dry_meshes, g_n.dry_skipped, (double)g_n.dry_pos,
		       (double)g_n.dry_nrm, g_n.dry_lod,
		       (double)g_n.dry_lod_pos, (double)g_n.dry_lod_nrm);
	else
		rt_log("\n");
#ifdef HAVE_STAGEB
	if (g_mode == 2)
		rt_log("[gxchars] stage B: meshes walked %u (programs made %u, %u KB, %u KB kept; refused: op %u, range %u, index %u, memory %u (the cap %u)), groups %u (%u ops, %u not drawn, %u ops of no primitives left out), environment-mapped materials %u, lights with the windowed factor %u, groups before a texture %u; left to stage A: %s %u, %s %u, %s %u, %s %u, %s %u, %s %u, %s %u, %s %u\n",
		       g_b.meshes, g_b.compiled, g_b.prog_kb,
		       (g_cache.prog_bytes + 1023) >> 10, g_b.compile_why[1],
		       g_b.compile_why[2], g_b.compile_why[3],
		       g_b.compile_why[4], g_cache.prog_capped, g_b.groups,
		       g_b.ops, g_b.refused, g_b.empty, g_b.env, g_b.windowed,
		       g_b.untextured, B_WHY[0], g_b.why[0], B_WHY[1],
		       g_b.why[1], B_WHY[2], g_b.why[2], B_WHY[3], g_b.why[3],
		       B_WHY[4], g_b.why[4], B_WHY[5], g_b.why[5], B_WHY[6],
		       g_b.why[6], B_WHY[7], g_b.why[7]);
	if (g_bdry)
		rt_log("[gxchars] stage B dry: meshes compared %u (%u draws of the game's), different %u%s%s; environment-mapped materials %u, lights with the windowed factor %u, ops of no primitives %u; skipped %u (passes, programs: %s %u, %s %u, %s %u, %s %u, %s %u)\n",
		       g_b.dry_meshes, g_b.dry_draws, g_b.dry_bad,
		       g_b.dry_bad ? ", the first: " : "",
		       g_b.dry_bad ? g_b.dry_first : "", g_b.env, g_b.windowed,
		       g_b.empty, g_b.dry_skipped, B_WHY[0], g_b.why[0],
		       B_WHY[1], g_b.why[1], B_WHY[2], g_b.why[2], B_WHY[3],
		       g_b.why[3], B_WHY[4], g_b.why[4]);
#ifdef HAVE_SIL
	if (g_sil && g_mode == 2)
		rt_log("[gxchars] silhouette (charssil): meshes %u, groups %u (%u ops); left to stage A: %u\n",
		       g_b.sil_meshes, g_b.sil_groups, g_b.sil_ops, g_b.why[3]);
	if (g_sil && g_bdry)
		rt_log("[gxchars] silhouette dry: meshes compared %u (%u silhouette draws the walk made, the game's counted in the draws above)\n",
		       g_b.dry_sil_meshes, g_b.dry_sil_draws);
#endif
	memset(&g_b, 0, sizeof(g_b));
	g_cache.prog_capped = 0;
#endif
	memset(&g_n, 0, sizeof(g_n));
	g_ring_peak = 0;
	g_cache.dropped_free = g_cache.dropped_buffer = g_cache.stale =
		g_cache.evicted = g_cache.scans = 0;
	g_n.since = now;
}
