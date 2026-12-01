/*
 * KzObject::UpdateMotion as native code. host/kzpose_core.h says what and
 * how. Each function here mirrors one of the game's (named in its comment by
 * its 2026-11-02 address and its PS2 name) and does its operations in the
 * game's order. The comments give the x87 sequence where the order is not the
 * obvious one. rdf() is a float read from guest memory (an fld dword, exact in
 * double); WF() is an fstp dword.
 */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include "kzpose_core.h"

#include <math.h>
#include <string.h>

#include "runtime.h"

/* guest memory: direct, or through the trace hooks (host/kzpose_trace.c) */
#if defined(KZPOSE_TRACE)
#define KZ_RUN kzpose_run_trace
static inline uint8_t R8(uint32_t a)
{
	kzpose_trace_read(a, 1);
	return rd8(a);
}
static inline uint16_t R16(uint32_t a)
{
	kzpose_trace_read(a, 2);
	return rd16(a);
}
static inline uint32_t R32(uint32_t a)
{
	kzpose_trace_read(a, 4);
	return rd32(a);
}
static inline void W8(uint32_t a, uint8_t v)
{
	kzpose_trace_write(a, 1);
	wr8(a, v);
}
static inline void W32(uint32_t a, uint32_t v)
{
	kzpose_trace_write(a, 4);
	wr32(a, v);
}
#else
#define KZ_RUN kzpose_run
#define R8 rd8
#define R16 rd16
#define R32 rd32
#define W8 wr8
#define W32 wr32
#endif

static inline float asf(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t asu(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
/* fld dword [a] */
static inline double rdf(uint32_t a)
{
	return (double)asf(R32(a));
}
/* fstp dword [a] */
static inline void WF(uint32_t a, double v)
{
	W32(a, asu((float)v));
}

#define ONE_BITS 0x3f800000u

/* one call's state */
struct kz_ctx {
	Guest *g;
	const struct kzpose_env *e;
	struct kzpose_stats *st;
	/*
	 * f_1002a140's frame: esp inside its body (entry - 0x24); guest calls
	 * push below it
	 */
	uint32_t fr;
	/*
	 * the x87 control word (ftol's rounding is truncation whatever it
	 * holds)
	 */
	unsigned int cw;
	double c1, c0, eps, d1, d0; /* the .rdata constants, read once a call */
};

/* guest calls */
/*
 * thiscall `target` on `self` with n stack arguments (args[0] the first), the
 * return address the game's call site (f_1002a140 + off): from esp `sp` as the
 * game's frame has it. The callee pops its arguments (ret n): esp `expect`
 * after it.
 */
static uint32_t gcall_at(struct kz_ctx *k, uint32_t sp, uint32_t expect,
			 uint32_t target, uint32_t self, unsigned int n,
			 const uint32_t *args, uint32_t ret_off)
{
	Guest *g = k->g;
	uint32_t s = sp;

	for (unsigned int i = n; i-- > 0;) {
		s -= 4;
		W32(s, args[i]);
	}
	s -= 4;
	W32(s, k->e->ret_base + ret_off);
	g->esp = s;
	g->ecx = self;
	rt_call_indirect(g, target);
	if (g->esp != expect) {
		k->st->stack_bad++;
		g->esp = expect;
	}
#if defined(KZPOSE_TRACE)
	kzpose_trace_call(target, g->eax);
#endif
	return g->eax;
}
static uint32_t gcall(struct kz_ctx *k, uint32_t target, uint32_t self,
		      unsigned int n, const uint32_t *args, uint32_t ret_off)
{
	return gcall_at(k, k->fr, k->fr, target, self, n, args, ret_off);
}

/* small leaves */
/* f_10072fb0: a handle's object (the resource manager's GetData) */
static inline uint32_t deref(uint32_t h)
{
	return h ? R32(h) : 0;
}

/*
 * f_10071060 on the handle at p: the manager's slot it names holds a live
 * resource (f_100741e0), and that resource's root (f_10071f80 -> f_10072240: up
 * +0x28 until a node is its own) has nothing at +0x1c
 */
static int handle_ok(struct kz_ctx *k, uint32_t p)
{
	uint32_t mgr = R32(k->e->res_mgr), h = R32(p);
	uint32_t lo = mgr + 8u, hi = mgr + 0x40004u;
	int ok = 0;

	if (h >= lo && h <= hi) {
		uint32_t v = h ? R32(h) : 0;

		if (v < lo)
			ok = 1;
		else {
			v = h ? R32(h) : 0;
			ok = v > hi;
		}
	}
	if (!ok)
		return 0;
	h = R32(p);
	if (!h)
		return 0;
	uint32_t x = R32(h);

	if (!x)
		return 0;
	for (;;) {
		uint32_t c = R32(x + 0x28u);

		c = c ? R32(c) : 0;
		if (c == x)
			break;
		c = R32(x + 0x28u);
		if (!c) {
			x = 0;
			break;
		}
		x = R32(c);
	}
	return R32(x + 0x1cu) == 0;
}

/*
 * f_1002a9b0 (thiscall on the KzObject, the element id): its skeleton's element
 * table entry, or 0
 */
static uint32_t elem_find(struct kz_ctx *k, uint32_t obj, uint32_t id)
{
	uint32_t E = obj + 8u, base = 0;

	if (R32(E + 4u) && handle_ok(k, E + 4u)) {
		uint32_t skd = deref(R32(E + 4u));

		base = skd + (uint32_t)R16(skd + 0x32u) * 30u + 0x34u;
	}
	if (!base)
		return 0;
	if (id >= 0x80u)
		return 0;
	return (uint32_t)(int32_t)(int16_t)R16(base + id * 26u + 4u);
}

/* KzFQuat */
/*
 * KzModCh::GetTransAtTime f_10033220 (PS2 0x14fe30): this a, toward b by t, the
 * shorter way, not normalised. b's words as they are (it may be a copy); out
 * the four words
 */
static void trans_at_time(const struct kz_ctx *k, const float a[4],
			  const uint32_t b[4], uint32_t tb, uint32_t out[4])
{
	double t = (double)asf(tb);

	if (t == k->c1) {
		memcpy(out, b, 16);
		return;
	}
	/* fld a.w fmul b.w; fld b.z fmul a.z; faddp; + b.y*a.y; + b.x*a.x */
	double d = (double)a[3] * asf(b[3]);

	d = d + (double)asf(b[2]) * a[2];
	d = d + (double)asf(b[1]) * a[1];
	d = d + (double)asf(b[0]) * a[0];
	float bn[4];

	if (d < k->c0)
		for (int i = 0; i < 4; ++i)
			bn[i] = (float)-(double)asf(b[i]);
	else
		for (int i = 0; i < 4; ++i)
			bn[i] = asf(b[i]);
	float s = (float)(k->c1 - t);

	for (int i = 0; i < 4; ++i)
		out[i] = asu((float)((double)s * a[i] + (double)bn[i] * t));
}

static inline void load4(uint32_t a, float v[4])
{
	for (int i = 0; i < 4; ++i)
		v[i] = asf(R32(a + 4u * i));
}

/*
 * f_10032b50 (KzFQuat's product, PS2 __ml__ 0x14ddc0's order): this a, b; out
 * the four words
 */
static void quat_mul(const float a[4], const float b[4], uint32_t out[4])
{
	double ax = a[0], ay = a[1], az = a[2], aw = a[3], bx = b[0], by = b[1],
	       bz = b[2], bw = b[3];
	double c0 = ay * bz - by * az;
	double c1 = bx * az - ax * bz;
	float c2 = (float)(by * ax - ay * bx);
	float w = (float)(bw * aw - ((bx * ax + by * ay) + bz * az));
	float x = (float)((bw * ax + bx * aw) + c0);
	float y = (float)((by * aw + bw * ay) + c1);
	float z = (float)((bw * az + bz * aw) + (double)c2);

	out[0] = asu(x);
	out[1] = asu(y);
	out[2] = asu(z);
	out[3] = asu(w);
}

/*
 * f_10032da0 (KzFQuat::normalize, PS2 0x14e340): the quaternion at q made unit
 * length, or left when its length is 0
 */
static void quat_normalize(const struct kz_ctx *k, uint32_t q)
{
	double x = rdf(q), y = rdf(q + 4u), z = rdf(q + 8u), w = rdf(q + 12u);
	double l2 = ((x * x + y * y) + z * z) + w * w;
	double s;

	if (l2 > k->d0)
		s = k->d1 / sqrt(l2);
	else
		s = k->c1;
	for (uint32_t i = 0; i < 16u; i += 4u)
		WF(q + i, s * rdf(q + i));
}

/*
 * KzFQuat::GetMatrix f_10032fe0 (PS2 0x14e280): the rotation of the quaternion
 * at q into the matrix at m, its translation 0
 */
static void quat_matrix(const struct kz_ctx *k, uint32_t q, uint32_t m)
{
	double x = rdf(q), y = rdf(q + 4u), z = rdf(q + 8u), w = rdf(q + 12u);
	double xx = x * x, yy = y * y, zz = z * z;
	double xy = y * x;
	float yz = (float)(z * y);
	double zw = z * w;
	float xz = (float)(z * x);
	float yw = (float)(y * w);
	float xw = (float)(w * x);

	W32(m + 0x0cu, 0), W32(m + 0x1cu, 0), W32(m + 0x2cu, 0),
		W32(m + 0x38u, 0);
	W32(m + 0x34u, 0);
	W32(m + 0x30u, 0);
	double t = zz + yy;

	t = t + t;
	WF(m + 0x00u, k->c1 - t);
	t = zw + xy;
	WF(m + 0x04u, t + t);
	t = (double)xz - (double)yw;
	WF(m + 0x08u, t + t);
	t = xy - zw;
	WF(m + 0x10u, t + t);
	t = zz + xx;
	t = t + t;
	WF(m + 0x14u, k->c1 - t);
	t = (double)xw + (double)yz;
	WF(m + 0x18u, t + t);
	t = (double)yw + (double)xz;
	WF(m + 0x20u, t + t);
	t = (double)yz - (double)xw;
	WF(m + 0x24u, t + t);
	t = yy + xx;
	t = t + t;
	WF(m + 0x28u, k->c1 - t);
	W32(m + 0x3cu, ONE_BITS);
}

/* matrices */
static inline void load16(uint32_t a, double v[16])
{
	for (int i = 0; i < 16; ++i)
		v[i] = rdf(a + 4u * (uint32_t)i);
}
static inline void store16(uint32_t a, const float v[16])
{
	for (int i = 0; i < 16; ++i)
		W32(a + 4u * (uint32_t)i, asu(v[i]));
}

/*
 * f_10027d10: A = A x B (rows of A times B), each row's sum in its order and
 * each product's operands in the x87's (st0 op memory, st1 op st0: which NaN
 * comes through when two meet); computed whole, then stored
 */
static void mat_mul_d(const double *A, const double *B, float *T)
{
	for (int c = 0; c < 4; ++c) {
		double b0 = B[c], b1 = B[4 + c], b2 = B[8 + c], b3 = B[12 + c];

		T[c] = (float)(((b2 * A[2] + A[1] * b1) + A[0] * b0) +
			       b3 * A[3]);
		T[4 + c] = (float)(((A[5] * b1 + b2 * A[6]) + A[4] * b0) +
				   b3 * A[7]);
		T[8 + c] = (float)(((b2 * A[10] + A[8] * b0) + A[11] * b3) +
				   b1 * A[9]);
		T[12 + c] = (float)(((A[12] * b0 + A[15] * b3) + b2 * A[14]) +
				    A[13] * b1);
	}
}
static void mat_mul(uint32_t a, uint32_t b)
{
	double A[16], B[16];
	float T[16];

	load16(a, A);
	load16(b, B);
	mat_mul_d(A, B, T);
	store16(a, T);
}

/* f_10027e90: A = B x A */
static void mat_premul(uint32_t a, const double *B)
{
	double A[16];
	float T[16];

	load16(a, A);
	for (int c = 0; c < 4; ++c) {
		double a0 = A[c], a1 = A[4 + c], a2 = A[8 + c], a3 = A[12 + c];

		T[c] = (float)(((a2 * B[2] + B[1] * a1) + B[3] * a3) +
			       B[0] * a0);
		T[4 + c] = (float)(((B[4] * a0 + a2 * B[6]) + a3 * B[7]) +
				   a1 * B[5]);
		T[8 + c] = (float)(((B[11] * a3 + a2 * B[10]) + B[9] * a1) +
				   B[8] * a0);
		T[12 + c] = (float)(((B[15] * a3 + B[13] * a1) + a2 * B[14]) +
				    B[12] * a0);
	}
	store16(a, T);
}

/* f_10027340: out = a * b, by component (3) */
static void vec_mul(uint32_t out, uint32_t a, uint32_t b)
{
	for (uint32_t i = 0; i < 12u; i += 4u)
		WF(out + i, rdf(a + i) * rdf(b + i));
}
/* f_10026eb0: three words copied */
static void vec_copy(uint32_t dst, uint32_t src)
{
	for (uint32_t i = 0; i < 12u; i += 4u)
		W32(dst + i, R32(src + i));
}

/*
 * the root's turn in f_10034620: identity (f_100279b0) x the turn about y by
 * 3pi/2 (f_10027bd0: fsin, fcos, the matrix, f_10027d10), as floats; the same
 * every call (the angle is an immediate)
 */
static const float *root_turn(const struct kz_ctx *k)
{
	static float M[16];
	static int made;

	if (!made) {
		double ang = (double)asf(0x4096cbe4u); /* 4.712389f */
		double s = sin(ang), c = cos(ang);
		double I[16] = {
			1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1
		};
		float r[16] = { [0] = 1, [5] = 1, [10] = 1, [15] = 1 };

		r[0] = (float)c, r[2] = (float)-s, r[8] = (float)s,
		r[10] = (float)c;
		double R[16];

		for (int i = 0; i < 16; ++i)
			R[i] = r[i];
		mat_mul_d(I, R, M);
		made = 1;
	}
	(void)k;
	return M;
}

/*
 * f_10034330: the pose globals for the KzObject's element holder E (KzObject +
 * 8)
 */
static int prepare(struct kz_ctx *k, uint32_t E)
{
	const struct kzpose_env *e = k->e;

	if (!R32(E + 4u) || !R32(E + 8u) || !R32(E + 0x14u))
		return 0;
	uint32_t skd = deref(R32(E + 4u));

	W32(e->skd, skd);
	uint32_t n = R16(skd + 0x32u);

	W32(e->count, n);
	W32(e->mats, R32(E + 0x0cu));
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t f = R32(E + 0x14u) + i;

		W8(f, R8(f) & 0x80u);
		W32(e->done + 4u * i, 1);
	}
	W32(e->flags, R32(E + 0x14u));
	return 1;
}

/* the bones f_10034330 would set up: more than the arrays hold is the game's */
static uint32_t skd_count(uint32_t E)
{
	return R16(deref(R32(E + 4u)) + 0x32u);
}

/*
 * f_10034620's and f_100347d0's: the skeleton f_10034330 set (none: they return
 * at once) within the arrays
 */
static int set_ok(struct kz_ctx *k, uint32_t E)
{
	return !R32(E + 4u) || R16(R32(k->e->skd) + 0x32u) <= KZPOSE_MAX_BONES;
}

/*
 * KzMOD (PS2 kazumi/KzMod.cpp). A KzMOD's channels from +0x3a, 0x54 bytes each:
 * the element (dword), then dwords: 4 key offsets of the rotation's components,
 * their 4 defaults, 3 of the translation's, 3 defaults, 3 of the scale's, 3
 * defaults. An offset names the component's keys in the KzMOD's dwords from
 * +0x3a (key i at +0x3a + 4 (offset + i)); 0 the default; the rotation's and
 * translation's top bit set marks an additive channel (layers > 0). The work
 * arrays (kz_work_a, kz_work_b) hold 0x34 bytes an element: rotation (4),
 * translation (3), scale (3), global scale (3).
 */
#define KEY(mod, off, idx) ((mod) + ((off) + (idx)) * 4u + 0x3au)

/* the frame's whole part, f_1031326c (ftol: truncation) */
static inline uint32_t ftol(const struct kz_ctx *k, double v)
{
	return (uint32_t)fist64_cw(k->cw | 0x0c00u, v);
}

/*
 * BlendElement f_10019b30 (PS2 0x14f250): channel ch of the KzMOD at frame
 * `fb`, into the element's entry
 */
static int blend_element(struct kz_ctx *k, uint32_t mod, int32_t layer,
			 uint32_t ch, uint32_t eno, uint32_t fb, uint32_t buf)
{
	double frame = (double)asf(fb);
	uint32_t idx = ftol(k, frame);
	float frac = (float)(frame -
			     (double)(uint64_t)idx); /* fild qword {idx, 0} */
	uint32_t c = mod + ch * 84u; /* + 0x3a: the channel */
	uint32_t q[4] = { 0, 0, 0, ONE_BITS };
	uint32_t bq = buf + eno * 0x34u;

	for (uint32_t i = 0; i < 4u; ++i) {
		uint32_t off = R32(c + 0x3eu + 4u * i);

		if (off) {
			if ((int32_t)off < 0 && layer != 0)
				goto additive_rotation;
			off &= 0x7fffffffu;
		}
		if (!off) {
			uint32_t d = c + 0x4eu + 4u * i;

			W32(bq + 4u * i, R32(d));
			q[i] = R32(d);
		} else {
			W32(bq + 4u * i, R32(KEY(mod, off, idx)));
			q[i] = R32(KEY(mod, off, idx + 1u));
		}
	}
	{
		float a[4];
		uint32_t r[4];

		load4(bq, a);
		trans_at_time(k, a, q, asu(frac), r);
		for (uint32_t i = 0; i < 4u; ++i)
			W32(bq + 4u * i, r[i]);
	}
	int result;
	uint32_t T = bq + 0x10u, S = bq + 0x1cu;

	if ((int32_t)R32(c + 0x5eu) < 0 && layer != 0) {
		/* an additive translation: none; the scale's keys */
		uint32_t ds[3];

		for (uint32_t i = 0; i < 3u; ++i) {
			W32(T + 4u * i, 0);
			uint32_t off = R32(c + 0x76u + 4u * i);

			if (!off) {
				ds[i] = 0;
				W32(S + 4u * i, R32(c + 0x82u + 4u * i));
			} else {
				W32(S + 4u * i, R32(KEY(mod, off, idx)));
				uint32_t k1 = R32(KEY(mod, off, idx + 1u)),
					 k0 = R32(KEY(mod, off, idx));
				ds[i] = asu((float)((double)asf(k1) -
						    (double)asf(k0)));
			}
		}
		for (uint32_t i = 0; i < 3u; ++i)
			WF(S + 4u * i,
			   (double)frac * asf(ds[i]) + rdf(S + 4u * i));
		result = 0;
	} else {
		uint32_t dt[3], ds[3];

		for (uint32_t i = 0; i < 3u; ++i) {
			uint32_t off = R32(c + 0x5eu + 4u * i) & 0x7fffffffu;

			if (!off) {
				dt[i] = 0;
				W32(T + 4u * i, R32(c + 0x6au + 4u * i));
			} else {
				W32(T + 4u * i, R32(KEY(mod, off, idx)));
				uint32_t k1 = R32(KEY(mod, off, idx + 1u)),
					 k0 = R32(KEY(mod, off, idx));
				dt[i] = asu((float)((double)asf(k1) -
						    (double)asf(k0)));
			}
			off = R32(c + 0x76u + 4u * i);
			if (!off) {
				ds[i] = 0;
				W32(S + 4u * i, R32(c + 0x82u + 4u * i));
			} else {
				W32(S + 4u * i, R32(KEY(mod, off, idx)));
				uint32_t k1 = R32(KEY(mod, off, idx + 1u)),
					 k0 = R32(KEY(mod, off, idx));
				ds[i] = asu((float)((double)asf(k1) -
						    (double)asf(k0)));
			}
		}
		for (uint32_t i = 0; i < 3u; ++i) {
			WF(T + 4u * i,
			   (double)frac * asf(dt[i]) + rdf(T + 4u * i));
			WF(S + 4u * i,
			   (double)frac * asf(ds[i]) + rdf(S + 4u * i));
		}
		result = 1;
	}
	if (eno == 0)
		W32(buf + 0x1cu, ONE_BITS), W32(buf + 0x20u, ONE_BITS),
			W32(buf + 0x24u, ONE_BITS);
	return result;

additive_rotation:
	/*
	 * a rotation channel marked additive on a layer: the identity on layers
	 * 1-4, nothing on 5 and 6
	 */
	if (layer >= 5)
		return 0;
	W32(bq + 0x00u, 0), W32(bq + 0x04u, 0), W32(bq + 0x08u, 0),
		W32(bq + 0x0cu, ONE_BITS);
	W32(bq + 0x10u, 0);
	W32(bq + 0x14u, 0);
	W32(bq + 0x18u, 0);
	W32(bq + 0x1cu, ONE_BITS), W32(bq + 0x20u, ONE_BITS),
		W32(bq + 0x24u, ONE_BITS);
	return 0;
}

/*
 * CalcElement f_10019ee0 (PS2 0x14f010): the same channel weighted by w into
 * what the entry holds
 */
static void calc_element(struct kz_ctx *k, uint32_t mod, int32_t layer,
			 uint32_t ch, uint32_t eno, uint32_t fb, uint32_t wb,
			 uint32_t buf)
{
	double frame = (double)asf(fb), w = (double)asf(wb);
	uint32_t idx = ftol(k, frame);
	float frac = (float)(frame - (double)(int32_t)idx); /* fild dword */
	uint32_t c = mod + ch * 84u;
	uint32_t q1[4] = { 0, 0, 0, ONE_BITS }, q2[4] = { 0, 0, 0, ONE_BITS };
	uint32_t bq = buf + eno * 0x34u;
	uint32_t T = bq + 0x10u, S = bq + 0x1cu;

	for (uint32_t i = 0; i < 4u; ++i) {
		uint32_t off = R32(c + 0x3eu + 4u * i);

		if (off) {
			if ((int32_t)off < 0 && layer != 0)
				goto additive_rotation;
			off &= 0x7fffffffu;
		}
		if (!off)
			q2[i] = q1[i] = R32(c + 0x4eu + 4u * i);
		else {
			q2[i] = R32(KEY(mod, off, idx));
			q1[i] = R32(KEY(mod, off, idx + 1u));
		}
	}
	{
		/*
		 * the channel's rotation at the frame (q2 toward q1 by frac),
		 * then the entry's toward it by w
		 */
		float a[4];
		uint32_t r[4];

		for (int i = 0; i < 4; ++i)
			a[i] = asf(q2[i]);
		trans_at_time(k, a, q1, asu(frac), r);
		load4(bq, a);
		trans_at_time(k, a, r, wb, q2);
		for (uint32_t i = 0; i < 4u; ++i)
			W32(bq + 4u * i, q2[i]);
	}
	float t0[3], s0[3], dt[3], ds[3];

	for (uint32_t i = 0; i < 3u; ++i) {
		uint32_t off = R32(c + 0x5eu + 4u * i) & 0x7fffffffu;

		if (!off) {
			dt[i] = asf(0);
			t0[i] = asf(R32(c + 0x6au + 4u * i));
		} else {
			uint32_t k1 = R32(KEY(mod, off, idx + 1u)),
				 k0 = R32(KEY(mod, off, idx));
			dt[i] = (float)((double)asf(k1) - (double)asf(k0)),
			t0[i] = asf(k0);
		}
		off = R32(c + 0x76u + 4u * i);
		if (!off) {
			ds[i] = asf(0);
			s0[i] = asf(R32(c + 0x82u + 4u * i));
		} else {
			uint32_t k1 = R32(KEY(mod, off, idx + 1u)),
				 k0 = R32(KEY(mod, off, idx));
			ds[i] = (float)((double)asf(k1) - (double)asf(k0)),
			s0[i] = asf(k0);
		}
	}
	for (int i = 0; i < 3; ++i) {
		t0[i] = (float)((double)frac * dt[i] + (double)t0[i]);
		s0[i] = (float)((double)frac * ds[i] + (double)s0[i]);
	}
	double om = k->c1 - w;

	for (uint32_t i = 0; i < 3u; ++i)
		WF(T + 4u * i, om * rdf(T + 4u * i) + (double)t0[i] * w);
	if (eno == 0)
		W32(buf + 0x1cu, ONE_BITS), W32(buf + 0x20u, ONE_BITS),
			W32(buf + 0x24u, ONE_BITS);
	else
		for (uint32_t i = 0; i < 3u; ++i)
			WF(S + 4u * i,
			   om * rdf(S + 4u * i) + (double)s0[i] * w);
	return;

additive_rotation:
	if (layer >= 5)
		return;
	{
		float a[4];
		uint32_t r[4];

		load4(bq, a);
		trans_at_time(k, a, q2, wb, r);
		for (uint32_t i = 0; i < 4u; ++i)
			W32(bq + 4u * i, r[i]);
	}
	{
		double om = k->c1 - w, wz = w * k->c0;

		for (uint32_t i = 0; i < 3u; ++i)
			WF(T + 4u * i, om * rdf(T + 4u * i) + wz);
		if (eno == 0)
			W32(buf + 0x1cu, ONE_BITS), W32(buf + 0x20u, ONE_BITS),
				W32(buf + 0x24u, ONE_BITS);
		else
			for (uint32_t i = 0; i < 3u; ++i)
				WF(S + 4u * i, om * rdf(S + 4u * i) + w);
	}
}

/*
 * KzMOD::CalcMotionData f_10019a50 (PS2 0x14ead0): every channel of the motion
 * at the frame, by the element's flags (bit 7 set and bit 6 clear: kind 0
 * blended, 1 weighted; a blend that ends sets bit 0)
 */
static void calc_motion_data(struct kz_ctx *k, uint32_t mod, int32_t layer,
			     uint32_t fb, uint32_t wb, uint32_t buf)
{
	if ((double)asf(wb) < k->eps)
		return;
	uint32_t n = (uint32_t)(int32_t)(int16_t)R16(mod + 0x32u);
	uint32_t ch = mod + 0x3au;

	for (uint32_t i = 0; i < n; ++i, ch += 0x54u) {
		uint32_t eno = R32(ch);
		uint8_t fl = R8(R32(k->e->flags) + eno);

		if (!(fl & 0x80u) || (fl & 0x40u))
			continue;
		if ((fl & 0x3fu) == 0) {
			if (blend_element(k, mod, layer, i, eno, fb, buf)) {
				uint32_t f = R32(k->e->flags) + eno;

				W8(f, R8(f) | 1u);
			}
		} else if ((fl & 0x3fu) == 1)
			calc_element(k, mod, layer, i, eno, fb, wb, buf);
	}
}

/*
 * KzMotionQue::CalcMotion f_1001ab60 (PS2 0x150690): the queue's motion at its
 * frame, by its weight (1 on layers 5 and 6 when it is the first)
 */
static void que_calc(struct kz_ctx *k, uint32_t q, int32_t layer, uint32_t buf,
		     uint32_t prev)
{
	uint32_t wb = R32(q + 0x10u);

	if (!prev && layer >= 5)
		wb = ONE_BITS;
	if (R32(q + 0x34u) && handle_ok(k, q + 0x34u)) {
		uint32_t fb = R32(q + 0x24u);
		uint32_t mod = deref(R32(q + 0x34u));

		calc_motion_data(k, mod, layer, fb, wb, buf);
	}
}

/*
 * KzMotionQueList::CalcMotion f_1001b230 (PS2 0x151030): its queues in order,
 * each but those the next covers whole (weight 1); the list's weight on layers
 * > 0
 */
static void list_calc(struct kz_ctx *k, uint32_t list, int32_t layer,
		      uint32_t buf)
{
	W32(list + 0x0cu, 0);
	uint32_t prev = 0;

	for (uint32_t q = R32(list + 4u); q; q = R32(q + 4u)) {
		uint32_t next = R32(q + 4u);

		if (!next || !((double)asf(R32(next + 0x10u)) == k->c1))
			que_calc(k, q, layer, buf, prev);
		if (layer != 0) {
			double w = rdf(q + 0x10u);
			double v = (k->c1 - w) * rdf(list + 0x0cu);

			WF(list + 0x0cu, v + rdf(q + 0x1cu) * w);
		}
		prev = q;
	}
}

/* f_100276a0: out = (1 - t) a + t b by component; here out and a the same */
static void vec_lerp(const struct kz_ctx *k, uint32_t out, uint32_t b,
		     uint32_t a, uint32_t tb)
{
	double t = (double)asf(tb), s = k->c1 - t;

	for (uint32_t i = 0; i < 12u; i += 4u) {
		double v = s * rdf(a + i);

		WF(out + i, v + t * rdf(b + i));
	}
}

/*
 * KzMotionMan::CalcMotion f_1001a420 (PS2 0x2d3360) on the motion manager mm
 * (KzObject + 0x24): the elements reset, lists 4..0 into work array A (an
 * element they set held after, bit 6), lists 5 and 6 into B and blended into A
 * by the list's weight. 0 when no list has a queue. Its native preconditions:
 * the statics made and every queue's CalcMotion KzMotionQue's (*why: 1, 2).
 */
static int calc_motion_ok(struct kz_ctx *k, uint32_t mm, int *why)
{
	if (!(R8(k->e->static_init) & 1u))
		return *why = 1, 0;
	if (R32(k->e->count) > KZPOSE_MAX_BONES)
		return *why = 3, 0;
	for (uint32_t l = 0; l < 7u; ++l)
		for (uint32_t q = R32(mm + 0x14u * l + 4u); q; q = R32(q + 4u))
			if (R32(R32(q) + 0x38u) != k->e->que_calc)
				return *why = 2, 0;
	return 1;
}

static int calc_motion(struct kz_ctx *k, uint32_t mm)
{
	const struct kzpose_env *e = k->e;

	for (uint32_t i = 0; i < R32(e->count); ++i) {
		uint32_t a = e->work_a + i * 0x34u;

		for (uint32_t j = 0; j < 16u; j += 4u)
			W32(a + j, R32(e->static_quat + j));
		vec_copy(a + 0x10u, e->static_zero);
		vec_copy(a + 0x1cu, e->ones3);
	}
	uint32_t total = 0;

	for (int l = 4; l >= 0; --l)
		for (uint32_t q = R32(mm + 0x14u * (uint32_t)l + 4u); q;
		     q = R32(q + 4u))
			total++;
	if (!total)
		return 0;
	for (int l = 4; l >= 0; --l) {
		uint32_t list = mm + 0x14u * (uint32_t)l;

		if (!R32(list + 4u))
			continue;
		list_calc(k, list, l, e->work_a);
		for (uint32_t c = 0; c < R32(e->count); ++c) {
			uint32_t f = R32(e->flags) + c;
			uint8_t v = R8(f);

			if (v & 0x3fu)
				W8(f, v | 0x40u);
		}
	}
	for (int l = 5; l < 7; ++l) {
		uint32_t list = mm + 0x14u * (uint32_t)l;

		if (!R32(list + 4u))
			continue;
		for (uint32_t c = 0; c < R32(e->count); ++c) {
			uint32_t f = R32(e->flags) + c;

			W8(f, R8(f) & 0x80u);
		}
		list_calc(k, list, l, e->work_b);
		uint32_t wb = R32(list + 0x0cu);

		for (uint32_t c = 0; c < R32(e->count); ++c) {
			uint8_t v = R8(R32(e->flags) + c);

			if (!(v & 0x80u) || !(v & 0x3fu))
				continue;
			uint32_t a = e->work_a + c * 0x34u,
				 b = e->work_b + c * 0x34u;
			float qa[4];
			uint32_t qb[4], r[4];

			load4(a, qa);
			for (uint32_t j = 0; j < 4u; ++j)
				qb[j] = R32(b + 4u * j);
			trans_at_time(k, qa, qb, wb, r);
			for (uint32_t j = 0; j < 4u; ++j)
				W32(a + 4u * j, r[j]);
			vec_lerp(k, a + 0x10u, b + 0x10u, a + 0x10u, wb);
			vec_lerp(k, a + 0x1cu, b + 0x1cu, a + 0x1cu, wb);
		}
	}
	return 1;
}

/*
 * f_10034620 (KzElem::GetMatrix's half, PS2 0x14dbc0): each element's rotation
 * = the skeleton's rest rotation x the motion's, normalised; translation + the
 * rest's; the root's translation turned by 3pi/2 about y
 */
static void local_transforms(struct kz_ctx *k, uint32_t E)
{
	const struct kzpose_env *e = k->e;

	if (!R32(E + 4u))
		return;
	uint32_t skd = R32(e->skd);
	int32_t n = (int32_t)R16(skd + 0x32u);
	uint32_t p = skd + 0x3au;

	for (int32_t i = 0; i < n; ++i, p += 0x1eu) {
		float rest[4], a[4];

		for (uint32_t j = 0; j < 4u; ++j)
			rest[j] = asf(R32(p - 4u + 4u * j));
		uint32_t A = e->work_a + (uint32_t)i * 0x34u;
		uint32_t r[4];

		load4(A, a);
		quat_mul(a, rest, r);
		for (uint32_t j = 0; j < 4u; ++j)
			W32(A + 4u * j, r[j]);
		quat_normalize(k, A);
		uint32_t tx = R32(p + 0x0cu), ty = R32(p + 0x10u),
			 tz = R32(p + 0x14u);
		WF(A + 0x10u, (double)asf(tx) + rdf(A + 0x10u));
		WF(A + 0x14u, (double)asf(ty) + rdf(A + 0x14u));
		WF(A + 0x18u, (double)asf(tz) + rdf(A + 0x18u));
		if (i == 0) {
			const float *M = root_turn(k);
			double v[3] = { rdf(e->work_a + 0x10u),
					rdf(e->work_a + 0x14u),
					rdf(e->work_a + 0x18u) };
			for (int c = 0; c < 3; ++c) {
				double s = (double)M[8 + c] * v[2] +
					   (double)M[4 + c] * v[1];
				s = s + v[0] * (double)M[c];
				WF(e->work_a + 0x10u + 4u * (uint32_t)c,
				   s + (double)M[12 + c]);
			}
		}
	}
}

/*
 * f_100347d0 (KzObject::CalcLocalWorldMatrix / GetElemWorldMatrix, PS2 0x1528c0
 * / 0x1529d0): the elements' world matrices to `limit` (0: all) in the array at
 * [mats]. Pass 0: parent x local from the root (world w); an element whose
 * parent is not done is not either; the look-at pairs' targets first marked not
 * done and their scales multiplied. Pass 1: the pairs' targets take their
 * source's matrix; the rest not done made now. Pass 2: the global scale applied
 * to every matrix. Returns what the game's leaves in eax.
 */
static uint32_t bones(struct kz_ctx *k, uint32_t E, uint32_t w, uint32_t limit,
		      uint32_t mode, uint32_t pairs)
{
	const struct kzpose_env *e = k->e;

	if (!R32(E + 4u))
		return 0;
	uint32_t skd = R32(e->skd);
	uint32_t n = R16(skd + 0x32u);

	if (!limit)
		limit = n - 1u;
	uint32_t bp = skd + 0x34u; /* each element's parent byte, 0x1e apart */
	int32_t lim = (int32_t)limit;
#define WA(i) (e->work_a + (uint32_t)(i) * 0x34u)
#define MAT(i) (R32(e->mats) + ((uint32_t)(i) << 6))
	if (mode == 0) {
		if (pairs)
			for (uint32_t j = 0; j < 2u; ++j) {
				uint8_t b = R8(pairs + 2u + j);

				if (b == 0xffu)
					continue;
				W32(e->done + 4u * (uint32_t)(int32_t)(int8_t)b,
				    0);
				uint32_t sb = WA((int32_t)(int8_t)R8(pairs +
								     2u + j)) +
					      0x1cu;
				uint32_t sa =
					WA((int32_t)(int8_t)R8(pairs + j)) +
					0x1cu;
				/* f_10027310: x as a * b, y and z as b * a */
				WF(sa, rdf(sa) * rdf(sb));
				WF(sa + 4u, rdf(sb + 4u) * rdf(sa + 4u));
				WF(sa + 8u, rdf(sb + 8u) * rdf(sa + 8u));
			}
		int32_t i = 0;

		if (lim >= 0)
			for (; i <= lim; ++i, bp += 0x1eu) {
				uint32_t par = R8(bp);

				if (i == 0) {
					vec_copy(WA(0) + 0x28u, WA(0) + 0x1cu);
					quat_matrix(k, WA(0), MAT(0));
					vec_copy(MAT(0) + 0x30u, WA(0) + 0x10u);
					mat_mul(MAT(0), w);
				} else if (R32(e->done + 4u * par)) {
					vec_mul(WA(i) + 0x28u, WA(par) + 0x28u,
						WA(i) + 0x1cu);
					quat_matrix(k, WA(i), MAT(i));
					vec_mul(MAT(i) + 0x30u, WA(i) + 0x10u,
						WA(par) + 0x28u);
					mat_mul(MAT(i), MAT(par));
				} else
					W32(e->done + 4u * (uint32_t)i, 0);
			}
		if (i < (int32_t)n) {
			for (int32_t j = i; j < (int32_t)n; ++j)
				W32(e->done + 4u * (uint32_t)j, 0);
			return 0;
		}
		return limit;
	}
	if (mode == 1) {
		if (pairs)
			for (uint32_t j = 0; j < 2u; ++j) {
				uint8_t b = R8(pairs + 2u + j);

				if (b == 0xffu)
					continue;
				W32(e->done + 4u * (uint32_t)(int32_t)(int8_t)b,
				    1);
				uint32_t src = R32(e->mats) +
					       ((uint32_t)(int32_t)(int8_t)R8(
							pairs + j)
						<< 6);
				uint32_t dst = R32(e->mats) +
					       ((uint32_t)(int32_t)(int8_t)R8(
							pairs + 2u + j)
						<< 6);
				for (uint32_t i = 0; i < 64u; i += 4u)
					W32(dst + i, R32(src + i));
			}
		if (lim < 0)
			return 0; /* (eax cleared before the jl: 1002a922) */
		int32_t i = 0;

		for (; i <= lim; ++i, bp += 0x1eu) {
			uint32_t par = R8(bp);

			if (i == 0 || R32(e->done + 4u * (uint32_t)i))
				continue;
			vec_mul(WA(i) + 0x28u, WA(par) + 0x28u, WA(i) + 0x1cu);
			quat_matrix(k, WA(i), MAT(i));
			vec_mul(MAT(i) + 0x30u, WA(i) + 0x10u, WA(par) + 0x28u);
			mat_mul(MAT(i), MAT(par));
			W32(e->done + 4u * (uint32_t)i, 1);
		}
		return (uint32_t)i;
	}
	if (mode == 2) {
		if (lim < 0)
			return limit;
		for (int32_t i = 0; i <= lim; ++i, bp += 0x1eu) {
			uint32_t par = R8(bp);

			if (i == 0)
				vec_copy(WA(0) + 0x28u, WA(0) + 0x1cu);
			else
				vec_mul(WA(i) + 0x28u, WA(par) + 0x28u,
					WA(i) + 0x1cu);
			double M[16] = { 0 };

			M[0] = rdf(WA(i) + 0x28u), M[5] = rdf(WA(i) + 0x2cu),
			M[10] = rdf(WA(i) + 0x30u), M[15] = 1.0;
			mat_premul(MAT(i), M);
		}
		return limit;
	}
#undef WA
#undef MAT
	return mode - 2u;
}

/*
 * KzObject::UpdateMotion f_1002a140 (PS2 0x152340): thiscall on the KzObject
 * (the XiActor, its world matrix, -, the point to look at or 0, the KzObject's
 * flags).
 */
enum {
	STEP_PREPARE,
	STEP_MOTION,
	STEP_LOCAL,
	STEP_BONES,
};

static uint32_t step_bones(struct kz_ctx *k, uint32_t E, uint32_t w,
			   uint32_t limit, uint32_t mode, uint32_t pairs,
			   uint32_t ret, int native)
{
	if (native && set_ok(k, E))
		return bones(k, E, w, limit, mode, pairs);
	uint32_t a[4] = { w, limit, mode, pairs };

	k->st->steps_guest[STEP_BONES]++;
	return gcall(k, k->e->bones, E, 4, a, ret);
}

static void kz_init(struct kz_ctx *k, Guest *g, const struct kzpose_env *e,
		    struct kzpose_stats *st)
{
	k->g = g;
	k->e = e;
	k->st = st;
	k->cw = g->fcw;
	k->c1 = rdf(e->c_one), k->c0 = rdf(e->c_zero), k->eps = rdf(e->c_eps);
	uint64_t u = (uint64_t)R32(e->d_one) | (uint64_t)R32(e->d_one + 4u)
						       << 32;
	memcpy(&k->d1, &u, 8);
	u = (uint64_t)R32(e->d_zero) | (uint64_t)R32(e->d_zero + 4u) << 32;
	memcpy(&k->d0, &u, 8);
	k->fr = g->esp - 0x24u;
}

#if !defined(KZPOSE_TRACE)
void kzpose_bones_run(Guest *g, const struct kzpose_env *e,
		      struct kzpose_stats *st)
{
	struct kz_ctx kk, *k = &kk;

	kz_init(k, g, e, st);
	uint32_t E = g->ecx, esp0 = g->esp;

	if (!set_ok(k, E)) {
		st->steps_guest[STEP_BONES]++;
		rt_call_indirect(g, e->bones);
		return;
	}
	g->eax = bones(k, E, R32(esp0 + 4u), R32(esp0 + 8u), R32(esp0 + 12u),
		       R32(esp0 + 16u));
	g->esp = esp0 + 0x14u;
}
#endif

#if defined(KZPOSE_TRACE)
static void kz_run(Guest *g, const struct kzpose_env *e,
		   struct kzpose_stats *st)
#else
/* f_100347d0's handle check for host/kzpose_fast.c (k->e alone is read) */
int kzpose_handle_ok(const struct kzpose_env *e, uint32_t p)
{
	struct kz_ctx kk;

	kk.e = e;
	return handle_ok(&kk, p);
}

/* fw: level 2's work (kzpose_run_fast), or NULL */
static void kz_run(Guest *g, const struct kzpose_env *e,
		   struct kzpose_stats *st, struct kzpose_fast_work *fw)
#endif
{
	struct kz_ctx kk, *k = &kk;

	kz_init(k, g, e, st);
	st->calls++;
	uint32_t esp0 = g->esp;
	uint32_t obj = g->ecx, actor = R32(esp0 + 4u), w = R32(esp0 + 8u),
		 look = R32(esp0 + 0x10u), flags = R32(esp0 + 0x14u);
	uint32_t pairs =
		/*
		 * the game keeps its four bytes in the actor argument's place
		 */
		esp0 + 4u;
	uint32_t one = 1, zero = 0;

	/*
	 * the actor's virtual methods: +0x320 (a short), +0x328 (1) and (0),
	 * and again when either is set. s18 and s14 are the game's [esp+0x18]
	 * and [esp+0x14] (the second call's answer goes to [esp+0x14]: it is
	 * stored after the next call's argument is pushed)
	 */
	int32_t v = (int16_t)gcall(k, R32(R32(actor) + 0x320u), actor, 0, NULL,
				   0x19);
	int32_t s18 = v, s14 = v != 0, ebp = v != 0;
	uint8_t bl = (uint8_t)gcall(k, R32(R32(actor) + 0x328u), actor, 1, &one,
				    0x43);
	bl |= (uint8_t)gcall(k, R32(R32(actor) + 0x328u), actor, 1, &zero,
			     0x51);
	if (bl) {
		s14 = (int8_t)gcall(k, R32(R32(actor) + 0x328u), actor, 1,
				    &zero, 0x61);
		ebp = (int8_t)gcall(k, R32(R32(actor) + 0x328u), actor, 1, &one,
				    0x74);
	}
	if (ebp || s14) {
		uint32_t sp = gcall(k, R32(R32(actor) + 0x3d8u), actor, 0, NULL,
				    0x91);
		int32_t e1 = (int8_t)R8(sp + 0x10u), e2 = (int8_t)R8(sp + 6u);

		if (e1 != -1 && ebp) {
			uint8_t al = (uint8_t)elem_find(k, obj, 0x7e);

			W8(pairs, al);
			if (al)
				W8(pairs + 2u,
				   (uint8_t)elem_find(k, obj, (uint32_t)e1)),
					s18 = 1;
			else
				W8(pairs + 2u, 0xff);
		} else
			W8(pairs + 2u, 0xff);
		if (e2 != -1 && s14) {
			uint8_t al = (uint8_t)elem_find(k, obj, 0x7f);

			W8(pairs + 1u, al);
			if (al)
				W8(pairs + 3u,
				   (uint8_t)elem_find(k, obj, (uint32_t)e2)),
					s18 = 1;
			else
				W8(pairs + 3u, 0xff);
		} else
			W8(pairs + 3u, 0xff);
	}

#if !defined(KZPOSE_TRACE)
	/*
	 * level 2: its steps in single precision, or (having written nothing)
	 * these
	 */
	if (fw && kzpose_fast_steps(g, e, st, fw, obj, w, look, flags, pairs,
				    s18 != 0, esp0))
		return;
#endif
	uint32_t E = obj + 8u;
	/*
	 * f_10034330: the pose globals; a skeleton over the arrays' size: the
	 * game's functions for the rest
	 */
	int native = 1;
	uint32_t r;

	if (R32(E + 4u) && R32(E + 8u) && R32(E + 0x14u) &&
	    skd_count(E) > KZPOSE_MAX_BONES) {
		native = 0;
		st->big++;
	}
	if (native)
		r = (uint32_t)prepare(k, E);
	else
		st->steps_guest[STEP_PREPARE]++,
			r = gcall(k, e->prepare, E, 0, NULL, 0x129);
	if (!(r & 0xffu)) {
		g->eax = r;
		g->esp = esp0 + 0x18u;
		return;
	}
	/* KzMotionMan::CalcMotion */
	int why = 0;

	if (native && calc_motion_ok(k, obj + 0x24u, &why))
		r = (uint32_t)calc_motion(k, obj + 0x24u);
	else {
		st->steps_guest[STEP_MOTION]++;
		if (why == 1)
			st->motion_static++;
		else if (why == 2)
			st->motion_vtable++;
		r = gcall(k, e->calc_motion, obj + 0x24u, 1, &actor, 0x140);
	}
	if (!(r & 0xffu) && !(flags & 0x10u)) {
		g->eax = r & ~0xffu;
		g->esp = esp0 + 0x18u;
		return;
	}
	/*
	 * the look-at's elements: the larger of 3 and 7 the matrices' limit,
	 * the smaller LookAt's
	 */
	uint32_t lim = 0, la = flags;

	if (look) {
		/*
		 * (the game keeps LookAt's element in the flags argument's
		 * place: 1002a2ac, 1002a2cb)
		 */
		uint32_t r3 = elem_find(k, obj, 3);

		la = r3;
		W32(esp0 + 0x14u, r3);
		if (r3) {
			uint32_t r7 = elem_find(k, obj, 7);

			if (r7) {
				if ((int32_t)r3 >= (int32_t)r7)
					la = r7, lim = r3,
					W32(esp0 + 0x14u, r7);
				else
					lim = r7;
				(void)elem_find(k, obj, 4);
			}
		}
	}
	if (native && set_ok(k, E))
		local_transforms(k, E);
	else
		st->steps_guest[STEP_LOCAL]++,
			gcall(k, e->local, E, 0, NULL, 0x1b5);
	int have_pairs = s18 != 0;

	step_bones(k, E, w, lim, 0, have_pairs ? pairs : 0, 0x1d5, native);
	if (lim) {
		/*
		 * XiActor::GetGameStatus, KzObject::LookAt, f_10034b80: the
		 * game's, with its stack
		 */
		st->lookat++;
		uint32_t sp = k->fr - 4u;

		W32(sp, w + 0x30u);
		uint32_t status = gcall_at(k, sp, sp, e->game_status, actor, 0,
					   NULL, 0x1e4);
		uint32_t a[2] = { look, status };

		gcall_at(k, sp, k->fr, e->lookat, obj, 2, a,
			 /* (its ret 0xc takes the third, pushed before) */
			 0x1f3);
		gcall(k, e->lookat_rest, E, 1, &la, 0x1ff);
	}
	if (have_pairs)
		step_bones(k, E, w, 0, 1, pairs, 0x218, native);
	r = step_bones(k, E, w, 0, 2, 0, 0x226, native);
	g->eax = (r & ~0xffu) | 1u;
	g->esp = esp0 + 0x18u;
}

#if defined(KZPOSE_TRACE)
void KZ_RUN(Guest *g, const struct kzpose_env *e, struct kzpose_stats *st)
{
	kz_run(g, e, st);
}
#else
void KZ_RUN(Guest *g, const struct kzpose_env *e, struct kzpose_stats *st)
{
	kz_run(g, e, st, NULL);
}
void kzpose_run_fast(Guest *g, const struct kzpose_env *e,
		     struct kzpose_stats *st, struct kzpose_fast_work *w)
{
	kz_run(g, e, st, w);
}
#endif
