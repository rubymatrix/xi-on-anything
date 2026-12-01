/*
 * The zone's own cache: an entry for each draw of a static zone vertex buffer
 * the game makes (DrawBGModel f_1017df90's DrawPrimitive of a submesh: FVF
 * 0x152, 36 bytes a vertex, no indices), keyed by (the buffer, its memory,
 * first vertex, primitive count, D3DPT), holding what the back end needs to
 * keep that draw's vertices as a display list of their own (the PS2's prebuilt
 * packet called by reference): their box, colour 0's range, and the slot of the
 * back end's list. The vertices are read from the guest's memory (rd32: right
 * on either byte order) when the back end records the list, not kept here.
 * Apart from gxzone.c (no D3D8, no back end) so that the gxzone tests build it
 * on the host and on big-endian PowerPC with a guest memory of their own.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum {
	/* FVF 0x152: x y z, nx ny nz, D3DCOLOR, u v */
	/*
	 * a vertex's words as the back end takes them: x y z nx ny nz rgba u v
	 */
	/* a draw's vertices at most (the back end's) */
	GXZ_STRIDE = 36,
	GXZ_WORDS = 9,
	GXZ_MAX_VERTS = 65535,
	GXZ_BUCKETS = 4096,
	GXZ_BUFS = 1024,
};

struct GxzEntry {
	/*
	 * the key: the vertex buffer (its interface), its guest memory, the
	 * draw's first vertex, primitives, D3DPT (4 a list, 5 a strip)
	 */
	uint32_t vb, mem, first, count;
	uint8_t prim;
	/*
	 * the back end can make no list of it (its size none): the old path
	 * from now on
	 */
	uint8_t nolist;
	uint8_t pad[2];
	uint32_t n; /* its vertices */
	float box[6]; /* their positions' box: lo[3], hi[3] */
	/*
	 * colour 0's least red, green, blue, then its most (0..1: byte * (1 /
	 * 255), as the device fetches)
	 */
	float crange[6];
	/* FNV-1a of its vertices' words at the build (the dry check) */
	uint32_t hash;
	/*
	 * the back end's display list(s) of it (gfx.h struct GfxNative.list);
	 * NULL: none yet
	 */
	void *list;
	/* the bytes the back end keeps at list (struct GfxNative.held) */
	uint32_t held;
	uint32_t last_frame;
	/*
	 * the frame it was built (its scan paid that frame's budget for its
	 * first recording too)
	 */
	uint32_t built_frame;
	/*
	 * its vertices' normals and colour 0 as four host words each (nx ny nz,
	 * 0xRRGGBBAA), made once the device asked for them (gxz_nc), else NULL;
	 * its bytes (in the cache's, under its cap)
	 */
	uint32_t *nc;
	uint32_t nc_bytes;
	struct GxzEntry *next; /* its bucket's next */
	struct GxzEntry *vnext; /* its buffer's next */
	struct GxzEntry *older, *newer; /* the least recently drawn order */
};

/*
 * a vertex buffer the cache has seen: its entries, and whether it was written
 * after one was built (dynamic: never cached again until it is released)
 */
struct GxzBuf {
	uint32_t vb;
	uint8_t dynamic;
	struct GxzEntry *entries;
	struct GxzBuf *next;
};

enum {
	/*
	 * (brightvtx) the normals-and-colours arrays' bytes at most: a few
	 * bright strips'
	 */
	GXZ_NC_CAP = 256 << 10
};

enum {
	/*
	 * not built: the frame's build budget spent (the old path this frame)
	 */
	/* no room: the cache at its cap with nothing it may give up */
	/* the buffer was written after an entry of it was built */
	/*
	 * the draw's vertices past its buffer, too many, none, or another
	 * primitive
	 */
	/* no memory for the entry */
	GXZ_OK = 0,
	GXZ_WAIT,
	GXZ_FULL,
	GXZ_DYNAMIC,
	GXZ_RANGE,
	GXZ_MEMORY,
	GXZ_WHY_COUNT
};

struct GxzCache {
	struct GxzEntry *bucket[GXZ_BUCKETS];
	struct GxzBuf *bufs[GXZ_BUFS];
	struct GxzEntry *oldest, *newest; /* drawn least and most recently */
	uint32_t n, bufs_n, bytes, peak_bytes, cap_bytes;
	/*
	 * the entries' vertices at 36 bytes each (the game's own: what their
	 * lists hold at most), and the most; of them those of entries drawn
	 * this frame (the view's set), and the most a frame
	 */
	uint32_t vbytes, peak_vbytes, frame_vbytes, peak_frame_vbytes;
	/*
	 * a frame's budget (guest bytes read for builds and recordings), spent
	 * so far
	 */
	uint32_t build_bytes, built_bytes;
	/* the back end's list given up (freed once the GPU is past it) */
	void (*release)(void *list);
	uint32_t frame;
	/* counted (since the last gxz_counts_clear) */
	uint32_t built, built_kb, dropped_written, dropped_released, evicted,
		marked_dynamic, released_lists;
	/*
	 * (brightvtx) the entries' normals-and-colours arrays held (bytes; at
	 * most GXZ_NC_CAP), and those made and refused (the cap, the room,
	 * memory) since the last gxz_counts_clear
	 */
	uint32_t nc_bytes, nc_made, nc_refused;
	uint32_t why[GXZ_WHY_COUNT];
	uint32_t gen;
};

/* called with each entry dropped, before it is freed (NULL: none) */
extern void (*gxz_drop_hook)(const void *entry);
void gxz_init(struct GxzCache *c, uint32_t cap_bytes, uint32_t build_bytes,
	      void (*release)(void *list));
/*
 * the vertices a draw of `count` primitives of D3DPT `prim` (4 or 5) has: 0 for
 * another
 */
uint32_t gxz_vertices(uint32_t prim, uint32_t count);
/*
 * The entry of a draw from vertex buffer vb (memory mem, size bytes), built at
 * its first sight when the frame's budget and the cap allow (*why GXZ_OK; else
 * NULL and the reason). frame: this frame's number.
 */
struct GxzEntry *gxz_get(struct GxzCache *c, uint32_t vb, uint32_t mem,
			 uint32_t size, uint32_t first, uint32_t prim,
			 uint32_t count, uint32_t frame, int *why);
/*
 * whether the frame's budget takes `budget` more guest bytes read (nothing
 * charged, nothing given up): the frame's first build or recording is taken
 * whatever its size
 */
int gxz_can_take(const struct GxzCache *c, uint32_t budget);
/*
 * whether room for `bytes` more may be found under the cap (there is, or the
 * least recently drawn may be given up): nothing given up (a draw past the cap
 * in a still view not begun at every frame for nothing)
 */
int gxz_may_room(const struct GxzCache *c, uint32_t bytes);
/*
 * the frame's budget charged `budget` (0: not asked) and room sought under the
 * cap for `room` bytes more, giving up what was drawn least recently (never one
 * drawn this frame or the last): 1 taken, 0 neither
 */
int gxz_take(struct GxzCache *c, uint32_t room, uint32_t budget);
/*
 * the entry of that draw if there is one, without building it or touching its
 * place in the order
 */
const struct GxzEntry *gxz_peek(const struct GxzCache *c, uint32_t vb,
				uint32_t mem, uint32_t first, uint32_t prim,
				uint32_t count);
/* the entry drawn this frame by a record's handle: stamped once a frame */
void gxz_touch(struct GxzCache *c, struct GxzEntry *e, uint32_t frame);
/*
 * the entry's vertices as nine host words each (x y z nx ny nz, colour 0 as
 * 0xRRGGBBAA, u v) into out (n * 9)
 */
void gxz_words(const struct GxzEntry *e, uint32_t *out);
/*
 * (brightvtx) the entry's normals and colour 0 as four host words a vertex (nx
 * ny nz as their bits, colour 0 as 0xRRGGBBAA): those made, else (make) made
 * now from the guest's bytes under the cache's cap and GXZ_NC_CAP, else NULL
 */
const uint32_t *gxz_nc(struct GxzCache *c, struct GxzEntry *e, int make);
/*
 * the FNV-1a of an entry's vertices as they are now in guest memory (gxz_get's
 * hash at its build)
 */
uint32_t gxz_hash_now(const struct GxzEntry *e);
/* the back end keeps `bytes` more (or fewer) at e->list */
void gxz_held(struct GxzCache *c, struct GxzEntry *e, int32_t bytes);
/*
 * a vertex buffer locked for writing (released 0) or released (1): its entries
 * dropped (their lists given to release); one written after an entry of it was
 * built is marked dynamic. The entries dropped.
 */
uint32_t gxz_buffer(struct GxzCache *c, uint32_t vb, int released);
/* whether vb is marked dynamic */
int gxz_dynamic(const struct GxzCache *c, uint32_t vb);
/*
 * a new frame: the budget again, and what is past the cap given up (never what
 * was drawn this frame or the last)
 */
void gxz_frame(struct GxzCache *c, uint32_t frame);
/*
 * every entry dropped (their lists released), the buffers kept with their
 * dynamic marks (the lever's pause)
 */
void gxz_drop_entries(struct GxzCache *c);
/* every entry dropped (their lists released), the buffers forgotten */
void gxz_clear(struct GxzCache *c);
void gxz_counts_clear(struct GxzCache *c);
