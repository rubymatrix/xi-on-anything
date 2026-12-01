/*
 * The characters' cache and skin: a character mesh (an Os2 resource drawn
 * through mesh_draw, f_1002a000) kept once in the host's byte order, and the
 * skin that makes a frame's vertices from it as the game's f_1002f1d0 does,
 * at the same indices, so the game's own index buffer draws them. No D3D8 or
 * back end here, so tests/wii/wii_gxchars_test.c builds it on any host.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum {
	/*
	 * the header, the source, the descriptors, the duplicates (or the
	 * counts), the remap table
	 */
	GXC_RANGES = 5
};

/*
 * One mesh: what its resource's header points at, read once (rdf32, rd16: the
 * guest's little-endian bytes)
 */
struct GxcGroup;
struct GxcMesh {
	/*
	 * the key, checked at every draw: the resource, its vertex buffers'
	 * object (res+0x5e) and what it holds
	 */
	uint32_t res, vbuf, src, desc, counts, ib, uv, dup;
	/* the bones' remap table (res+0x3c when res+0x32 & 0x80), else 0 */
	uint32_t remap;
	uint8_t flags; /* res+0x32 */
	/* rigid, weighted, duplicate vertices; the skinned buffer's vertices */
	uint32_t nr, nw, nd, total;
	/* the largest bone (mirror bones too) a vertex names */
	uint32_t maxbone;
	/*
	 * the source (bone space), the host's floats: a rigid vertex x y z nx
	 * ny nz; a weighted one the first bone's x y z w and normal, then the
	 * second's (the weights pre-applied, as the game keeps them)
	 */
	float *rig; /* nr * 6 */
	/* nw * 14: xa ya za wa nxa nya nza, xb yb zb wb nxb nyb nzb */
	float *wgt;
	/*
	 * (nr + nw) * 4: the first bone, the second, their mirror bones
	 * (remapped)
	 */
	uint8_t *bones;
	/*
	 * (nr + nw): the mirror's axis for each bone (0 none, 1 x, 2 y, 3 z):
	 * bits 0-1, 2-3
	 */
	uint8_t *axes;
	/* nd: the vertex each duplicate is (0 when out of range, as scene.c) */
	uint16_t *dupof;
	/*
	 * nr + nw + 1: each vertex's duplicates are dto[dstart[v] .. dstart[v +
	 * 1])
	 */
	uint16_t *dstart;
	/*
	 * nd: the duplicates' vertices (nr + nw + i), grouped by the vertex
	 * they copy, in i's order
	 */
	uint16_t *dto;
	/* total * 2: u, v as the host's float bits (32-byte aligned) */
	uint32_t *tex;
	uint32_t bytes; /* the memory it holds */
	/*
	 * the draws seen: each (first index, count, primitive)'s display list,
	 * the back end's
	 */
	struct GxcGroup *groups;
	uint32_t ngroups, capgroups;
	/*
	 * stage B's program of its command stream (gxc_compile), NULL none yet
	 */
	struct GxcProg *prog;
	/*
	 * the stream (res+0x36) the compile refused, 0 none (tried again for it
	 * only GXC_REMARK_FRAMES frames on: prog_frame)
	 */
	uint32_t prog_refused;
	uint32_t prog_frame;
	uint8_t prog_why; /* its refusal (GXC_COMPILE_*) */
	uint32_t last_frame; /* the frame it was last drawn in (LRU) */
	/*
	 * the palette skin's data of it (host/gxchars.c's), NULL none: freed
	 * with it (gxc_palx_free)
	 */
	void *palx;
	/* the guest ranges it was read from (a free of any drops it) */
	uint32_t lo[GXC_RANGES], hi[GXC_RANGES];
	struct GxcMesh *next; /* its bucket's next */
};

struct GxcGroup {
	/* the game's: the index buffer's first index, indices, D3DPT 4 or 5 */
	uint32_t first, count, prim;
	/*
	 * the back end's display list (gfx.h struct GfxNative.list), NULL none
	 */
	void *list;
};

/*
 * The resource's mesh read into m (zeroed first). uvmem: the UV vertex buffer's
 * guest memory (vbuf+0x4c's, total * 8 bytes at least), uvsize its bytes. 0:
 * refused (left to the game), m holding nothing.
 */
int gxc_build(struct GxcMesh *m, uint32_t res, uint32_t uvmem, uint32_t uvsize);
void gxc_free(struct GxcMesh *m, void (*release)(void *list));
/* what frees a mesh's palx (host/gxchars.c sets it; NULL: palx never set) */
extern void (*gxc_palx_free)(void *palx);
/* whether the mesh still matches what res holds now (the rebuild guard) */
int gxc_same(const struct GxcMesh *m, uint32_t res);
/*
 * nb bones of the palette at guest address pal into out (16 host floats a bone,
 * D3D row-major)
 */
void gxc_palette(uint32_t pal, uint32_t nb, float *out);
/*
 * The skinned buffer's vertices for this frame (pass 1: the mirrored copy, its
 * mirror bones and axes): positions and normals as the game's f_1002f1d0 makes
 * them, three host floats each, and the positions' box (lo[3], hi[3]). Bones
 * past nb are read as bone 0. (Floats stored as floats: GCC for PowerPC moves a
 * float to an integer's memory through the stack.)
 */
void gxc_skin(const struct GxcMesh *m, const float *pal, uint32_t nb, int pass,
	      float *pos, float *nrm, float box[6]);
/* the scalar skin alone (gxc_skin's when skinps is off) */
void gxc_skin_scalar(const struct GxcMesh *m, const float *pal, uint32_t nb,
		     int pass, float *pos, float *nrm, float box[6]);
/*
 * skinps: gxc_skin on the Broadway's paired singles
 * (the same operations as fmaf elsewhere) with dcbz on the output's whole lines
 * and dcbt ahead on the input. set(1) runs the self-test (-1: failed, why says,
 * the scalar stays); the dry check (FFXI_GX_CHARS_SKINPS_DRY=1) computes the
 * scalar skin too and counts the differences beyond max(1e-6, 1e-5 of the
 * magnitude)
 */
struct GxcSkinPsStats {
	uint32_t dry_passes, dry_mismatch;
	float dry_pos, dry_nrm;
};
int gxc_skinps_set(int on, char *why, unsigned int nwhy);
int gxc_skinps_get(void);
int gxc_skinps_selftest(char *why, unsigned int nwhy);
void gxc_skinps_dry(int on);
void gxc_skinps_stats(struct GxcSkinPsStats *out);
/*
 * tests: the paired-single pass alone (asm_on: the asm where built, zero: dcbz,
 * or its memset model off the Wii)
 */
void gxc_skinps_skin(const struct GxcMesh *m, const float *pal, uint32_t nb,
		     int pass, float *pos, float *nrm, float box[6], int asm_on,
		     int zero);
/*
 * the display list slot of a draw of the mesh (made at its first sight; NULL:
 * no room)
 */
void **gxc_group(struct GxcMesh *m, uint32_t first, uint32_t count,
		 uint32_t prim);

/*
 * Stage B (FFXI_GX_CHARS=2, host/gxchars.c's walk): the mesh's command stream
 * (res+0x36: u16 ops, 0xffff its end) as f_1002dc10 walks it, compiled once:
 * each record and draw op a step, the draw ops' indices read once from the
 * index buffer into the host's words, and the runs of draw ops between two
 * records (a segment: one state, one group packet for both halves, a display
 * list kept for it). The records' values are read again at each walk (the
 * stream is the game's: a texture record is resolved in it, op |= 1).
 */
enum {
	GXC_STEP_MAT = 1, /* 0x8010: a material record, 0x2e bytes */
	/* 0x8000 (| 1 once resolved): a texture record, 0x12 bytes */
	GXC_STEP_TEX = 2,
	/* 0x54 triangle list (4 + 30 n bytes) or 0x5453 strip (0x18 + 10 n) */
	GXC_STEP_DRAW = 3,
	/* 0x43 (4 + 10 n), 0x4353 (0xc + 2 n): skipped, no index */
	GXC_STEP_SKIP = 4
};
struct GxcStep {
	uint8_t kind, prim; /* prim: D3DPT 4 (list) or 5 (strip) */
	/* the op word (a texture record's without bit 0), the op's n */
	uint16_t op, n;
	uint32_t at; /* its address in the stream */
	/*
	 * a draw: its first index (the game's running one), indices, their
	 * range
	 */
	uint32_t first, count, lo, hi;
	uint32_t seg; /* a draw: its segment */
};
struct GxcSeg {
	/*
	 * the back end's display list of the segment's ops (gfx.h
	 * struct GfxNative.list), NULL none
	 */
	void *list;
	/*
	 * the segment's ways (d3d8.h struct D3d8CpktWays:
	 * d3d8_chars_group's, made at its first group), freed with the program
	 */
	void *cpkt;
};
struct GxcProg {
	/* the stream (res+0x36) it was compiled from; its 0xffff's address */
	uint32_t cmd, end;
	struct GxcStep *steps;
	uint32_t nsteps;
	/*
	 * the host's indices: idx[k] the index buffer's index k, for k below
	 * nidx
	 */
	uint32_t *idx;
	uint32_t nidx;
	struct GxcSeg *segs;
	uint32_t nsegs;
	uint32_t maxops; /* the most draw ops in a segment */
	uint32_t bytes; /* the memory it holds */
	/*
	 * its compile's number, never 0: what was built from it knows it again
	 */
	uint32_t serial;
};
enum {
	GXC_COMPILE_OK = 0,
	/* an op outside the five (the game would loop on it), or no end */
	GXC_COMPILE_OP,
	GXC_COMPILE_RANGE, /* a draw's indices past the index buffer */
	GXC_COMPILE_INDEX, /* an index past the mesh's vertices */
	GXC_COMPILE_MEMORY,
	GXC_COMPILE_COUNT
};
/*
 * m's program from the stream at res+0x36 and the index buffer's guest memory
 * (ibmem, ibsize bytes: 16-bit little- endian indices); GXC_COMPILE_OK and
 * m->prog set, else the refusal (m->prog NULL)
 */
int gxc_compile(struct GxcMesh *m, uint32_t res, uint32_t ibmem,
		uint32_t ibsize);
/*
 * whether m->prog is still the stream res holds (the same address, every op
 * word and count)
 */
int gxc_prog_same(const struct GxcMesh *m, uint32_t res);
void gxc_prog_free(struct GxcProg *p, void (*release)(void *list));
struct GxcCache;
/*
 * gxc_compile for a mesh the cache holds (drawn this frame), its program
 * counted in the cache's bytes (m->bytes and c->bytes, c->prog_bytes), the
 * least recently drawn meshes evicted for it; GXC_COMPILE_MEMORY too past the
 * cap
 */
int gxc_cache_compile(struct GxcCache *c, struct GxcMesh *m, uint32_t res,
		      uint32_t ibmem, uint32_t ibsize);

/*
 * The meshes kept: found by resource, dropped when the guest memory they were
 * read from is freed or a buffer of theirs is released or written, the least
 * recently drawn given up past the cap.
 */
struct GxcCache {
	struct GxcMesh *bucket[1024];
	uint32_t n, bytes, cap_bytes;
	/*
	 * bit (a >> 16): a mesh read from that 64 KB of the guest (made again
	 * from the meshes kept every GXC_REMARK_FRAMES frames: the bits of
	 * meshes dropped since cleared)
	 */
	uint8_t pages[8192];
	/* a bit by a buffer's interface's hash: a mesh uses it (likewise) */
	uint8_t ifaces[1024];
	void (*release)(void *list);
	/*
	 * dropped: freed GRAVE_FRAMES frames on (GX may read their arrays and
	 * lists until then)
	 */
	struct GxcMesh *grave;
	uint32_t frame;
	uint32_t built, dropped_free, dropped_buffer, evicted, stale;
	/*
	 * frees and buffers whose bits sent them through every bucket (the rest
	 * turned away at once)
	 */
	uint32_t scans;
	/* of bytes, the stage-B programs' (gxc_cache_compile) */
	uint32_t prog_bytes;
	/* programs given up: the cap full of meshes drawn this frame */
	uint32_t prog_capped;
};
enum {
	/*
	 * (the GPU at most one frame behind the processor:
	 * wl_gx_set_frame_overlap)
	 */
	GXC_GRAVE_FRAMES = 3,
	GXC_REMARK_FRAMES = 64
};
void gxc_cache_init(struct GxcCache *c, uint32_t cap_bytes,
		    void (*release)(void *list));
/*
 * the mesh of res, built if it is not kept (NULL: refused); frame: this frame's
 * number
 */
struct GxcMesh *gxc_cache_get(struct GxcCache *c, uint32_t res, uint32_t uvmem,
			      uint32_t uvsize, uint32_t frame, int *built);
/* the guest's [lo, hi) freed: every mesh read from it dropped (the count) */
uint32_t gxc_cache_freed(struct GxcCache *c, uint32_t lo, uint32_t hi);
/*
 * a vertex or index buffer (its interface) released or written: the meshes that
 * use it dropped
 */
uint32_t gxc_cache_buffer(struct GxcCache *c, uint32_t iface);
void gxc_cache_clear(struct GxcCache *c);
/*
 * res's mesh given up if it is kept (host/gxchars.c's pause: host/levers.inc's
 * gxchars lever): 1 it was
 */
int gxc_cache_drop(struct GxcCache *c, uint32_t res);
/*
 * a new frame: the dropped meshes no frame in flight reads freed (and every
 * GXC_REMARK_FRAMES the bitmaps made again)
 */
void gxc_cache_frame(struct GxcCache *c, uint32_t frame);

/* 32-byte aligned memory (GX reads it), any host */
void *gxc_alloc32(size_t bytes);
/* (tests: a request above it is refused; 0 none) */
extern size_t gxc_alloc32_fail_above;
void gxc_free32(void *p);

/*
 * G1 count: what character skinning on GX's matrix palette would find in a
 * mesh.
 */
enum {
	/*
	 * the thresholds of |Ra pA - Rb pB|: 1e-4 1e-3 1e-2 1e-1 (the model's
	 * own units)
	 */
	GXC_G1_EPS = 4,
	/* position matrices GX's matrix memory holds for a draw packet */
	GXC_G1_SLOTS = 10
};
struct GxcG1 {
	uint32_t nr, nw, total;
	/*
	 * weighted vertices with weight 0 on one side (a rigid vertex in all
	 * but its sum)
	 */
	uint32_t wdeg;
	/* weighted vertices not compared: a bone past the rest pose, or none */
	uint32_t wnorest;
	uint32_t wcmp; /* weighted vertices compared */
	/* of those, positions and normal directions within each epsilon */
	uint32_t wok[GXC_G1_EPS], nok[GXC_G1_EPS];
	/* weighted vertices whose two weights do not add to 1 (within 1e-3) */
	uint32_t wsum_off;
	float dmax; /* the largest |Ra pA - Rb pB| */
	/* vertices (sources of duplicates too) the stream's draws use */
	uint32_t rtouch, wtouch;
	uint32_t ntri; /* triangles drawn */
	/*
	 * unique matrix slots over the mesh: rigid bones, envelopes (a, b, w
	 * exact)
	 */
	uint32_t nslot, nrig, nenv;
	/* ... envelopes with w in 1/64, and (a, b) pairs, over the mesh */
	uint32_t nenv_q, npair;
	/* segments, and over them the slots counted in each */
	uint32_t nseg, seg_rig, seg_env, seg_slots, seg_max;
	/*
	 * packets of GXC_G1_SLOTS slots (greedy, stream order); a lower bound
	 */
	uint32_t npk, pk_slots, pk_env, pk_max, pk_lb;
	/*
	 * the static display list: 10 bytes a slot's two indexed loads, 3 + 7 a
	 * vertex a primitive
	 */
	uint32_t dl_bytes;
	/* the mesh's slot keys (nkeys of them), malloc'd: free */
	uint64_t *keys;
	uint32_t nkeys;
};
/*
 * a skeleton's rest pose (Sk2 at guest address sk2): bones' matrices into out
 * (16 floats each, up to cap); the bones
 */
uint32_t gxc_g1_rest(uint32_t sk2, float *out, uint32_t cap);
/*
 * m's counts with its compiled program g (NULL: the vertices alone) and the
 * rest pose (NULL: none); 1 ok
 */
int gxc_g1_count(const struct GxcMesh *m, const struct GxcProg *g,
		 const float *rest, uint32_t nrest, struct GxcG1 *out);

/*
 * G1 count, level 2: what the design's lists would hold, counted from a mesh,
 * its compiled stream and the rest pose; nothing is changed.
 */
enum {
	/*
	 * position matrices a display list's loads fill (the matrix memory's
	 * ten)
	 */
	GXC_G1B_REGS = 10
};
struct GxcG1b {
	/*
	 * the normal premise as vectors: Ra3 na / wa against Rb3 nb / wb (both
	 * pre-weighted by the stored weights)
	 */
	/* weighted vertices compared (a rest pose, both weights above 0) */
	uint32_t ncmp;
	/* of those, |Ra3 na / wa - Rb3 nb / wb| under 1e-4 and 1e-3 */
	uint32_t vok[2];
	/*
	 * | |na| / wa - 1 |, | |nb| / wb - 1 | under 1e-3 (a stored normal's
	 * length follows its weight)
	 */
	uint32_t lena_ok, lenb_ok;
	/*
	 * (|na| / wa) / (|nb| / wb) within 1e-3 of 1 (the two lengths follow
	 * the weights alike)
	 */
	uint32_t lenr_ok;
	float vmax; /* the largest |Ra3 na / wa - Rb3 nb / wb| */
	/* the gap |Ra pA - Rb pB| (pA, pB with the weights taken off) */
	uint32_t gap_ok[3]; /* of ncmp, under 1e-6, 1e-5, 1e-4 */
	float gmax; /* the largest */
	/*
	 * slots: the key over pass 0 (the CPU path's: a rigid bone, an envelope
	 * (a, b, wa, wb)) and over both halves (the design's: with the mirror
	 * bones, the mirror axes and the mirror-invariant mark); over the
	 * mesh's drawn vertices
	 */
	/*
	 * pass-0 keys, both-halves keys, those widened with the normals' own
	 * lengths
	 */
	uint32_t nslot0, nslot2, nslot_wide;
	/*
	 * both-halves keys without the mirror-invariant mark (what the mark
	 * costs)
	 */
	uint32_t nslot2_nm;
	uint32_t nenv2; /* of nslot2, the envelopes */
	/*
	 * mirror-invariant vertices (touched, a mirrored mesh), of those one
	 * whose bones are its mirror bones with an axis and a zero coordinate
	 * on it (the seam)
	 */
	uint32_t ninv, ninv_axis;
	/*
	 * slots over the segments under the both-halves keys, and the largest a
	 * segment
	 */
	uint32_t seg_slots2, seg_max2;
	/*
	 * packets of ten slots (greedy, stream order) under those keys, slots
	 * in them
	 */
	uint32_t npk2, pk_slots2;
	/*
	 * the lists as the design builds them: loads by the allocator (Belady
	 * over a segment's units, a strip's pair as one)
	 */
	/* segments, triangles, draw ops with a triangle */
	uint32_t nseg, ntri, nops;
	/* position-matrix loads over the segments' lists */
	uint32_t loads;
	/* ... what the packets' reload-all form would load (pk_slots2) */
	uint32_t loads_ref;
	uint32_t nprim, nref; /* primitives and vertex references */
	/*
	 * primitives a load cut: lists', strips' (re-sending 2 vertices each)
	 * and the vertices re-sent
	 */
	uint32_t cut_list, cut_strip, resend;
	/*
	 * bytes: all segments' lists, each padded to 32: lit (a load 10, a
	 * vertex
	 * 7) and unlit (5, 5)
	 */
	uint32_t list_lit, list_unlit;
	/*
	 * the bind columns: two columns of 12 bytes a source vertex, each
	 * padded to 32
	 */
	uint32_t cols;
	/* the slot table: 32 bytes a slot (both-halves keys) */
	uint32_t tab;
};
/*
 * m's level-2 counts (mirror: the mesh draws a mirrored half; the keys over
 * both halves count only then); g NULL: the vertices alone (no lists); rest
 * NULL: no gap or normal counts; 1 ok
 */
int gxc_g1_count2(const struct GxcMesh *m, const struct GxcProg *g,
		  const float *rest, uint32_t nrest, int mirror,
		  struct GxcG1b *out);

/*
 * The palette skin's core: what a mesh keeps once so that its
 * vertices are not skinned by the processor (the bind columns, the slot table,
 * each segment's display list), the composition of one half's palette block
 * from an actor's bones and a draw's position and normal matrices, and the dry
 * check's model of what GX makes of a list and a block. Matrices called GX's
 * are column form: a position matrix 12 floats, three rows of (x, y, z, t); a
 * normal matrix 9 floats, three rows; the palette's bones D3D row-major (16
 * floats).
 */
enum {
	GXC_PAL_OK = 0,
	GXC_PAL_NOPROG, /* no compiled stream, or no vertices */
	/*
	 * a weighted vertex's bone is past the rest pose, or its rest matrix
	 * cannot be inverted
	 */
	GXC_PAL_NOREST,
	/*
	 * |Ra pA - Rb pB| past the limit: the rest pose does not bind the mesh
	 */
	GXC_PAL_GAP,
	GXC_PAL_MEMORY,
	GXC_PAL_COUNT,
	GXC_PAL_MAXSLOTS = 65535
};
/*
 * a skeleton's rest pose and its inverses (rounded once to float), made once a
 * skeleton
 */
struct GxcPalRest {
	uint32_t n;
	float *m; /* n * 16: the rest matrices (gxc_g1_rest's) */
	/* n * 16: their inverses (row-major, the translation row last) */
	float *inv;
	uint8_t *ok; /* n: the matrix could be inverted */
};
struct GxcPalRest *gxc_pal_rest_make(const float *rest, uint32_t n);
void gxc_pal_rest_free(struct GxcPalRest *r);
/*
 * one entry of a mesh's slot table: what the palette block's entry i holds (the
 * recipe, kept apart from the vertices' bits)
 */
struct GxcPalSlot {
	/* 0 a bone's matrix (rigid), 1 an envelope wa Ma Ra^-1 + wb Mb Rb^-1 */
	uint8_t env;
	/* the bones (b = a for a rigid slot; the rest pose's too) */
	uint8_t a, b;
	/*
	 * the mirror bones (the second half's matrices; = a, b when the mesh is
	 * not mirrored)
	 */
	uint8_t am, bm;
	uint8_t axa,
		axb; /* the mirror axes (0 none, 1 x, 2 y, 3 z) of each side */
	/*
	 * mirror-invariant: the second half's position matrix is the first
	 * half's, bit for bit
	 */
	uint8_t inv;
	float wa, wb;
};
enum {
	/*
	 * PNMTXIDX, the position's, normal's and coordinate 0's indices: 7
	 * bytes a vertex
	 */
	GXC_PAL_SHAPE_LIT = 0,
	GXC_PAL_SHAPE_UNLIT = 1, /* PNMTXIDX, position, coordinate 0: 5 bytes */
	/*
	 * PNMTXIDX, the position alone (an unlit draw no stage of which reads a
	 * coordinate): 3 bytes
	 */
	GXC_PAL_SHAPE_POS = 2,
	GXC_PAL_SHAPES = 3
};
struct GxcPalSeg {
	/*
	 * the segment's display list in each shape (32-byte aligned, NOP-padded
	 * to 32), NULL none
	 */
	uint8_t *list[GXC_PAL_SHAPES];
	uint32_t bytes[GXC_PAL_SHAPES];
	/*
	 * position-matrix loads, primitives, vertex references, triangles, draw
	 * ops with a triangle
	 */
	uint32_t loads, nprim, nref, ntri, nops;
};
struct GxcPal {
	/*
	 * the rest pose it was built with (the caller's: kept as long as the
	 * palette is)
	 */
	const struct GxcPalRest *rest;
	/* source vertices (nr + nw): the bind columns' rows */
	uint32_t nv;
	uint32_t nslots;
	uint32_t nsegs;
	/* the vertex attribute table the lists' primitives name */
	uint32_t vat;
	int mirror;
	/* the bind position column: nv rows of 3 floats, 32-byte aligned */
	float *pos;
	float *nrm; /* the bind normal column */
	struct GxcPalSlot *slot; /* nslots */
	/*
	 * nv: each drawn vertex's slot, 0xffff a vertex the stream does not
	 * draw
	 */
	uint16_t *vslot;
	struct GxcPalSeg *seg; /* nsegs */
	float gmax; /* the largest rest-pose gap |Ra pA - Rb pB| */
	uint32_t bytes; /* the memory it holds (lists, columns, tables) */
	uint32_t ntri, loads, nprim, nref; /* totals over the segments */
};
/*
 * m's palette data from its compiled stream g and the rest pose (rest may be
 * NULL when no weighted vertex is drawn by two live bones); mirror: the mesh
 * draws a mirrored half (the slots then cover both halves); gap_limit: the
 * refusal's |Ra pA - Rb pB| (1e-4); vat: the primitives' vertex attribute table
 * (0..7); want_unlit: the unlit lists too (gxc_pal_add_unlit makes them later).
 * Returns GXC_PAL_OK and *out set, else the refusal and *out NULL.
 */
int gxc_pal_build(const struct GxcMesh *m, const struct GxcProg *g,
		  const struct GxcPalRest *rest, int mirror, float gap_limit,
		  uint32_t vat, int want_unlit, struct GxcPal **out);
int gxc_pal_add_unlit(struct GxcPal *p, const struct GxcMesh *m,
		      const struct GxcProg *g);
/*
 * every segment's list in a shape (GXC_PAL_SHAPE_*), made if not yet: 1 made
 * (or there), 0 no memory
 */
int gxc_pal_add_shape(struct GxcPal *p, const struct GxcMesh *m,
		      const struct GxcProg *g, int shape);
void gxc_pal_free(struct GxcPal *p);
/*
 * the palette block of one half (0, or 1 for a mirrored mesh): nslots entries
 * of 24 floats (96 bytes: the position matrix at +0, the normal matrix at +48,
 * three floats of padding), `out` 32-byte aligned. pm: the actor's bones (nb of
 * them, 16 floats each: a bone past nb is bone 0 as the skin reads it); P: the
 * draw's position matrix and N its normal matrix, GX's (what the entries are
 * multiplied by). The model (the host's and the tests'); the paired-single
 * blends on the Wii.
 */
void gxc_pal_compose(const struct GxcPal *p, const float *pm, uint32_t nb,
		     const float P[12], const float N[9], int half, float *out);
/*
 * the same, the bones' terms kept from the last call when gen (the caller's
 * number for pm's contents, 0 none), nb, the rest table and P and N are the
 * same: an actor's meshes compose each bone once a frame. The counts since the
 * start: calls, of them those that kept the terms, terms made, entries written
 */
void gxc_pal_compose_ctx(const struct GxcPal *p, const float *pm, uint32_t nb,
			 const float P[12], const float N[9], int half,
			 float *out, uint32_t gen);
void gxc_pal_compose_counts(uint64_t *composes, uint64_t *kept, uint64_t *terms,
			    uint64_t *entries);
/*
 * the paired-single blend against its C model on random entries, bit for bit
 * (the Wii's; elsewhere 1): 1 ok
 */
int gxc_pal_selftest(char *why, unsigned int nwhy);
/*
 * the blends alone: o = wa qa + wb qb over 24 floats (asm_on: the paired
 * singles where built)
 */
void gxc_pal_blend(float *o, const float *qa, const float *qb, float wa,
		   float wb, int asm_on);
/*
 * The dry check's GX model: segment seg's list (lit or unlit) decoded as GX
 * reads it, the loads into ten modelled matrix slots from `block` (array 12 at
 * the block, array 13 at the block + 48, both stride 96), each vertex
 * transformed through the matrix its PNMTXIDX names: fn(user, coordinate index,
 * source vertex, slot the matrix came from, position, normal) for each vertex
 * reference (normal: NULL for an unlit list); the triangles in GX's order into
 * tris. Returns 1, or 0 for a malformed list (a load of a size or place no
 * entry has, a vertex of an unloaded matrix, an unknown command).
 */
struct GxcPalTri {
	uint16_t v[3];
};
typedef void (*GxcPalVertexFn)(void *user, uint32_t tex, uint32_t src,
			       uint32_t slot, const float x[3],
			       const float n[3]);
int gxc_pal_eval(const struct GxcPal *p, uint32_t seg, int lit,
		 const float *block, GxcPalVertexFn fn, void *user,
		 struct GxcPalTri *tris, uint32_t tri_cap, uint32_t *ntri,
		 uint32_t *nloads);
/*
 * the same for a list of any shape (GXC_PAL_SHAPE_*; the position-only shape's
 * vertices give their source vertex as their coordinate index, and its
 * triangles are of source vertices)
 */
int gxc_pal_eval_shape(const struct GxcPal *p, uint32_t seg, int shape,
		       const float *block, GxcPalVertexFn fn, void *user,
		       struct GxcPalTri *tris, uint32_t tri_cap, uint32_t *ntri,
		       uint32_t *nloads);
/*
 * (nloads: the position-matrix loads; a lit list's normal-matrix loads go with
 * them)
 */
/*
 * segment seg's triangles as the CPU path's lists draw them (the stream's ops
 * in order, a strip's odd triangles with their first two vertices swapped, as
 * GX decomposes it), at most cap; the count
 */
uint32_t gxc_prog_seg_tris(const struct GxcMesh *m, const struct GxcProg *g,
			   uint32_t seg, struct GxcPalTri *out, uint32_t cap);
/*
 * slot recipes against the vertices' own bones and weights (written out
 * independently of the build): the vertices wrong
 */
uint32_t gxc_pal_check_recipes(const struct GxcMesh *m, const struct GxcPal *p);
/*
 * The dry check: for each half the mesh draws, the CPU path's skin times
 * P against the palette's list and block, every vertex the lists reference; the
 * bound of 4.5. acc accumulates over calls. focal_px: half the screen's height
 * times the projection's y scale (pixels per unit of x / z), 0 none.
 */
struct GxcPalDry {
	/* mesh halves, vertex references compared, distinct vertices */
	uint64_t halves, refs, verts;
	/*
	 * beyond the bound (positions, normals) and beyond 1/64 px (vertices
	 * past the near plane)
	 */
	uint64_t beyond_pos, beyond_nrm, beyond_px;
	/*
	 * ... of those, vertices 3 or more units from the eye (the design's
	 * closest characters)
	 */
	uint64_t beyond_px3;
	uint64_t tris_diff, seams_diff, recipes_wrong, bad_lists;
	/*
	 * the largest |X1 - X2| (eye units), its ratio to the bound, in pixels
	 * (vertices past the near plane)
	 */
	double max_pos, max_ratio, max_px;
	/* ... in pixels over vertices 3 or more units from the eye */
	double max_px3;
	/* the largest normal angle (radians) */
	double max_ang;
	/*
	 * (an input) vertices nearer than this in eye z are not counted in
	 * pixels: the near plane clips them; 0 none
	 */
	float znear;
	char first[200]; /* the first failure */
};
int gxc_pal_dry(const struct GxcMesh *m, const struct GxcProg *g,
		const struct GxcPal *p, const float *pm, uint32_t nb,
		const float P[12], const float N[9], float focal_px,
		struct GxcPalDry *acc);
/*
 * the same against the blocks a draw composed (what GX reads: blocks[h] for
 * half h; NULL, or a NULL entry: composed here), over the lists of the shapes
 * in `shapes` (bit GXC_PAL_SHAPE_*); P and N the draw's
 */
int gxc_pal_dry_blocks(const struct GxcMesh *m, const struct GxcProg *g,
		       const struct GxcPal *p, const float *pm, uint32_t nb,
		       const float P[12], const float N[9],
		       const float *const blocks[2], uint32_t shapes,
		       float focal_px, struct GxcPalDry *acc);
