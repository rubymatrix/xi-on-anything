/*
 * Two small interface functions as native code (host/uifast.h); the shared
 * arithmetic is in host/uifast_core.h.
 *
 * kmitem: the km_proc wrap runs the function's three guest calls, then its tail
 * natively (km_tail), then the resize call under the same flags. The return
 * value matches the translation (al). The PS2 skips the loop when the update
 * count is unchanged; the native loop runs every call, so it is exact whatever
 * changes an item's bit 0 between calls. FFXI_KMITEM_DRY=1 runs the tail on a
 * copy, lets the game's function run and compares.
 *
 * name2: when the second line is empty the game builds a world matrix, sets it
 * through the transform wrapper, projects the position and draws nothing. The
 * wrap only sets the matrix: the same device state, no draw. FFXI_NAME2_DRY=1
 * runs the game's function and checks that no draw was reached (the name2_draw
 * hook) and that the transform cache holds the matrix the wrap would set.
 */
#include "uifast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "gthread.h"
#include "gwin.h"
#include "runtime.h"
#include "uifast_core.h"

#if defined(FFXI_WRAP_KM_PROC) && defined(FFXI_KM_ITEMS) &&     \
	defined(FFXI_KM_F_ZONE) && defined(FFXI_KM_F_SERIAL) && \
	defined(FFXI_KM_F_LIST) && defined(FFXI_KM_F_FLAG) &&   \
	defined(FFXI_KM_F_RESIZE) && defined(FFXI_KM_F_TRUE)
#define HAVE_KMITEM 1
#endif
#if defined(FFXI_WRAP_NAME2_LINE) && defined(FFXI_HOOK_NAME2_DRAW) && \
	defined(FFXI_NAME2_SET_TRANSFORM) && defined(FFXI_SCENE_DEV)
#define HAVE_NAME2 1
#endif

static uint64_t g_since;
static int g_ui_log;

#if defined(HAVE_KMITEM)
struct KmStats {
	/*
	 *  calls; those that left before the tail; the base pointer or
	 *  container out of range (the game's)
	 */
	uint32_t calls, early, gone;
	/*
	 *  dry: the update count unchanged at the tail; and of those, a
	 *  byte the tail changed
	 */
	uint32_t gate_same, gate_changed;
	/*
	 *  dry: the tail changed an item or the header; the resize
	 *  callback was due
	 */
	uint32_t changed, callbacks;
	/* dry: differences; calls not compared (the callback ran) */
	uint32_t bad_items, bad_head, skipped_cb;
	/* the gate (FFXI_KMITEM_GATE=1): calls returned at the PS2's gate */
	uint32_t gated;
};
static struct KmStats g_km, g_km0;
static int g_km_on, g_km_dry, g_km_gate;

/* the game's code before the tail; the al it returns, or -1 for the tail */
static int km_prefix(uint32_t self, uint32_t base)
{
	if (!base || rd8(self + 4) != 1)
		return 1;
	if ((guest_thiscall(FFXI_KM_F_ZONE + RD, self, 0, NULL) & 0xff) != 1)
		return 1;
	if ((guest_thiscall(FFXI_KM_F_SERIAL + RD, self, 0, NULL) & 0xff) != 1)
		return 0;
	if (guest_call(FFXI_KM_F_LIST + RD, 1, &self) & 0xff) {
		const uint32_t flag = 0x400000u;

		guest_call(FFXI_KM_F_FLAG + RD, 1, &flag);
	}
	return -1;
}

/* the container's size byte (f_100eba80) */
static uint32_t km_size(uint32_t base, uint32_t cont)
{
	return base ? rd8(base + cont + KM_SIZES) : 0xffu;
}

static void km_wrap_native(Guest *g)
{
	const uint32_t self = g->ecx, base0 = rd32(FFXI_KM_ITEMS + RD);

	g_km.calls++;
	/*
	 * the PS2's gate (Proc__6KmItemFv 0x403b38-0x403b60: m_UpdateCount
	 * equal to the index's update count, return), taken at entry as the PS2
	 * compares before its loop: f_1021d990 in the prefix stores the count,
	 * so it is read first
	 */
	const int same = g_km_gate && base0 &&
			 rd32(self + 0x14) == rd32(base0 + KM_SERIAL);
	int r = km_prefix(self, base0);

	if (r >= 0) {
		g_km.early++;
		rt_return(g, (uint32_t)r, 0);
		return;
	}
	if (same && rd32(FFXI_KM_ITEMS + RD) == base0) {
		/*
		 *  (the tail and the count left out, as the PS2's Proc leaves
		 *  its loop out: al 1, the tail's return)
		 */
		g_km.gated++;
		rt_return(g, 1, 0);
		return;
	}
	const uint32_t base = rd32(FFXI_KM_ITEMS + RD), cont = rd32(self);
	const struct KmWin w = { GUEST_PTR(0), 0, 0xffffffffu };
	uint32_t count = 0;

	if (km_tail(&w, base, cont, km_size(base, cont), &count) < 0)
		g_km.gone++;
	if (rd8(self + 5)) {
		const uint32_t old = rd32(self + 8);

		if (count != old) {
			if (count < old && rd8(self + 6) == 0) {
				const uint32_t args[3] = { 0, 1, rd32(self) };

				guest_thiscall(FFXI_KM_F_RESIZE + RD, self, 3,
					       args);
			}
			wr8(self + 6, 0);
		}
	}
	wr32(self + 8, count);
	rt_return(g, 1, 0);
}

/*
 *  The containers' items before the tail, and as the native tail leaves them.
 */
static uint8_t *g_km_before, *g_km_pred;

static void km_wrap_dry(Guest *g)
{
	const uint32_t self = g->ecx;
	const uint32_t base0 = rd32(FFXI_KM_ITEMS + RD), cont0 = rd32(self);
	const uint32_t span = KM_CONTS * KM_SLOTS * KM_ITEM_BYTES;

	if (!g_km_before) {
		g_km_before = (uint8_t *)malloc(span);
		g_km_pred = (uint8_t *)malloc(span);
		if (!g_km_before || !g_km_pred) {
			free(g_km_before);
			free(g_km_pred);
			g_km_before = g_km_pred = NULL;
		}
	}
	g_km.calls++;
	if (!g_km_before || !base0 || cont0 >= KM_CONTS || rd8(self + 4) != 1) {
		g_km.gone++;
		rt_orig_km_proc(g);
		return;
	}
	/*
	 * the prefix on its own, so that the state the tail starts from is had;
	 * then the game's whole function, whose prefix is a no-op the second
	 * time (the serial it keeps at this+0x14, the flag it sets set already)
	 */
	/* The PS2's gate: the update count unchanged since the last call. */
	const int serial_same = rd32(self + 0x14) == rd32(base0 + KM_SERIAL);
	const int r = km_prefix(self, base0);
	const uint32_t base = rd32(FFXI_KM_ITEMS + RD), cont = rd32(self);

	if (r >= 0 || !base || base != base0 || cont >= KM_CONTS) {
		g_km.early++;
		rt_orig_km_proc(g);
		return;
	}
	const uint32_t table = base + KM_TABLE, size = km_size(base, cont);

	memcpy(g_km_before, GUEST_PTR(table), span);
	memcpy(g_km_pred, g_km_before, span);
	const uint32_t old = rd32(self + 8), flag5 = rd8(self + 5),
		       flag6 = rd8(self + 6);
	const struct KmWin w = { g_km_pred, table, span };
	uint32_t count = 0;
	const int inside = size <= KM_SLOTS &&
			   km_tail(&w, base, cont, size, &count) == 0;
	rt_orig_km_proc(g);
	if (!inside) {
		g_km.gone++;
		return;
	}
	const uint32_t pred6 = flag5 && count != old ? 0 : flag6;
	const int changed = memcmp(g_km_before, g_km_pred, span) != 0 ||
			    pred6 != flag6 || count != old;
	g_km.changed += changed;
	g_km.gate_same += serial_same,
		g_km.gate_changed += serial_same && changed;
	if (flag5 && count != old && count < old && flag6 == 0) {
		/* (f_1021ddd0 ran inside the game's call: not compared) */
		g_km.callbacks++;
		g_km.skipped_cb++;
		return;
	}
	if (memcmp(g_km_pred, GUEST_PTR(table), span) != 0) {
		if (g_km.bad_items++ < 5) {
			uint32_t o = 0;

			while (g_km_pred[o] == GUEST_PTR(table)[o])
				++o;
			fprintf(stderr,
				"[uifast] kmitem dry: container %u item bytes differ at +0x%x (native %02x, game %02x)\n",
				cont, o, g_km_pred[o], GUEST_PTR(table)[o]);
		}
	}
	if (rd8(self + 6) != pred6 || rd32(self + 8) != count) {
		if (g_km.bad_head++ < 5)
			fprintf(stderr,
				"[uifast] kmitem dry: container %u this+6/+8 native %u/%u, game %u/%u\n",
				cont, pred6, count, rd8(self + 6),
				rd32(self + 8));
	}
}

static void km_wrap(Guest *g)
{
	if (g_km_dry)
		km_wrap_dry(g);
	else
		km_wrap_native(g);
}

static void km_install(void)
{
	rt_wrap_km_proc = g_km_on || g_km_dry || g_km_gate ? km_wrap : NULL;
}

/*
 *  the callee the loop calls must still be `mov al, 1; ret`: the native loop
 *  clears bit 0 of an item's flags on that
 */
static int km_check_code(void)
{
	return rd8(FFXI_KM_F_TRUE + RD) == 0xb0 &&
	       rd8(FFXI_KM_F_TRUE + RD + 1) == 1 &&
	       rd8(FFXI_KM_F_TRUE + RD + 2) == 0xc3;
}

static void km_log(uint64_t now)
{
	fprintf(stderr,
		"[uifast] kmitem %s%s: %u calls (%u left before the tail, %u not in range)",
		g_km_dry ? "dry" : "on", g_km_gate && !g_km_dry ? ", gate" : "",
		g_km.calls - g_km0.calls, g_km.early - g_km0.early,
		g_km.gone - g_km0.gone);
	if (g_km_gate && !g_km_dry)
		fprintf(stderr, "; at the PS2's gate %u",
			g_km.gated - g_km0.gated);
	if (g_km_dry)
		fprintf(stderr,
			"; the tail changed something in %u, PS2 gate (update count unchanged) would skip %u of which %u changed something; resize callbacks %u; differences: items %u, header %u (%u calls not compared)",
			g_km.changed - g_km0.changed,
			g_km.gate_same - g_km0.gate_same,
			g_km.gate_changed - g_km0.gate_changed,
			g_km.callbacks - g_km0.callbacks, g_km.bad_items,
			g_km.bad_head, g_km.skipped_cb - g_km0.skipped_cb);
	fprintf(stderr, " in %.1f s\n", (double)(now - g_since) / 1e9);
	g_km0 = g_km;
}
#endif

#if defined(HAVE_NAME2)
struct N2Stats {
	/*
	 *  calls; the game's own gate (+0xb2); empty strings; the rest
	 *  (a string, or not exact to skip)
	 */
	uint32_t calls, gated, empty, drawn;
	uint32_t draws; /* dry: draws reached (the hook) */
	/*
	 *  dry: an empty string that drew, or whose matrix is not the
	 *  one the wrap sets
	 */
	uint32_t bad_draw, bad_matrix;
};
static struct N2Stats g_n2, g_n20;
static int g_n2_on, g_n2_dry;
static uint32_t g_n2_mat; /* the guest heap's 64 bytes the matrix is built in */

static void n2_draw_hook(Guest *g)
{
	(void)g;
	g_n2.draws++;
}

static void n2_wrap(Guest *g)
{
	const uint32_t self = g->ecx;

	g_n2.calls++;
	if (rd16(self + 0xb2) != 0) {
		g_n2.gated++;
		rt_return(g, g->eax, 12);
		return;
	}
	const uint32_t pos = rt_arg(g, 0), str = rt_arg(g, 1);
	const uint32_t dev = rd32(FFXI_SCENE_DEV + RD);
	const int empty = pos && str && dev && rd8(str) == 0;

	if (!empty) {
		g_n2.drawn++;
		rt_orig_name2_line(g);
		return;
	}
	g_n2.empty++;
	uint32_t m[16];
	const uint32_t p3[3] = { rd32(pos), rd32(pos + 4), rd32(pos + 8) };

	n2_matrix(m, p3);
	if (g_n2_dry) {
		const uint32_t d0 = g_n2.draws;

		rt_orig_name2_line(g);
		if (g_n2.draws != d0 && g_n2.bad_draw++ < 5)
			fprintf(stderr,
				"[uifast] name2 dry: an empty string drew (%u draws)\n",
				g_n2.draws - d0);
		for (int i = 0; i < 16; ++i)
			if (rd32(dev + 0x93c + 4u * (unsigned int)i) != m[i]) {
				if (g_n2.bad_matrix++ < 5)
					fprintf(stderr,
						"[uifast] name2 dry: the wrapper's world matrix word %d is %08x, the wrap's %08x\n",
						i,
						rd32(dev + 0x93c +
						     4u * (unsigned int)i),
						m[i]);
				break;
			}
		return;
	}
	if (!g_n2_mat)
		g_n2_mat = gheap_alloc(64, 0);
	if (!g_n2_mat) {
		g_n2.drawn++;
		g_n2.empty--;
		rt_orig_name2_line(g);
		return;
	}
	for (int i = 0; i < 16; ++i)
		wr32(g_n2_mat + 4u * (unsigned int)i, m[i]);
	const uint32_t args[2] = { 0x100u, g_n2_mat };

	guest_thiscall(FFXI_NAME2_SET_TRANSFORM + RD, dev, 2, args);
	rt_return(g, g->eax, 12);
}

static void n2_install(void)
{
	rt_wrap_name2_line = g_n2_on || g_n2_dry ? n2_wrap : NULL;
	rt_hook_name2_draw = g_n2_dry ? n2_draw_hook : NULL;
}

static void n2_log(uint64_t now)
{
	fprintf(stderr,
		"[uifast] name2 %s: %u calls (%u by the game's gate, %u empty strings, %u to the game)",
		g_n2_dry ? "dry" : "on", g_n2.calls - g_n20.calls,
		g_n2.gated - g_n20.gated, g_n2.empty - g_n20.empty,
		g_n2.drawn - g_n20.drawn);
	if (g_n2_dry)
		fprintf(stderr,
			"; empty strings that drew %u, whose matrix differs %u (draws reached in all: %u)",
			g_n2.bad_draw, g_n2.bad_matrix,
			g_n2.draws - g_n20.draws);
	fprintf(stderr, " in %.1f s\n", (double)(now - g_since) / 1e9);
	g_n20 = g_n2;
}
#endif

void uifast_setup(void)
{
	const char *v;
	const char *uf = getenv("FFXI_UIFAST");
	const int uf_off = uf && uf[0] == '0';
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_UIFAST_LOG");

	g_ui_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_ui_log = 1;
#endif
#if defined(HAVE_KMITEM)
	if (!km_check_code())
		fprintf(stderr,
			"[uifast] f_1021d2c0 is not `mov al, 1; ret` in this image: kmitem stays off\n");
	else {
		v = getenv("FFXI_KMITEM_DRY");
		if (v && v[0] == '1') {
			g_km_dry = 1;
		} else if (!uf_off) {
			v = getenv("FFXI_KMITEM");
			if (v && v[0] == '1')
				g_km_on = 1;
#if !defined(FFXI_WII) && !defined(XI_WII_HOST_TEST)
			else if (!v || !*v)
				g_km_on = 1;
#endif
			/*
			 *  the PS2's m_UpdateCount gate (it brings the native
			 *  tail with it for the calls it lets by)
			 */
			v = getenv("FFXI_KMITEM_GATE");
			if (v && v[0] == '1')
				g_km_gate = 1;
#if !defined(XI_WII_HOST_TEST)
			/* On by default; FFXI_KMITEM_GATE=0 disables it. */
			else if (!v || !*v)
				g_km_gate = 1;
#endif
		}
		km_install();
	}
#endif
#if defined(HAVE_NAME2)
	const char *n2 = getenv("FFXI_NAME2");

	v = getenv("FFXI_NAME2_DRY");
	if (v && v[0] == '1')
		g_n2_dry = 1;
	else if (!uf_off) {
		if (n2 && n2[0] == '1')
			g_n2_on = 1;
#if !defined(XI_WII_HOST_TEST)
		/* On by default; FFXI_NAME2=0 or FFXI_UIFAST=0 turns it off. */
		else if (!n2 || !*n2)
			g_n2_on = 1;
#endif
	}
	n2_install();
#endif
	g_since = rt_monotonic_ns();
}

int kmitem_set(int on)
{
#if defined(HAVE_KMITEM)
	if (g_km_dry)
		return -2;
	if (on && !km_check_code())
		return -1;
	g_km_on = on != 0;
	km_install();
	fprintf(stderr, "[uifast] kmitem %s (FFXI_KMITEM, the kmitem lever)\n",
		g_km_on ? "native" : "the game's");
	return 0;
#else
	(void)on;
	return -1;
#endif
}
int kmitem_get(void)
{
#if defined(HAVE_KMITEM)
	return g_km_on || g_km_dry;
#else
	return 0;
#endif
}

int kmgate_set(int on)
{
#if defined(HAVE_KMITEM)
	if (g_km_dry)
		return -2;
	if (on && !km_check_code())
		return -1;
	g_km_gate = on != 0;
	km_install();
	fprintf(stderr,
		"[uifast] kmitem gate %s (FFXI_KMITEM_GATE, the kmgate lever)\n",
		g_km_gate ? "on" : "off");
	return 0;
#else
	(void)on;
	return -1;
#endif
}
int kmgate_get(void)
{
#if defined(HAVE_KMITEM)
	return g_km_gate;
#else
	return 0;
#endif
}

int name2_set(int on)
{
#if defined(HAVE_NAME2)
	if (g_n2_dry)
		return -2;
	g_n2_on = on != 0;
	n2_install();
	fprintf(stderr, "[uifast] name2 %s (FFXI_NAME2, the name2 lever)\n",
		g_n2_on ? "native" : "the game's");
	return 0;
#else
	(void)on;
	return -1;
#endif
}
int name2_get(void)
{
#if defined(HAVE_NAME2)
	return g_n2_on || g_n2_dry;
#else
	return 0;
#endif
}

unsigned int uifast_dry_bad(void)
{
	unsigned int n = 0;
#if defined(HAVE_KMITEM)
	n += g_km.bad_items + g_km.bad_head;
#endif
#if defined(HAVE_NAME2)
	n += g_n2.bad_draw + g_n2.bad_matrix;
#endif
	return n;
}
unsigned int uifast_dry_calls(void)
{
	unsigned int n = 0;
#if defined(HAVE_KMITEM)
	n += g_km.calls;
#endif
#if defined(HAVE_NAME2)
	n += g_n2.calls;
#endif
	return n;
}

void uifast_frame(void)
{
	int any_dry = 0;
#if defined(HAVE_KMITEM)
	any_dry |= g_km_dry;
#endif
#if defined(HAVE_NAME2)
	any_dry |= g_n2_dry;
#endif
	if (!any_dry && !g_ui_log)
		return;
	int shown = 0;
	const uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
#if defined(HAVE_KMITEM)
	if ((g_km_on || g_km_dry || g_km_gate) && g_km.calls != g_km0.calls) {
		km_log(now);
		shown = 1;
	}
#endif
#if defined(HAVE_NAME2)
	if ((g_n2_on || g_n2_dry) && g_n2.calls != g_n20.calls) {
		n2_log(now);
		shown = 1;
	}
#endif
	(void)shown;
	g_since = now;
}
