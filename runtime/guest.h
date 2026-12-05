/* Guest state and primitives shared by the runtime and every generated function.
 *
 * Generated code keeps registers and flags in C locals (see
 * REGS_DECL/REGS_LOAD/REGS_STORE) and writes them back to Guest only around
 * calls and returns. The C compiler can then keep them in host registers and
 * drop flag computations nobody reads.
 *
 * Guest memory is a 4 GB window at GUEST_BASE. On the R2 target (32-bit
 * Windows) GUEST_BASE is 0: guest addresses are host addresses, and the game's
 * own pointers work unchanged.
 */
#pragma once

#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif

/* The globals every translated function reads, defined in host64 itself. On desktop Linux, a
 * position-independent executable (#74), they would otherwise be read through the GOT: an extra load
 * on every guest memory access. */
#if defined(__ELF__) && !defined(__ANDROID__)
#define RT_HOT_GLOBAL __attribute__((visibility("hidden")))
#else
#define RT_HOT_GLOBAL
#endif

#if defined(RT_GUEST_WINDOW)
/* 64-bit hosts (R3: the Windows x64 target and arm64 macOS): guest memory is a reserved 4 GB
 * window somewhere in the host address space; runtime/portable/gwin.c sets its base. */
extern RT_HOT_GLOBAL unsigned char *rt_guest_base;
#define GUEST_PTR(a) (rt_guest_base + (uint32_t)(a))
#else
#ifndef GUEST_BASE
#define GUEST_BASE 0u
#endif
#define GUEST_PTR(a) ((unsigned char *)(uintptr_t)(GUEST_BASE + (uint32_t)(a)))
#endif

/* The helpers below are a few instructions each and run in the hottest translated code (an x87
 * push per float load). MSVC inlines to a budget per function, and a large translated function
 * spends it early, leaving these as calls; clang inlines them without being told. */
#if defined(_MSC_VER)
#define RT_INLINE static __forceinline
#else
#define RT_INLINE static inline
#endif

#if defined(__GNUC__) || defined(__clang__)
#define RT_LIKELY(x) __builtin_expect(!!(x), 1)
#define RT_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define RT_LIKELY(x) (x)
#define RT_UNLIKELY(x) (x)
#endif

/* The accessors take the window's base as an argument, RT_GB: the global, except in translated code built with
 * RT_LOCAL_BASE (the end of this file), where it is a copy each function makes on entry (REGS_DECL). The base
 * never changes once the window is reserved, and a store into guest memory (a char store, which may alias
 * anything) made the compiler load the global again before the next access: on the Switch, 352,000 such
 * reloads in the translated code, two accesses in three a dependent load longer (docs/switch.md). */
#if defined(__APPLE__)
#define RT_ASM_SYM(s) "_" s
#else
#define RT_ASM_SYM(s) s
#endif

#if defined(RT_GUEST_WINDOW) && defined(RT_LOCAL_BASE)
/* Translated code built with RT_LOCAL_BASE (build_switch.py's generated files): RT_GB is rt_gb, at file scope the
 * global itself under a second name (an asm label), which is what the inline helpers here and in runtime.h use, and
 * in a translated function the copy REGS_DECL makes, which shadows it */
extern RT_HOT_GLOBAL unsigned char *rt_gb __asm__(RT_ASM_SYM("rt_guest_base"));
#define RT_GB rt_gb
#define RT_GB_DECL                                  \
	unsigned char *const rt_gb = rt_guest_base; \
	(void)rt_gb;
#define GUEST_PTR_B(b, a) ((b) + (uint32_t)(a))
#elif defined(RT_GUEST_WINDOW)
#define RT_GB rt_guest_base
#define RT_GB_DECL
#define GUEST_PTR_B(b, a) ((b) + (uint32_t)(a))
#else
#define RT_GB_DECL
#define RT_GB ((unsigned char *)0)
#define GUEST_PTR_B(b, a) ((void)(b), GUEST_PTR(a))
#endif
#if (defined(FFXI_WII) || defined(FFXI_FLAT_GUEST)) && defined(__BIG_ENDIAN__)
#include "guest_swap.h"
#elif defined(XI_WII_HOST_TEST) && defined(__BIG_ENDIAN__)
#include "guest_swap.h"
#else
RT_INLINE uint8_t rd8_b(unsigned char *b, uint32_t a)
{
	return *GUEST_PTR_B(b, a);
}
RT_INLINE uint16_t rd16_b(unsigned char *b, uint32_t a)
{
	uint16_t v;
	memcpy(&v, GUEST_PTR_B(b, a), 2);
	return v;
}
RT_INLINE uint32_t rd32_b(unsigned char *b, uint32_t a)
{
	uint32_t v;
	memcpy(&v, GUEST_PTR_B(b, a), 4);
	return v;
}
RT_INLINE uint64_t rd64_b(unsigned char *b, uint32_t a)
{
	uint64_t v;
	memcpy(&v, GUEST_PTR_B(b, a), 8);
	return v;
}
RT_INLINE void wr8_b(unsigned char *b, uint32_t a, uint8_t v)
{
	*GUEST_PTR_B(b, a) = v;
}
RT_INLINE void wr16_b(unsigned char *b, uint32_t a, uint16_t v)
{
	memcpy(GUEST_PTR_B(b, a), &v, 2);
}
RT_INLINE void wr32_b(unsigned char *b, uint32_t a, uint32_t v)
{
	memcpy(GUEST_PTR_B(b, a), &v, 4);
}
RT_INLINE void wr64_b(unsigned char *b, uint32_t a, uint64_t v)
{
	memcpy(GUEST_PTR_B(b, a), &v, 8);
}
RT_INLINE float rdf32_b(unsigned char *b, uint32_t a)
{
	float v;
	memcpy(&v, GUEST_PTR_B(b, a), 4);
	return v;
}
RT_INLINE double rdf64_b(unsigned char *b, uint32_t a)
{
	double v;
	memcpy(&v, GUEST_PTR_B(b, a), 8);
	return v;
}
RT_INLINE void wrf32_b(unsigned char *b, uint32_t a, float v)
{
	memcpy(GUEST_PTR_B(b, a), &v, 4);
}
RT_INLINE void wrf64_b(unsigned char *b, uint32_t a, double v)
{
	memcpy(GUEST_PTR_B(b, a), &v, 8);
}
#endif
#define rd8(a) rd8_b(RT_GB, (a))
#define rd16(a) rd16_b(RT_GB, (a))
#define rd32(a) rd32_b(RT_GB, (a))
#define rd64(a) rd64_b(RT_GB, (a))
#define wr8(a, v) wr8_b(RT_GB, (a), (v))
#define wr16(a, v) wr16_b(RT_GB, (a), (v))
#define wr32(a, v) wr32_b(RT_GB, (a), (v))
#define wr64(a, v) wr64_b(RT_GB, (a), (v))
#define rdf32(a) rdf32_b(RT_GB, (a))
#define rdf64(a) rdf64_b(RT_GB, (a))
#define wrf32(a, v) wrf32_b(RT_GB, (a), (v))
#define wrf64(a, v) wrf64_b(RT_GB, (a), (v))

/*
 * Fast paths for rep movs/stos when df == 0 and the range stays within the
 * 4 GB guest window. Overlapping forward copies with edi > esi repeat the
 * source pattern like x86, so they keep the element loop.
 */
RT_INLINE void rt_rep_movs(unsigned char *gb, uint32_t edi, uint32_t esi,
			   uint32_t n, unsigned int df, uint32_t stride)
{
	uint64_t bytes = (uint64_t)n * stride;

	if (!df && bytes <= (uint64_t)(size_t)-1 &&
	    (uint64_t)edi + bytes <= 0x100000000ull &&
	    (uint64_t)esi + bytes <= 0x100000000ull) {
		if (edi == esi)
			return;
		if ((uint64_t)edi + bytes <= (uint64_t)esi ||
		    (uint64_t)esi + bytes <= (uint64_t)edi) {
			memcpy(GUEST_PTR_B(gb, edi), GUEST_PTR_B(gb, esi),
			       (size_t)bytes);
			return;
		}
		if (edi < esi) {
			memmove(GUEST_PTR_B(gb, edi), GUEST_PTR_B(gb, esi),
				(size_t)bytes);
			return;
		}
	}
	uint32_t step = df ? (uint32_t)-stride : stride;

	if (stride == 1u) {
		while (n--) {
			wr8_b(gb, edi, rd8_b(gb, esi));
			esi += step;
			edi += step;
		}
	} else if (stride == 2u) {
		while (n--) {
			wr16_b(gb, edi, rd16_b(gb, esi));
			esi += step;
			edi += step;
		}
	} else {
		while (n--) {
			wr32_b(gb, edi, rd32_b(gb, esi));
			esi += step;
			edi += step;
		}
	}
}

RT_INLINE void rt_rep_stos8(unsigned char *gb, uint32_t edi, uint8_t v,
			    uint32_t n, unsigned int df)
{
	if (!df && (uint64_t)edi + n <= 0x100000000ull) {
		memset(GUEST_PTR_B(gb, edi), v, n);
		return;
	}
	uint32_t step = df ? (uint32_t)-1 : 1u;

	while (n--) {
		wr8_b(gb, edi, v);
		edi += step;
	}
}

RT_INLINE void rt_rep_stos16(unsigned char *gb, uint32_t edi, uint16_t v,
			     uint32_t n, unsigned int df)
{
	uint64_t bytes = (uint64_t)n * 2u;

	if (!df && bytes <= (uint64_t)(size_t)-1 &&
	    (uint64_t)edi + bytes <= 0x100000000ull) {
		if ((v & 0xFFu) == (v >> 8)) {
			memset(GUEST_PTR_B(gb, edi), (int)(v & 0xFFu),
			       (size_t)bytes);
			return;
		}
		for (uint32_t i = 0; i < n; ++i)
			wr16_b(gb, edi + i * 2u, v);
		return;
	}
	uint32_t step = df ? (uint32_t)-2 : 2u;

	while (n--) {
		wr16_b(gb, edi, v);
		edi += step;
	}
}

RT_INLINE void rt_rep_stos32(unsigned char *gb, uint32_t edi, uint32_t v,
			     uint32_t n, unsigned int df)
{
	uint64_t bytes = (uint64_t)n * 4u;

	if (!df && bytes <= (uint64_t)(size_t)-1 &&
	    (uint64_t)edi + bytes <= 0x100000000ull) {
		if (v == (uint32_t)(uint8_t)v * 0x01010101u) {
			memset(GUEST_PTR_B(gb, edi), (int)(v & 0xFFu),
			       (size_t)bytes);
			return;
		}
		for (uint32_t i = 0; i < n; ++i)
			wr32_b(gb, edi + i * 4u, v);
		return;
	}
	uint32_t step = df ? (uint32_t)-4 : 4u;

	while (n--) {
		wr32_b(gb, edi, v);
		edi += step;
	}
}

/* Bit scan helpers for bsf/bsr; caller guarantees v != 0. */
RT_INLINE uint32_t rt_bsf32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
	return (uint32_t)__builtin_ctz(v);
#else
	uint32_t i = 0;

	while (!((v >> i) & 1u))
		i++;
	return i;
#endif
}

RT_INLINE uint32_t rt_bsr32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
	return 31u - (uint32_t)__builtin_clz(v);
#else
	uint32_t i = 31;

	while (!((v >> i) & 1u))
		i--;
	return i;
#endif
}

typedef struct Guest {
	uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
	uint8_t cf, pf, af, zf, sf, of, df;
	uint32_t fs_base; /* guest TEB: fs:[0] is the guest's SEH chain, never the host's */

	/* x87: values held as double. Precision control is honoured by rounding results to float
     * when PC selects 24 bits (Direct3D 8 sets that on its thread unless FPU_PRESERVE). */
	double st[8];
	uint32_t top;
	uint16_t fcw;
	uint8_t c0, c1, c2, c3;
} Guest;

typedef void (*GuestFn)(Guest *);

/* Where the game image really is. The translation is made at its preferred base (0x10000000),
 * but inside the retail launcher the viewer's DLLs already occupy that address and Windows relocates
 * FFXiMain. Every address constant the image's relocation table covers is emitted as
 * `constant + RD`; jump-table entries and indirect-call targets are turned back into static
 * addresses before lookup. RD is 0 when the image sits at its preferred base. */
extern RT_HOT_GLOBAL uint32_t rt_reloc_delta;
extern uint32_t rt_image_lo, rt_image_hi; /* runtime range of the image */
#if defined(RT_LOCAL_BASE)
/*
 * Like the window base above: a copy per translated function (REGS_DECL).
 * Otherwise the global is reloaded after every guest store (54 times in
 * f_1002efe0 alone). rt_rd at file scope is the global under a second name.
 */
extern RT_HOT_GLOBAL uint32_t rt_rd __asm__(RT_ASM_SYM("rt_reloc_delta"));
#define RD rt_rd
#define RT_RD_DECL                             \
	const uint32_t rt_rd = rt_reloc_delta; \
	(void)rt_rd;
#else
#if defined(FFXI_WII) && defined(XI_RD_ZERO)
/*
 * The Wii's translation of FFXiMain: the image always sits at its preferred
 * base there, so RD is the constant 0 and each address costs two
 * instructions less. The Wii's start-up refuses an image anywhere else.
 */
#define RD 0u
#else
#define RD rt_reloc_delta
#endif
#define RT_RD_DECL
#endif

#define REGS_DECL                                                                         \
	RT_GB_DECL RT_RD_DECL uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;            \
	unsigned cf, pf, af, zf, sf, of, df;                                              \
	unsigned rt_sp_n =                                                                \
		0; /* back edges taken here while another thread waited (RT_SAFEPOINT) */ \
	(void)af, (void)rt_sp_n
#define REGS_LOAD     \
	eax = g->eax; \
	ecx = g->ecx; \
	edx = g->edx; \
	ebx = g->ebx; \
	esp = g->esp; \
	ebp = g->ebp; \
	esi = g->esi; \
	edi = g->edi; \
	cf = g->cf;   \
	pf = g->pf;   \
	af = g->af;   \
	zf = g->zf;   \
	sf = g->sf;   \
	of = g->of;   \
	df = g->df
#define REGS_STORE           \
	g->eax = eax;        \
	g->ecx = ecx;        \
	g->edx = edx;        \
	g->ebx = ebx;        \
	g->esp = esp;        \
	g->ebp = ebp;        \
	g->esi = esi;        \
	g->edi = edi;        \
	g->cf = (uint8_t)cf; \
	g->pf = (uint8_t)pf; \
	g->af = (uint8_t)af; \
	g->zf = (uint8_t)zf; \
	g->sf = (uint8_t)sf; \
	g->of = (uint8_t)of; \
	g->df = (uint8_t)df

/*
 * Around a call and at a return (recomp/x86c.py): the registers and DF, not the
 * arithmetic flags. No compiled code leaves a flag live across a call (the
 * callee may change them all) or reads one at a function's entry. Storing them
 * cost 12 memory accesses a call for nothing (docs/switch.md, the game thread's
 * profile). A tail jump into another function, where flags can be live, still
 * stores them all (REGS_STORE).
 */
#define REGS_STORE_CALL \
	g->eax = eax;   \
	g->ecx = ecx;   \
	g->edx = edx;   \
	g->ebx = ebx;   \
	g->esp = esp;   \
	g->ebp = ebp;   \
	g->esi = esi;   \
	g->edi = edi;   \
	g->df = (uint8_t)df
#define REGS_LOAD_CALL \
	eax = g->eax;  \
	ecx = g->ecx;  \
	edx = g->edx;  \
	ebx = g->ebx;  \
	esp = g->esp;  \
	ebp = g->ebp;  \
	esi = g->esi;  \
	edi = g->edi;  \
	df = g->df

/*
 * Around a direct call and at a return (recomp/regs_across_calls.py): only the
 * registers in m, plus DF. m is a constant: eax 1, ecx 2, edx 4, ebx 8, esp
 * 0x10, ebp 0x20, esi 0x40, edi 0x80, arithmetic flags 0x100. A call stores
 * what its callee may use or change and reloads what it may change. A return
 * stores what the function may have changed.
 *
 * RT_REGS_CHECK (a test build): REGS_PUT stores everything, and
 * RT_REGS_CHECK_CALL after a call compares each register it does not reload
 * with what the callee left. rt_regs_off logs a difference, which means the
 * analysis was wrong there.
 */
#if defined(RT_REGS_CHECK)
#define REGS_PUT_M(m) 0x1FFu
#else
#define REGS_PUT_M(m) (m)
#endif
#define REGS_PUT(m)                           \
	do {                                  \
		if (REGS_PUT_M(m) & 0x01u)    \
			g->eax = eax;         \
		if (REGS_PUT_M(m) & 0x02u)    \
			g->ecx = ecx;         \
		if (REGS_PUT_M(m) & 0x04u)    \
			g->edx = edx;         \
		if (REGS_PUT_M(m) & 0x08u)    \
			g->ebx = ebx;         \
		if (REGS_PUT_M(m) & 0x10u)    \
			g->esp = esp;         \
		if (REGS_PUT_M(m) & 0x20u)    \
			g->ebp = ebp;         \
		if (REGS_PUT_M(m) & 0x40u)    \
			g->esi = esi;         \
		if (REGS_PUT_M(m) & 0x80u)    \
			g->edi = edi;         \
		if (REGS_PUT_M(m) & 0x100u) { \
			g->cf = (uint8_t)cf;  \
			g->pf = (uint8_t)pf;  \
			g->af = (uint8_t)af;  \
			g->zf = (uint8_t)zf;  \
			g->sf = (uint8_t)sf;  \
			g->of = (uint8_t)of;  \
		}                             \
		g->df = (uint8_t)df;          \
	} while (0)
#define REGS_GET(m)                   \
	do {                          \
		if ((m) & 0x01u)      \
			eax = g->eax; \
		if ((m) & 0x02u)      \
			ecx = g->ecx; \
		if ((m) & 0x04u)      \
			edx = g->edx; \
		if ((m) & 0x08u)      \
			ebx = g->ebx; \
		if ((m) & 0x10u)      \
			esp = g->esp; \
		if ((m) & 0x20u)      \
			ebp = g->ebp; \
		if ((m) & 0x40u)      \
			esi = g->esi; \
		if ((m) & 0x80u)      \
			edi = g->edi; \
		if ((m) & 0x100u) {   \
			cf = g->cf;   \
			pf = g->pf;   \
			af = g->af;   \
			zf = g->zf;   \
			sf = g->sf;   \
			of = g->of;   \
		}                     \
		df = g->df;           \
	} while (0)
#if defined(RT_REGS_CHECK)
void rt_regs_off(uint32_t at, unsigned reg, uint32_t mine, uint32_t left);
#define RT_REGS_CHECK_CALL(m, at)                                             \
	do {                                                                  \
		const uint32_t mine_[8] = { eax, ecx, edx, ebx,               \
					    esp, ebp, esi, edi };             \
		const uint32_t left_[8] = { g->eax, g->ecx, g->edx, g->ebx,   \
					    g->esp, g->ebp, g->esi, g->edi }; \
		for (unsigned r_ = 0; r_ < 8; ++r_)                           \
			if (!((m) >> r_ & 1u) && mine_[r_] != left_[r_])      \
				rt_regs_off((at), r_, mine_[r_], left_[r_]);  \
	} while (0)
#else
#define RT_REGS_CHECK_CALL(m, at) ((void)0)
#endif
#if defined(XI_WII_TRANSLATION)

/*
 * The Wii's translation (recomp/wii_cuts.py, XI_TRANSLATE_WII=1) moves only
 * what each sync point needs. The _NF forms leave the arithmetic flags out:
 * no compiled code carries a flag across a call or a return, so the C
 * compiler drops the flag arithmetic nobody reads.
 */
#define REGS_STORE_NF                \
	do {                         \
		g->eax = eax;        \
		g->ecx = ecx;        \
		g->edx = edx;        \
		g->ebx = ebx;        \
		g->esp = esp;        \
		g->ebp = ebp;        \
		g->esi = esi;        \
		g->edi = edi;        \
		g->df = (uint8_t)df; \
	} while (0)
#define REGS_LOAD_NF          \
	do {                  \
		eax = g->eax; \
		ecx = g->ecx; \
		edx = g->edx; \
		ebx = g->ebx; \
		esp = g->esp; \
		ebp = g->ebp; \
		esi = g->esi; \
		edi = g->edi; \
		df = g->df;   \
	} while (0)

/*
 * The registers by mask m: eax 1, ecx 2, edx 4, ebx 8, esp 0x10, ebp 0x20,
 * esi 0x40, edi 0x80, df 0x100. The locals are a cache of g. A store moves
 * the registers written since the function last met g. A load moves the
 * ones read before they are written again. The flags move apart.
 */
#define REGS_STORE_M(m)                      \
	do {                                 \
		if ((m) & 0x001u)            \
			g->eax = eax;        \
		if ((m) & 0x002u)            \
			g->ecx = ecx;        \
		if ((m) & 0x004u)            \
			g->edx = edx;        \
		if ((m) & 0x008u)            \
			g->ebx = ebx;        \
		if ((m) & 0x010u)            \
			g->esp = esp;        \
		if ((m) & 0x020u)            \
			g->ebp = ebp;        \
		if ((m) & 0x040u)            \
			g->esi = esi;        \
		if ((m) & 0x080u)            \
			g->edi = edi;        \
		if ((m) & 0x100u)            \
			g->df = (uint8_t)df; \
	} while (0)
#define REGS_LOAD_M(m)                \
	do {                          \
		if ((m) & 0x001u)     \
			eax = g->eax; \
		if ((m) & 0x002u)     \
			ecx = g->ecx; \
		if ((m) & 0x004u)     \
			edx = g->edx; \
		if ((m) & 0x008u)     \
			ebx = g->ebx; \
		if ((m) & 0x010u)     \
			esp = g->esp; \
		if ((m) & 0x020u)     \
			ebp = g->ebp; \
		if ((m) & 0x040u)     \
			esi = g->esi; \
		if ((m) & 0x080u)     \
			edi = g->edi; \
		if ((m) & 0x100u)     \
			df = g->df;   \
	} while (0)
#define FLAGS_STORE                  \
	do {                         \
		g->cf = (uint8_t)cf; \
		g->pf = (uint8_t)pf; \
		g->af = (uint8_t)af; \
		g->zf = (uint8_t)zf; \
		g->sf = (uint8_t)sf; \
		g->of = (uint8_t)of; \
	} while (0)
#define FLAGS_LOAD          \
	do {                \
		cf = g->cf; \
		pf = g->pf; \
		af = g->af; \
		zf = g->zf; \
		sf = g->sf; \
		of = g->of; \
	} while (0)
#endif

/* PF: set when the low byte has an even number of 1 bits. 0x6996 is the parity of each nibble. */
#define PARITY(v)                                                     \
	((unsigned)(!((0x6996u >> ((((uint32_t)(v) & 0xFFu) ^         \
				    (((uint32_t)(v) & 0xFFu) >> 4)) & \
				   0xFu)) &                           \
		      1u)))

/* --- runtime entry points (runtime.c) -------------------------------------------------------- */

void rt_call_indirect(Guest *g, uint32_t target);
#if defined(_MSC_VER)
__declspec(noreturn)
#elif defined(__GNUC__)
__attribute__((noreturn))
#endif
void rt_fatal(Guest *g, uint32_t addr, const char *what);
void rt_cpuid(Guest *g);
void rt_rdtsc(Guest *g);

/*
 * The guest-wide lock: one guest thread runs translated code at a time. The
 * platform bridge releases it around every native call and takes it on every
 * host->guest entry. A loop that never calls out would starve other guest
 * threads, so backward jumps are safepoints that yield when another thread
 * waits. The same hand-off gives arm64 x86's memory ordering for the guest.
 *
 * While a thread waits, only every RT_SAFEPOINT_EVERY-th back edge in a
 * function calls out, counted in a local so the check stays in registers. A
 * call at every back edge cost 7-10% of the game thread, since the sound
 * threads keep the lock contended nearly all the time.
 */
extern RT_HOT_GLOBAL uint32_t rt_lock_contended;
void rt_safepoint(void);
RT_INLINE uint32_t rt_load32_relaxed(const uint32_t *p)
{
#if defined(_MSC_VER)
	return (uint32_t)__iso_volatile_load32((const int *)p);
#else
	return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}
#define RT_SAFEPOINT_EVERY 64u
#define RT_SAFEPOINT                                          \
	do {                                                  \
		if (rt_load32_relaxed(&rt_lock_contended) &&  \
		    !(++rt_sp_n & (RT_SAFEPOINT_EVERY - 1u))) \
			rt_safepoint();                       \
	} while (0)

/* The guest's setjmp (runtime.c rt_setjmp_slot): the translation of a call to the CRT's _setjmp3
 * is followed by RT_SETJMP(resume), resume being the runtime address after the call. The host
 * setjmp has to run in the translated function's own frame, hence a macro; when the guest's
 * longjmp comes back here (rt_call_indirect -> rt_longjmp_check), g holds the registers it
 * restored, and the REGS_LOAD after this reads them on both paths. */
jmp_buf *rt_setjmp_slot(Guest *g, uint32_t resume);
void rt_longjmp_check(Guest *g, uint32_t target);
#define RT_SETJMP(resume)                                              \
	do {                                                           \
		if (setjmp(*rt_setjmp_slot(                            \
			    g, (resume)))) { /* the guest's longjmp */ \
		}                                                      \
	} while (0)

#define RT_UNIMPL(addr, text)                                \
	do {                                                 \
		REGS_STORE;                                  \
		rt_fatal(g, (addr), "unimplemented: " text); \
	} while (0)
#define RT_BADJUMP(addr)                                                       \
	do {                                                                   \
		REGS_STORE;                                                    \
		rt_fatal(g, (addr), "jump to an address with no translation"); \
	} while (0)
#define RT_DIVIDE(addr)                                    \
	do {                                               \
		REGS_STORE;                                \
		rt_fatal(g, (addr), "divide error (#DE)"); \
	} while (0)
#define RT_TRAP(addr)                                \
	do {                                         \
		REGS_STORE;                          \
		rt_fatal(g, (addr), "int3 reached"); \
	} while (0)
#if defined(XI_WII_TRANSLATION)
/* The same with the registers written since g was last met (REGS_STORE_M). */
#define RT_UNIMPL_M(m, addr, text)                           \
	do {                                                 \
		REGS_STORE_M(m);                             \
		FLAGS_STORE;                                 \
		rt_fatal(g, (addr), "unimplemented: " text); \
	} while (0)
#define RT_BADJUMP_M(m, addr)                                                  \
	do {                                                                   \
		REGS_STORE_M(m);                                               \
		FLAGS_STORE;                                                   \
		rt_fatal(g, (addr), "jump to an address with no translation"); \
	} while (0)
#define RT_DIVIDE_M(m, addr)                               \
	do {                                               \
		REGS_STORE_M(m);                           \
		FLAGS_STORE;                               \
		rt_fatal(g, (addr), "divide error (#DE)"); \
	} while (0)
#define RT_TRAP_M(m, addr)                           \
	do {                                         \
		REGS_STORE_M(m);                     \
		FLAGS_STORE;                         \
		rt_fatal(g, (addr), "int3 reached"); \
	} while (0)
#endif

/* --- x87 ------------------------------------------------------------------------------------- */

#define ST(i) (g->st[(g->top + (i)) & 7u])

RT_INLINE void fpush(Guest *g, double v)
{
	g->top = (g->top - 1) & 7u;
	g->st[g->top] = v;
}

RT_INLINE double fpop(Guest *g)
{
	double v = g->st[g->top];
	g->top = (g->top + 1) & 7u;
	return v;
}

/* Precision control: PC=00 (24-bit) rounds every result to single precision. */
RT_INLINE double fr_cw(unsigned cw, double x)
{
	return ((cw >> 8) & 3u) == 0 ? (double)(float)x : x;
}
RT_INLINE double fr(Guest *g, double x)
{
	return fr_cw(g->fcw, x);
}
#if defined(XI_WII_TRANSLATION)

/*
 * XI_RECOMP_FRCW: each x87 result is fr_keep(x), x itself. That equals
 * fr_cw's value whenever PC is not 00, and the translation never lets PC be
 * 00: every load of the control word from memory (fldcw, fldenv, frstor)
 * checks it (RT_FCW_GUARD). Guest threads start at 53-bit. The empty asm
 * keeps x one operation's result, as fr_cw's branch did. Without it GCC
 * fuses a product into the next sum, rounding once where the x87 rounds
 * twice. It costs no instruction.
 */
RT_INLINE double fr_keep(double x)
{
#if defined(__GNUC__) && (defined(__powerpc__) || defined(__PPC__))
	__asm__("" : "+f"(x));
#elif defined(__GNUC__) && \
	(defined(__x86_64__) || (defined(__i386__) && defined(__SSE2_MATH__)))
	__asm__("" : "+x"(x));
#elif defined(__GNUC__) && defined(__aarch64__)
	__asm__("" : "+w"(x));
#elif defined(__GNUC__)
	__asm__("" : "+m"(x));
#endif
	return x;
}

/*
 * XI_RECOMP_RDATA: an x87 operand in the image's read-only data as the
 * literal of its bytes. The loader checks each such word against the image
 * (table.c rt_rdata_check).
 */
RT_INLINE float rt_kf32(uint32_t u)
{
	union {
		uint32_t u;
		float f;
	} c = { u };
	return c.f;
}
RT_INLINE double rt_kf64(uint64_t u)
{
	union {
		uint64_t u;
		double d;
	} c = { u };
	return c.d;
}

/* A 24-bit control word stops a translation made with XI_RECOMP_FRCW. */
#define RT_FCW_GUARD(cw, a)                                                    \
	do {                                                                   \
		if (__builtin_expect(((unsigned int)(cw) & 0x300u) == 0u, 0))  \
			rt_fatal(g, (a),                                       \
				 "the x87 control word set 24-bit precision, " \
				 "which this translation (XI_RECOMP_FRCW) "    \
				 "does not round to");                         \
	} while (0)
#endif

/* FCOM/FUCOM/FTST/FICOM: C3 C2 C0 = 000 greater, 001 less, 100 equal, 111 unordered. */
RT_INLINE void fcom(Guest *g, double a, double b)
{
	if (a != a || b != b) {
		g->c3 = 1;
		g->c2 = 1;
		g->c0 = 1;
	} else if (a > b) {
		g->c3 = 0;
		g->c2 = 0;
		g->c0 = 0;
	} else if (a < b) {
		g->c3 = 0;
		g->c2 = 0;
		g->c0 = 1;
	} else {
		g->c3 = 1;
		g->c2 = 0;
		g->c0 = 0;
	}
	g->c1 = 0;
}

RT_INLINE uint16_t fstsw_top(Guest *g, unsigned top)
{
	return (uint16_t)((g->c3 << 14) | ((top & 7u) << 11) | (g->c2 << 10) |
			  (g->c1 << 9) | (g->c0 << 8));
}
RT_INLINE uint16_t fstsw(Guest *g)
{
	return fstsw_top(g, g->top);
}

/* Round per the control word's RC field (00 nearest-even, 01 down, 10 up, 11 truncate). */
RT_INLINE double frnd_cw(unsigned cw, double x)
{
	switch ((cw >> 10) & 3u) {
	case 0:
		return nearbyint(
			x); /* host default rounding mode is nearest-even */
	case 1:
		return floor(x);
	case 2:
		return ceil(x);
	default:
		return trunc(x);
	}
}
RT_INLINE double frnd(Guest *g, double x)
{
	return frnd_cw(g->fcw, x);
}

/* FIST/FISTP: out of range or NaN stores the "integer indefinite" value. */
RT_INLINE int16_t fist16_cw(unsigned cw, double x)
{
	double r = frnd_cw(cw, x);
	return (r != r || r < -32768.0 || r > 32767.0) ? (int16_t)0x8000 :
							 (int16_t)r;
}
RT_INLINE int32_t fist32_cw(unsigned cw, double x)
{
	double r = frnd_cw(cw, x);
	return (r != r || r < -2147483648.0 || r > 2147483647.0) ?
		       (int32_t)0x80000000u :
		       (int32_t)r;
}
RT_INLINE int64_t fist64_cw(unsigned cw, double x)
{
	double r = frnd_cw(cw, x);
	return (r != r || r < -9223372036854775808.0 ||
		r >= 9223372036854775808.0) ?
		       (int64_t)0x8000000000000000ull :
		       (int64_t)r;
}
RT_INLINE int16_t fist16(Guest *g, double x)
{
	return fist16_cw(g->fcw, x);
}
RT_INLINE int32_t fist32(Guest *g, double x)
{
	return fist32_cw(g->fcw, x);
}
RT_INLINE int64_t fist64(Guest *g, double x)
{
	return fist64_cw(g->fcw, x);
}

/*
 * --- x87 in locals: emitted for functions with x87 code (recomp/x86c.py) ---
 * g->st[(g->top + i) & 7] cannot stay in registers: every guest store goes
 * through a byte pointer that may alias g, so each ST(i) is a reload and an
 * index computation. In these functions ST(i) is the local x87_s<i> instead,
 * ST(0) first. A push or pop renames them (copy propagation makes the rotation
 * free). A pop moves the old ST(0) to ST(7), as the physical register stack
 * does, so the state written back is exact. g has the full state at every
 * REGS_STORE and REGS_LOAD, and around the few instructions that use all of it.
 */
#define X87_DECL                                                               \
	double x87_s0, x87_s1, x87_s2, x87_s3, x87_s4, x87_s5, x87_s6, x87_s7, \
		x87_t;                                                         \
	unsigned x87_top, x87_cw;                                              \
	(void)x87_t
#define X87_LOAD                            \
	x87_top = g->top & 7u;              \
	x87_cw = g->fcw;                    \
	x87_s0 = g->st[x87_top];            \
	x87_s1 = g->st[(x87_top + 1) & 7u]; \
	x87_s2 = g->st[(x87_top + 2) & 7u]; \
	x87_s3 = g->st[(x87_top + 3) & 7u]; \
	x87_s4 = g->st[(x87_top + 4) & 7u]; \
	x87_s5 = g->st[(x87_top + 5) & 7u]; \
	x87_s6 = g->st[(x87_top + 6) & 7u]; \
	x87_s7 = g->st[(x87_top + 7) & 7u]
#define X87_STORE                           \
	g->top = x87_top;                   \
	g->fcw = (uint16_t)x87_cw;          \
	g->st[x87_top] = x87_s0;            \
	g->st[(x87_top + 1) & 7u] = x87_s1; \
	g->st[(x87_top + 2) & 7u] = x87_s2; \
	g->st[(x87_top + 3) & 7u] = x87_s3; \
	g->st[(x87_top + 4) & 7u] = x87_s4; \
	g->st[(x87_top + 5) & 7u] = x87_s5; \
	g->st[(x87_top + 6) & 7u] = x87_s6; \
	g->st[(x87_top + 7) & 7u] = x87_s7
#define X87_PUSH(v)                           \
	do {                                  \
		double x87_v_ = (v);          \
		x87_s7 = x87_s6;              \
		x87_s6 = x87_s5;              \
		x87_s5 = x87_s4;              \
		x87_s4 = x87_s3;              \
		x87_s3 = x87_s2;              \
		x87_s2 = x87_s1;              \
		x87_s1 = x87_s0;              \
		x87_s0 = x87_v_;              \
		x87_top = (x87_top - 1) & 7u; \
	} while (0)
#define X87_POP()                                                            \
	(x87_t = x87_s0, x87_s0 = x87_s1, x87_s1 = x87_s2, x87_s2 = x87_s3,  \
	 x87_s3 = x87_s4, x87_s4 = x87_s5, x87_s5 = x87_s6, x87_s6 = x87_s7, \
	 x87_s7 = x87_t, x87_top = (x87_top + 1) & 7u, x87_t)
#if defined(XI_WII_TRANSLATION)

/*
 * The locals as a cache of g's stack (XI_RECOMP_X87). x87_s<i> always stands
 * for g->st[(x87_top + i) & 7], so g needs only the slots in m (bit i:
 * x87_s<i>): the ones the function wrote since it last met g. After a call
 * only what the callee can change comes back. X87_RESYNC follows a callee
 * that takes no x87 argument but may leave a float: the top tells.
 */
#define X87_STORE_M(m)                                       \
	do {                                                 \
		g->top = x87_top;                            \
		g->fcw = (uint16_t)x87_cw;                   \
		if ((m) & 0x01u)                             \
			g->st[x87_top] = x87_s0;             \
		if ((m) & 0x02u)                             \
			g->st[(x87_top + 1u) & 7u] = x87_s1; \
		if ((m) & 0x04u)                             \
			g->st[(x87_top + 2u) & 7u] = x87_s2; \
		if ((m) & 0x08u)                             \
			g->st[(x87_top + 3u) & 7u] = x87_s3; \
		if ((m) & 0x10u)                             \
			g->st[(x87_top + 4u) & 7u] = x87_s4; \
		if ((m) & 0x20u)                             \
			g->st[(x87_top + 5u) & 7u] = x87_s5; \
		if ((m) & 0x40u)                             \
			g->st[(x87_top + 6u) & 7u] = x87_s6; \
		if ((m) & 0x80u)                             \
			g->st[(x87_top + 7u) & 7u] = x87_s7; \
	} while (0)
#define X87_CW_LOAD (x87_cw = g->fcw)
#define X87_RESYNC                                             \
	do {                                                   \
		unsigned int x87_nt_ = g->top & 7u;            \
		if (x87_nt_ == x87_top) {                      \
			x87_cw = g->fcw;                       \
		} else if (x87_nt_ == ((x87_top - 1u) & 7u)) { \
			X87_PUSH(g->st[x87_nt_]);              \
			x87_cw = g->fcw;                       \
		} else {                                       \
			X87_LOAD;                              \
		}                                              \
	} while (0)
#endif

/*
 * x87 in fixed locals by depth (recomp/x87_slots.py). x87_r<k> is the value k
 * pushes deep from the function's entry, x87_t0 the top at entry, x87_cw the
 * control word. A call gives the callee the top and the control word, and reads
 * back ST0 when it returns a float. RT_X87_CHECK then checks the top it left is
 * the one the translation expects (rt_x87_off logs it, once per address).
 */
#define X87S_DECL                                                              \
	double x87_r0, x87_r1, x87_r2, x87_r3, x87_r4, x87_r5, x87_r6, x87_r7; \
	unsigned x87_t0, x87_cw
#define X87S_LOAD             \
	x87_t0 = g->top & 7u; \
	x87_cw = g->fcw
void rt_x87_off(Guest *g, uint32_t at);
#define RT_X87_CHECK(ok, at)                 \
	do {                                 \
		if (!(ok))                   \
			rt_x87_off(g, (at)); \
	} while (0)

/* FXAM: C3 C2 C0 = 001 NaN, 010 normal, 011 infinity, 100 zero, 110 denormal; C1 = sign. */
RT_INLINE void fxam(Guest *g)
{
	double x = ST(0);
	g->c1 = signbit(x) ? 1 : 0;
	switch (fpclassify(x)) {
	case FP_NAN:
		g->c3 = 0;
		g->c2 = 0;
		g->c0 = 1;
		break;
	case FP_INFINITE:
		g->c3 = 0;
		g->c2 = 1;
		g->c0 = 1;
		break;
	case FP_ZERO:
		g->c3 = 1;
		g->c2 = 0;
		g->c0 = 0;
		break;
	case FP_SUBNORMAL:
		g->c3 = 1;
		g->c2 = 1;
		g->c0 = 0;
		break;
	default:
		g->c3 = 0;
		g->c2 = 1;
		g->c0 = 0;
		break;
	}
}

/* FNSTENV/FLDENV (28-byte protected-mode environment) and FNSAVE/FRSTOR (environment + the eight
 * registers as 80-bit, ST(0) first). Tags are not modelled; a save/restore pair round-trips. */
RT_INLINE void wrf80(uint32_t a, double v);
RT_INLINE double rdf80(uint32_t a);
RT_INLINE void fenv_store(Guest *g, uint32_t a)
{
	wr32(a + 0, 0xFFFF0000u | g->fcw);
	wr32(a + 4, 0xFFFF0000u | fstsw(g));
	wr32(a + 8, 0xFFFFFFFFu);
	for (uint32_t k = 12; k < 28; k += 4)
		wr32(a + k, 0);
}
RT_INLINE void fenv_load(Guest *g, uint32_t a)
{
	uint16_t sw = rd16(a + 4);
	g->fcw = rd16(a + 0);
	g->top = (sw >> 11) & 7u;
	g->c0 = (sw >> 8) & 1u;
	g->c1 = (sw >> 9) & 1u;
	g->c2 = (sw >> 10) & 1u;
	g->c3 = (sw >> 14) & 1u;
}
RT_INLINE void fsave(Guest *g, uint32_t a)
{
	fenv_store(g, a);
	for (uint32_t i = 0; i < 8; ++i)
		wrf80(a + 28 + 10 * i, ST(i));
	g->fcw = 0x037F;
	g->top = 0;
	g->c0 = g->c1 = g->c2 = g->c3 = 0; /* FNSAVE ends with FNINIT */
}
RT_INLINE void frstor(Guest *g, uint32_t a)
{
	fenv_load(g, a);
	for (uint32_t i = 0; i < 8; ++i)
		ST(i) = rdf80(a + 28 + 10 * i);
}

/* 80-bit extended <-> double. */
RT_INLINE double rdf80(uint32_t a)
{
#if defined(FFXI_WII) || defined(FFXI_FLAT_GUEST) || defined(XI_WII_HOST_TEST)
	uint64_t m = rd64(a);
	uint16_t se = rd16(a + 8);
#else
	uint64_t m;
	uint16_t se;
	memcpy(&m, GUEST_PTR(a), 8);
	memcpy(&se, GUEST_PTR(a) + 8, 2);
#endif
	int s = se >> 15, e = se & 0x7FFF;
	double v;
	if (e == 0 && m == 0)
		v = 0.0;
	else if (e == 0x7FFF)
		v = (m << 1) ? NAN : INFINITY;
	else
		v = ldexp((double)m, e - 16383 - 63);
	return s ? -v : v;
}

RT_INLINE void wrf80(uint32_t a, double v)
{
	uint64_t m = 0;
	uint16_t se = signbit(v) ? 0x8000 : 0;
	if (v != v) {
		se |= 0x7FFF;
		m = 0xC000000000000000ull;
	} else if (isinf(v)) {
		se |= 0x7FFF;
		m = 0x8000000000000000ull;
	} else if (v != 0.0) {
		int e;
		double f = frexp(fabs(v), &e); /* v = f * 2^e, f in [0.5, 1) */
		m = (uint64_t)ldexp(f, 64);
		se |= (uint16_t)(e - 1 + 16383);
	}
#if defined(FFXI_WII) || defined(FFXI_FLAT_GUEST) || defined(XI_WII_HOST_TEST)
	wr64(a, m);
	wr16(a + 8, se);
#else
	memcpy(GUEST_PTR(a), &m, 8);
	memcpy(GUEST_PTR(a) + 8, &se, 2);
#endif
}

/* native versions of hot game loops the translation calls (recomp/native_loops.py) */
#include "native_skin.h"

/*
 * 4-way set-associative indirect-call cache for 64-bit guest-window builds.
 * Translated code runs under the global guest lock, so one hidden table serves
 * all threads without TLS or generation checks; rt_set_image and rt_add_module
 * zero it.
 */
#if (defined(RT_FAST_INDIRECT) || defined(RT_RUNTIME_IMPL)) && \
	defined(RT_GUEST_WINDOW) && !defined(FFXI_WII)
#define RT_IC_BITS 10u
#define RT_IC_SETS (1u << RT_IC_BITS)

struct rt_ic_set {
	uint32_t target[4];
	GuestFn fn[4];
	uint32_t next;
	uint32_t pad[3];
};

extern RT_HOT_GLOBAL struct rt_ic_set rt_ic_cache[RT_IC_SETS];
extern RT_HOT_GLOBAL int (*rt_native_fn)(Guest *g, uint32_t target);
RT_HOT_GLOBAL void rt_call_indirect_slow(Guest *g, uint32_t target);

RT_INLINE uint32_t rt_ic_index(uint32_t target)
{
	return (target * 2654435761u) >> (32u - RT_IC_BITS);
}

/* Caller guarantees target != 0 (empty slots hold 0). */
RT_INLINE GuestFn rt_ic_probe(uint32_t target)
{
	const struct rt_ic_set *s = &rt_ic_cache[rt_ic_index(target)];
#if defined(__SSE2__) || defined(_M_X64)
	__m128i keys = _mm_load_si128((const __m128i *)s->target);
	__m128i cmp = _mm_cmpeq_epi32(keys, _mm_set1_epi32((int)target));
	uint32_t mask = (uint32_t)_mm_movemask_ps(_mm_castsi128_ps(cmp));

	if (RT_LIKELY(mask != 0u))
		return s->fn[rt_bsf32(mask)];
	return NULL;
#else
	if (RT_LIKELY(s->target[0] == target))
		return s->fn[0];
	if (s->target[1] == target)
		return s->fn[1];
	if (s->target[2] == target)
		return s->fn[2];
	if (s->target[3] == target)
		return s->fn[3];
	return NULL;
#endif
}

#if defined(RT_FAST_INDIRECT) && !defined(RT_WATERMARK) && \
	!defined(RT_RUNTIME_IMPL)
RT_INLINE void rt_call_indirect_fast(Guest *g, uint32_t target)
{
	if (RT_LIKELY((uint32_t)(target - 1u) < 0xFFEFFFFFu)) {
		const struct rt_ic_set *s = &rt_ic_cache[rt_ic_index(target)];
#if defined(__SSE2__) || defined(_M_X64)
		__m128i keys = _mm_load_si128((const __m128i *)s->target);
		__m128i cmp =
			_mm_cmpeq_epi32(keys, _mm_set1_epi32((int)target));
		uint32_t mask =
			(uint32_t)_mm_movemask_ps(_mm_castsi128_ps(cmp));

		if (RT_LIKELY(mask != 0u)) {
			s->fn[rt_bsf32(mask)](g);
			return;
		}
#else
		GuestFn fn = rt_ic_probe(target);

		if (RT_LIKELY(fn != NULL)) {
			fn(g);
			return;
		}
#endif
	} else if (RT_LIKELY(target != 0u)) {
		int (*nat)(Guest *g, uint32_t target) = rt_native_fn;

		if (RT_LIKELY(nat != NULL && nat(g, target) != 0))
			return;
	}
	rt_call_indirect_slow(g, target);
}
#define rt_call_indirect(g, target) rt_call_indirect_fast((g), (target))
#endif
#endif
