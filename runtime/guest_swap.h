/*
 * Included by guest.h on a big-endian host: the Wii, and the Wii's tests
 * under qemu-ppc. Guest memory holds the x86's little-endian bytes, so each
 * access swaps. GCC turns a swap next to a load or store into one
 * byte-reversed instruction (lwbrx, sthbrx). Floats go through an integer.
 * Host code must read guest bytes through these, never through a cast.
 */
#pragma once

typedef uint16_t __attribute__((may_alias, aligned(1))) rt_u16u;
typedef uint32_t __attribute__((may_alias, aligned(1))) rt_u32u;
RT_INLINE uint8_t rd8_b(unsigned char *b, uint32_t a)
{
	return *GUEST_PTR_B(b, a);
}
RT_INLINE uint16_t rd16_b(unsigned char *b, uint32_t a)
{
	return __builtin_bswap16(*(const rt_u16u *)GUEST_PTR_B(b, a));
}
RT_INLINE uint32_t rd32_b(unsigned char *b, uint32_t a)
{
	return __builtin_bswap32(*(const rt_u32u *)GUEST_PTR_B(b, a));
}
RT_INLINE uint64_t rd64_b(unsigned char *b, uint32_t a)
{
	return (uint64_t)rd32_b(b, a) | (uint64_t)rd32_b(b, a + 4) << 32;
}
RT_INLINE void wr8_b(unsigned char *b, uint32_t a, uint8_t v)
{
	*GUEST_PTR_B(b, a) = v;
}
RT_INLINE void wr16_b(unsigned char *b, uint32_t a, uint16_t v)
{
	*(rt_u16u *)GUEST_PTR_B(b, a) = __builtin_bswap16(v);
}
RT_INLINE void wr32_b(unsigned char *b, uint32_t a, uint32_t v)
{
	*(rt_u32u *)GUEST_PTR_B(b, a) = __builtin_bswap32(v);
}
RT_INLINE void wr64_b(unsigned char *b, uint32_t a, uint64_t v)
{
	wr32_b(b, a, (uint32_t)v);
	wr32_b(b, a + 4, (uint32_t)(v >> 32));
}
RT_INLINE float rdf32_b(unsigned char *b, uint32_t a)
{
	union {
		uint32_t u;
		float f;
	} c = { rd32_b(b, a) };
	return c.f;
}
RT_INLINE double rdf64_b(unsigned char *b, uint32_t a)
{
	union {
		uint64_t u;
		double d;
	} c = { rd64_b(b, a) };
	return c.d;
}
RT_INLINE void wrf32_b(unsigned char *b, uint32_t a, float v)
{
	union {
		float f;
		uint32_t u;
	} c = { v };
	wr32_b(b, a, c.u);
}
RT_INLINE void wrf64_b(unsigned char *b, uint32_t a, double v)
{
	union {
		double d;
		uint64_t u;
	} c = { v };
	wr64_b(b, a, c.u);
}
